#include "nativeaudio.h"
#include "datafile.h"
#include "effects.h"
#include "locations.h"
#include "musicindex.h"
#include "prefs.h"
#include "version.h"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QThread>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

namespace {

constexpr int kOutSampleRate = 48000;
constexpr int kOutChannels = 2;

QString dictValue(const AVDictionary *dict, std::initializer_list<const char *> keys)
{
    if (!dict)
        return {};
    for (const char *k : keys) {
        if (const AVDictionaryEntry *e = av_dict_get(dict, k, nullptr, 0); e && e->value && *e->value)
            return QString::fromUtf8(e->value).trimmed();
    }
    return {};
}

// Parses ReplayGain strings like "-6.42 dB" into a linear gain multiplier.
float parseReplayGainLinear(const AVDictionary *fmtMeta, const AVDictionary *stMeta, const QString &mode)
{
    if (mode != QLatin1String("track") && mode != QLatin1String("album"))
        return 1.0f;
    auto readKey = [&](const char *k) -> QString {
        QString v = dictValue(stMeta, {k});
        if (v.isEmpty())
            v = dictValue(fmtMeta, {k});
        return v;
    };
    QString raw = mode == QLatin1String("album") ? readKey("replaygain_album_gain") : readKey("replaygain_track_gain");
    if (raw.isEmpty())
        raw = readKey("replaygain_track_gain");
    if (raw.isEmpty())
        return 1.0f;
    raw.remove(QStringLiteral("dB"), Qt::CaseInsensitive);
    bool ok = false;
    const float db = raw.trimmed().toFloat(&ok);
    if (!ok || !std::isfinite(db))
        return 1.0f;
    const float clamped = std::clamp(db, -24.0f, 12.0f);
    return std::pow(10.0f, clamped / 20.0f);
}

QString cacheAttachedPic(AVFormatContext *fmt)
{
    if (!fmt)
        return {};
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        const AVStream *s = fmt->streams[i];
        if (s->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && (s->disposition & AV_DISPOSITION_ATTACHED_PIC) &&
            s->attached_pic.data && s->attached_pic.size > 0) {
            const QByteArray raw = QByteArray::fromRawData(reinterpret_cast<const char *>(s->attached_pic.data),
                                                           int(s->attached_pic.size));
            const QString dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/art");
            const QString file = dir + QLatin1Char('/') +
                                 QString::fromLatin1(QCryptographicHash::hash(raw, QCryptographicHash::Md5).toHex()) +
                                 QStringLiteral(".img");
            if (QFileInfo::exists(file))
                return file;
            QDir().mkpath(dir);
            if (DataFile::write(file, raw))
                return file;
            break;
        }
    }
    return {};
}

// Builds a chained atempo filter string for arbitrary rates (0.25x..4.0x).
QString buildAtempoFilter(float rate)
{
    rate = std::clamp(rate, 0.25f, 4.0f);
    if (std::abs(rate - 1.0f) < 0.005f)
        return {};
    QStringList parts;
    float r = rate;
    while (r > 2.0f) {
        parts << QStringLiteral("atempo=2.0");
        r *= 0.5f;
    }
    while (r < 0.5f) {
        parts << QStringLiteral("atempo=0.5");
        r *= 2.0f;
    }
    parts << QStringLiteral("atempo=%1").arg(double(r), 0, 'f', 4);
    return parts.join(QLatin1Char(','));
}

// Builds a native libavfilter filter spec for 10-band ISO EQ + atempo.
QString buildAudioFilterSpec(float rate, const EffectsData &ed)
{
    QStringList chain;
    if (const QString tempo = buildAtempoFilter(rate); !tempo.isEmpty())
        chain << tempo;
    if (ed.eqEnabled) {
        // EffectsData::eqPreamp uses 12.0 dB as unity gain (matching classic 10-band EQ presets).
        const float preampDb = std::clamp(ed.eqPreamp - 12.0f, -20.0f, 20.0f);
        if (std::abs(preampDb) > 0.05f)
            chain << QStringLiteral("volume=%1dB").arg(double(preampDb), 0, 'f', 2);
        static constexpr int kFreqs[Effects::kEqBandCount] = {60, 170, 310, 600, 1000, 3000, 6000, 12000, 14000, 16000};
        for (int i = 0; i < Effects::kEqBandCount && i < ed.eqBands.size(); ++i) {
            const float g = std::clamp(ed.eqBands[i], -20.0f, 20.0f);
            if (std::abs(g) > 0.05f)
                chain << QStringLiteral("equalizer=f=%1:t=o:w=1.0:g=%2").arg(kFreqs[i]).arg(double(g), 0, 'f', 2);
        }
    }
    return chain.join(QLatin1Char(','));
}

} // namespace

// ---------------------------------------------------------------------------
// Worker thread: FFmpeg demux + decode + libswresample + libavfilter -> PipeWireOut

class NativeAudioPlayer::Worker : public QThread {
public:
    NativeAudioPlayer *owner = nullptr;
    quint64 gen = 0;
    QString location;
    qint64 startMs = 0;
    bool startPaused = false;
    bool dummyOutput = false;
    QString deviceId;
    QString replayGainMode;

    PipeWireOut out;
    std::atomic<bool> abort{false};
    std::atomic<bool> paused{false};
    std::atomic<qint64> seekTargetMs{-1};
    std::atomic<bool> filtersDirty{false};
    QMutex filterMutex;
    QString wantedFilterSpec;
    std::atomic<qint64> currentTimeMs{0};

    QMutex wakeMutex;
    QWaitCondition wakeCond;

    void requestWake()
    {
        QMutexLocker lock(&wakeMutex);
        wakeCond.wakeAll();
    }

    void requestAbort()
    {
        abort.store(true, std::memory_order_release);
        requestWake();
    }

    struct FilterChain {
        AVFilterGraph *graph = nullptr;
        AVFilterContext *src = nullptr;
        AVFilterContext *sink = nullptr;
        QString spec;
        int sampleRate = 0;

        void reset()
        {
            avfilter_graph_free(&graph);
            src = nullptr;
            sink = nullptr;
            spec.clear();
            sampleRate = 0;
        }

        bool init(int rateHz, const QString &filterSpec)
        {
            reset();
            if (filterSpec.isEmpty())
                return true;
            graph = avfilter_graph_alloc();
            if (!graph)
                return false;

            const AVFilter *abuffer = avfilter_get_by_name("abuffer");
            const AVFilter *abuffersink = avfilter_get_by_name("abuffersink");
            if (!abuffer || !abuffersink) {
                reset();
                return false;
            }

            const QByteArray args =
                QStringLiteral("time_base=1/%1:sample_rate=%1:sample_fmt=flt:channel_layout=stereo")
                    .arg(rateHz)
                    .toUtf8();
            if (avfilter_graph_create_filter(&src, abuffer, "in", args.constData(), nullptr, graph) < 0) {
                reset();
                return false;
            }
            if (avfilter_graph_create_filter(&sink, abuffersink, "out", nullptr, nullptr, graph) < 0) {
                reset();
                return false;
            }

            AVFilterInOut *outputs = avfilter_inout_alloc();
            AVFilterInOut *inputs = avfilter_inout_alloc();
            if (!outputs || !inputs) {
                avfilter_inout_free(&outputs);
                avfilter_inout_free(&inputs);
                reset();
                return false;
            }
            outputs->name = av_strdup("in");
            outputs->filter_ctx = src;
            outputs->pad_idx = 0;
            outputs->next = nullptr;

            inputs->name = av_strdup("out");
            inputs->filter_ctx = sink;
            inputs->pad_idx = 0;
            inputs->next = nullptr;

            const QByteArray specBytes = filterSpec.toUtf8();
            const int rc = avfilter_graph_parse_ptr(graph, specBytes.constData(), &inputs, &outputs, nullptr);
            avfilter_inout_free(&inputs);
            avfilter_inout_free(&outputs);
            if (rc < 0 || avfilter_graph_config(graph, nullptr) < 0) {
                reset();
                return false;
            }
            spec = filterSpec;
            sampleRate = rateHz;
            return true;
        }

        ~FilterChain() { reset(); }
    };

protected:
    void run() override
    {
        AVFormatContext *fmt = nullptr;
        AVCodecContext *codecCtx = nullptr;
        SwrContext *swr = nullptr;
        AVPacket *pkt = nullptr;
        AVFrame *frame = nullptr;
        AVFrame *fltFrame = nullptr;
        AVFrame *sinkFrame = nullptr;
        FilterChain filterChain;

        auto cleanup = qScopeGuard([&] {
            filterChain.reset();
            av_frame_free(&sinkFrame);
            av_frame_free(&fltFrame);
            av_frame_free(&frame);
            av_packet_free(&pkt);
            swr_free(&swr);
            avcodec_free_context(&codecCtx);
            avformat_close_input(&fmt);
            out.close();
        });

        auto postState = [this](NativeAudioPlayer::State s) {
            QMetaObject::invokeMethod(
                owner,
                [o = owner, g = gen, s] {
                    if (o->m_sessionGen == g)
                        o->setState(s);
                },
                Qt::QueuedConnection);
        };

        auto postError = [this](const QString &msg) {
            QMetaObject::invokeMethod(
                owner,
                [o = owner, g = gen, msg] {
                    if (o->m_sessionGen != g)
                        return;
                    o->setState(NativeAudioPlayer::Error);
                    emit o->errorOccurred(msg);
                },
                Qt::QueuedConnection);
        };

        postState(NativeAudioPlayer::Opening);

        const QUrl url(location);
        const bool isRemote = locations::isUrl(location) && !url.isLocalFile();
        const QString openTarget = url.isLocalFile() ? url.toLocalFile() : location;

        fmt = avformat_alloc_context();
        if (!fmt) {
            postError(QObject::tr("Could not open “%1”.").arg(location));
            return;
        }
        fmt->interrupt_callback.opaque = &abort;
        fmt->interrupt_callback.callback = [](void *opaque) -> int {
            return static_cast<const std::atomic<bool> *>(opaque)->load(std::memory_order_acquire) ? 1 : 0;
        };

        AVDictionary *opts = nullptr;
        if (isRemote) {
            av_dict_set(&opts, "user_agent", "Konos/" KONOS_VERSION, 0);
            av_dict_set(&opts, "reconnect", "1", 0);
            av_dict_set(&opts, "reconnect_streamed", "1", 0);
            av_dict_set(&opts, "reconnect_delay_max", "5", 0);
            av_dict_set(&opts, "icy", "1", 0);
            av_dict_set(&opts, "rw_timeout", "15000000", 0);
        }

        const QByteArray encoded = isRemote ? openTarget.toUtf8() : QFile::encodeName(openTarget);
        const int openRc = avformat_open_input(&fmt, encoded.constData(), nullptr, &opts);
        av_dict_free(&opts);
        if (abort.load(std::memory_order_acquire))
            return;
        if (openRc < 0) {
            postError(QObject::tr("Could not open “%1”.").arg(QFileInfo(openTarget).fileName().isEmpty()
                                                                   ? location
                                                                   : QFileInfo(openTarget).fileName()));
            return;
        }

        if (avformat_find_stream_info(fmt, nullptr) < 0 || abort.load(std::memory_order_acquire)) {
            if (!abort.load(std::memory_order_acquire))
                postError(QObject::tr("Could not open “%1”.").arg(location));
            return;
        }

        const AVCodec *dec = nullptr;
        const int streamIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &dec, 0);
        if (streamIdx < 0 || !dec) {
            postError(QObject::tr("Could not open “%1”.").arg(location));
            return;
        }

        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            if (int(i) != streamIdx)
                fmt->streams[i]->discard = AVDISCARD_ALL;
        }

        AVStream *st = fmt->streams[streamIdx];
        codecCtx = avcodec_alloc_context3(dec);
        if (!codecCtx || avcodec_parameters_to_context(codecCtx, st->codecpar) < 0 ||
            avcodec_open2(codecCtx, dec, nullptr) < 0) {
            postError(QObject::tr("Could not open “%1”.").arg(location));
            return;
        }

        // Compute duration, seekability, ReplayGain, and initial metadata.
        qint64 durationMs = 0;
        if (st->duration != AV_NOPTS_VALUE && st->time_base.den > 0)
            durationMs = av_rescale_q(st->duration, st->time_base, AVRational{1, 1000});
        if (durationMs <= 0 && fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0)
            durationMs = fmt->duration / 1000;
        const bool canSeek = durationMs > 0 && fmt->pb && (fmt->pb->seekable & AVIO_SEEKABLE_NORMAL);

        const float rgLinear = parseReplayGainLinear(fmt->metadata, st->metadata, replayGainMode);
        QString metaTitle = dictValue(fmt->metadata, {"title", "TITLE", "StreamTitle", "icy-name"});
        if (metaTitle.isEmpty())
            metaTitle = dictValue(st->metadata, {"title", "TITLE"});
        QString metaArtist = dictValue(fmt->metadata, {"artist", "ARTIST", "album_artist", "ALBUM_ARTIST"});
        if (metaArtist.isEmpty())
            metaArtist = dictValue(st->metadata, {"artist", "ARTIST"});
        QString metaAlbum = dictValue(fmt->metadata, {"album", "ALBUM"});
        if (metaAlbum.isEmpty())
            metaAlbum = dictValue(st->metadata, {"album", "ALBUM"});
        const QString artPath = isRemote ? QString() : cacheAttachedPic(fmt);

        TrackMeta tm;
        tm.codec = QString::fromUtf8(avcodec_get_name(codecCtx->codec_id)).toUpper();
        tm.language = dictValue(st->metadata, {"language"});
        tm.description = dictValue(st->metadata, {"title"});
        tm.channels = codecCtx->ch_layout.nb_channels;
        tm.sampleRate = codecCtx->sample_rate;
        tm.bitrate = quint32(std::max<int64_t>(0, codecCtx->bit_rate > 0 ? codecCtx->bit_rate : fmt->bit_rate));

        QMetaObject::invokeMethod(
            owner,
            [o = owner, g = gen, durationMs, canSeek, rgLinear, metaTitle, metaArtist, metaAlbum, artPath, tm] {
                if (o->m_sessionGen != g)
                    return;
                o->m_length.store(durationMs, std::memory_order_release);
                o->m_seekable.store(canSeek, std::memory_order_release);
                o->m_replayGainLinear.store(rgLinear, std::memory_order_relaxed);
                o->applyOutputGain();
                {
                    QMutexLocker lock(&o->m_metaMutex);
                    o->m_trackMeta = tm;
                }
                bool metaDirty = false;
                if (!metaTitle.isEmpty() && o->m_title != metaTitle) {
                    o->m_title = metaTitle;
                    metaDirty = true;
                }
                if (!metaArtist.isEmpty() && o->m_artist != metaArtist) {
                    o->m_artist = metaArtist;
                    metaDirty = true;
                }
                if (!metaAlbum.isEmpty() && o->m_album != metaAlbum) {
                    o->m_album = metaAlbum;
                    metaDirty = true;
                }
                if (!artPath.isEmpty() && o->m_artwork != artPath) {
                    o->m_artwork = artPath;
                    metaDirty = true;
                }
                if (durationMs > 0)
                    emit o->lengthChanged(durationMs);
                if (metaDirty)
                    emit o->metaChanged();
            },
            Qt::QueuedConnection);

        // Configure resampler to Float32 interleaved stereo at 48 kHz (PipeWire native rate).
        AVChannelLayout outLayout{};
        av_channel_layout_default(&outLayout, kOutChannels);
        AVChannelLayout inLayout{};
        if (codecCtx->ch_layout.nb_channels > 0)
            av_channel_layout_copy(&inLayout, &codecCtx->ch_layout);
        else
            av_channel_layout_default(&inLayout, 2);

        const int inRate = codecCtx->sample_rate > 0 ? codecCtx->sample_rate : kOutSampleRate;
        if (swr_alloc_set_opts2(&swr, &outLayout, AV_SAMPLE_FMT_FLT, kOutSampleRate, &inLayout, codecCtx->sample_fmt,
                                inRate, 0, nullptr) < 0 ||
            swr_init(swr) < 0) {
            av_channel_layout_uninit(&inLayout);
            av_channel_layout_uninit(&outLayout);
            postError(QObject::tr("Could not open “%1”.").arg(location));
            return;
        }
        av_channel_layout_uninit(&inLayout);
        av_channel_layout_uninit(&outLayout);

        // Open PipeWire output (or dummy sink for headless tests).
        if (!out.open({kOutSampleRate, kOutChannels}, deviceId, dummyOutput)) {
            postError(QObject::tr("Could not open “%1”.").arg(location));
            return;
        }
        out.setVolume(PipeWireOut::volumePercentToGain(owner->volume()) * rgLinear);
        out.setMuted(owner->isMuted());
        out.setStereoMode(owner->stereoMode());
        {
            QMutexLocker lock(&owner->m_tapMutex);
            out.setPcmTap(owner->m_pcmTap);
        }

        // Apply initial start position if resuming.
        qint64 streamPosMs = 0;
        const int64_t containerStartUs = fmt->start_time != AV_NOPTS_VALUE ? fmt->start_time : 0;
        if (startMs > 0 && canSeek) {
            const int64_t targetUs = containerStartUs + startMs * 1000;
            if (av_seek_frame(fmt, -1, targetUs, AVSEEK_FLAG_BACKWARD) >= 0) {
                avcodec_flush_buffers(codecCtx);
                streamPosMs = startMs;
                out.flush((startMs * kOutSampleRate) / 1000);
                currentTimeMs.store(startMs, std::memory_order_release);
            }
        }

        if (startPaused) {
            paused.store(true, std::memory_order_release);
            out.setPaused(true);
            postState(NativeAudioPlayer::Paused);
        } else {
            postState(NativeAudioPlayer::Playing);
        }

        pkt = av_packet_alloc();
        frame = av_frame_alloc();
        fltFrame = av_frame_alloc();
        sinkFrame = av_frame_alloc();
        if (!pkt || !frame || !fltFrame || !sinkFrame) {
            postError(QObject::tr("Could not open “%1”.").arg(location));
            return;
        }

        // Build initial filter chain if tempo != 1.0 or EQ is active (spec computed on GUI thread).
        auto syncFilters = [&] {
            filtersDirty.store(false, std::memory_order_relaxed);
            QString spec;
            {
                QMutexLocker lock(&filterMutex);
                spec = wantedFilterSpec;
            }
            if (spec != filterChain.spec)
                filterChain.init(kOutSampleRate, spec);
        };
        syncFilters();

        std::vector<float> resampBuf;
        QElapsedTimer timeEmitClock;
        timeEmitClock.start();
        qint64 lastEmittedMs = -1;
        QString lastIcyTitle = metaTitle;
        bool demuxEof = false;
        bool decoderFlushed = false;
        bool clockSynced = (streamPosMs > 0);
        qint64 nextFilterPts = 0;

        auto writeAllToOut = [&](const float *interleaved, int frames) -> bool {
            int offset = 0;
            while (offset < frames && !abort.load(std::memory_order_acquire)) {
                if (seekTargetMs.load(std::memory_order_acquire) >= 0)
                    return false;
                if (paused.load(std::memory_order_acquire)) {
                    QMutexLocker lock(&wakeMutex);
                    while (paused.load(std::memory_order_acquire) && !abort.load(std::memory_order_acquire) &&
                           seekTargetMs.load(std::memory_order_acquire) < 0)
                        wakeCond.wait(&wakeMutex, 50);
                    continue;
                }
                const int written = out.writeFrames(interleaved + size_t(offset) * kOutChannels, frames - offset);
                offset += written;
                if (dummyOutput)
                    out.drainDummy(std::max(512, written));
                if (offset < frames) {
                    QMutexLocker lock(&wakeMutex);
                    wakeCond.wait(&wakeMutex, 6);
                }
            }
            return !abort.load(std::memory_order_acquire);
        };

        auto emitTimeIfDue = [&](bool force) {
            const qint64 ms = out.playedTimeMs();
            const qint64 clamped = durationMs > 0 ? std::clamp<qint64>(ms, 0, durationMs) : std::max<qint64>(0, ms);
            currentTimeMs.store(clamped, std::memory_order_release);
            if (force || (timeEmitClock.elapsed() >= 200 && clamped != lastEmittedMs)) {
                lastEmittedMs = clamped;
                timeEmitClock.restart();
                QMetaObject::invokeMethod(
                    owner,
                    [o = owner, g = gen, clamped] {
                        if (o->m_sessionGen != g)
                            return;
                        o->m_lastTime.store(clamped, std::memory_order_release);
                        emit o->timeChanged(clamped);
                    },
                    Qt::QueuedConnection);
            }
        };

        auto pushResampled = [&](const float *pcm, int frames) -> bool {
            if (frames <= 0)
                return true;
            if (!filterChain.graph)
                return writeAllToOut(pcm, frames);

            // Feed through libavfilter (atempo / 10-band EQ).
            av_frame_unref(fltFrame);
            fltFrame->format = AV_SAMPLE_FMT_FLT;
            fltFrame->sample_rate = kOutSampleRate;
            av_channel_layout_default(&fltFrame->ch_layout, kOutChannels);
            fltFrame->nb_samples = frames;
            fltFrame->pts = nextFilterPts;
            nextFilterPts += frames;
            if (av_frame_get_buffer(fltFrame, 0) < 0)
                return writeAllToOut(pcm, frames);
            std::memcpy(fltFrame->data[0], pcm, size_t(frames) * kOutChannels * sizeof(float));

            if (av_buffersrc_add_frame_flags(filterChain.src, fltFrame, AV_BUFFERSRC_FLAG_KEEP_REF) < 0)
                return writeAllToOut(pcm, frames);
            while (av_buffersink_get_frame(filterChain.sink, sinkFrame) >= 0) {
                const bool ok =
                    writeAllToOut(reinterpret_cast<const float *>(sinkFrame->data[0]), sinkFrame->nb_samples);
                av_frame_unref(sinkFrame);
                if (!ok)
                    return false;
            }
            return true;
        };

        while (!abort.load(std::memory_order_acquire)) {
            // Handle seek requests immediately.
            const qint64 reqSeek = seekTargetMs.exchange(-1, std::memory_order_acq_rel);
            if (reqSeek >= 0 && canSeek) {
                const qint64 clampedSeek = durationMs > 0 ? std::clamp<qint64>(reqSeek, 0, durationMs) : std::max<qint64>(0, reqSeek);
                const int64_t targetUs = containerStartUs + clampedSeek * 1000;
                if (av_seek_frame(fmt, -1, targetUs, AVSEEK_FLAG_BACKWARD) >= 0) {
                    avcodec_flush_buffers(codecCtx);
                    swr_convert(swr, nullptr, 0, nullptr, 0);
                    if (filterChain.graph)
                        syncFilters();
                    out.flush((clampedSeek * kOutSampleRate) / 1000);
                    demuxEof = false;
                    decoderFlushed = false;
                    clockSynced = true;
                    nextFilterPts = 0;
                    currentTimeMs.store(clampedSeek, std::memory_order_release);
                    QMetaObject::invokeMethod(
                        owner,
                        [o = owner, g = gen, clampedSeek] {
                            if (o->m_sessionGen != g)
                                return;
                            o->m_lastTime.store(clampedSeek, std::memory_order_release);
                            emit o->seeked(clampedSeek);
                            emit o->timeChanged(clampedSeek);
                        },
                        Qt::QueuedConnection);
                }
            }

            if (filtersDirty.load(std::memory_order_relaxed))
                syncFilters();

            if (paused.load(std::memory_order_acquire)) {
                QMutexLocker lock(&wakeMutex);
                while (paused.load(std::memory_order_acquire) && !abort.load(std::memory_order_acquire) &&
                       seekTargetMs.load(std::memory_order_acquire) < 0)
                    wakeCond.wait(&wakeMutex, 50);
                continue;
            }

            emitTimeIfDue(false);

            if (!demuxEof) {
                const int rr = av_read_frame(fmt, pkt);
                if (rr < 0) {
                    if (rr == AVERROR_EOF) {
                        demuxEof = true;
                        avcodec_send_packet(codecCtx, nullptr);
                    } else if (!abort.load(std::memory_order_acquire)) {
                        // Stream read error -> treat as EOF if already played data, else error.
                        if (out.playedFrames() > 0) {
                            demuxEof = true;
                            avcodec_send_packet(codecCtx, nullptr);
                        } else {
                            postError(QObject::tr("Could not open “%1”.").arg(location));
                            return;
                        }
                    }
                } else {
                    if (pkt->stream_index == streamIdx)
                        avcodec_send_packet(codecCtx, pkt);
                    av_packet_unref(pkt);

                    // Live ICY radio stream title updates.
                    if (isRemote) {
                        const QString icy = dictValue(fmt->metadata, {"StreamTitle"});
                        if (!icy.isEmpty() && icy != lastIcyTitle) {
                            lastIcyTitle = icy;
                            QMetaObject::invokeMethod(
                                owner,
                                [o = owner, g = gen, icy] {
                                    if (o->m_sessionGen != g)
                                        return;
                                    o->m_title = icy;
                                    emit o->metaChanged();
                                },
                                Qt::QueuedConnection);
                        }
                    }
                }
            }

            while (!abort.load(std::memory_order_acquire)) {
                const int rec = avcodec_receive_frame(codecCtx, frame);
                if (rec == AVERROR(EAGAIN))
                    break;
                if (rec == AVERROR_EOF) {
                    decoderFlushed = true;
                    break;
                }
                if (rec < 0)
                    break;

                if (!clockSynced && frame->pts != AV_NOPTS_VALUE && st->time_base.den > 0) {
                    const qint64 frameMs =
                        std::max<qint64>(0, av_rescale_q(frame->pts, st->time_base, AVRational{1, 1000}) -
                                                containerStartUs / 1000);
                    out.flush((frameMs * kOutSampleRate) / 1000);
                    clockSynced = true;
                }

                // Re-init resampler if a chained stream changed sample rate/format/layout.
                const int outEst = swr_get_out_samples(swr, frame->nb_samples) + 32;
                if (int(resampBuf.size()) < outEst * kOutChannels)
                    resampBuf.resize(size_t(outEst) * kOutChannels);
                uint8_t *outPlanes[1] = {reinterpret_cast<uint8_t *>(resampBuf.data())};
                const int converted = swr_convert(swr, outPlanes, outEst,
                                                  const_cast<const uint8_t **>(frame->extended_data),
                                                  frame->nb_samples);
                av_frame_unref(frame);

                if (converted > 0) {
                    if (!pushResampled(resampBuf.data(), converted))
                        break;
                }
            }

            if (demuxEof && decoderFlushed) {
                // Flush remaining samples from resampler & filter graph.
                const int tailEst = swr_get_out_samples(swr, 0) + 64;
                if (tailEst > 0) {
                    if (int(resampBuf.size()) < tailEst * kOutChannels)
                        resampBuf.resize(size_t(tailEst) * kOutChannels);
                    uint8_t *outPlanes[1] = {reinterpret_cast<uint8_t *>(resampBuf.data())};
                    const int flushed = swr_convert(swr, outPlanes, tailEst, nullptr, 0);
                    if (flushed > 0)
                        pushResampled(resampBuf.data(), flushed);
                }
                if (filterChain.graph && av_buffersrc_add_frame(filterChain.src, nullptr) >= 0) {
                    while (av_buffersink_get_frame(filterChain.sink, sinkFrame) >= 0) {
                        writeAllToOut(reinterpret_cast<const float *>(sinkFrame->data[0]), sinkFrame->nb_samples);
                        av_frame_unref(sinkFrame);
                    }
                }

                out.setFinished(true);
                while (!abort.load(std::memory_order_acquire) && !out.isDrained()) {
                    if (seekTargetMs.load(std::memory_order_acquire) >= 0)
                        break;
                    if (dummyOutput)
                        out.drainDummy(2048);
                    else {
                        QMutexLocker lock(&wakeMutex);
                        wakeCond.wait(&wakeMutex, 12);
                    }
                    emitTimeIfDue(false);
                }
                if (seekTargetMs.load(std::memory_order_acquire) >= 0)
                    continue;
                if (abort.load(std::memory_order_acquire))
                    return;

                emitTimeIfDue(true);
                QMetaObject::invokeMethod(
                    owner,
                    [o = owner, g = gen] {
                        if (o->m_sessionGen != g)
                            return;
                        o->setState(NativeAudioPlayer::Ended);
                        emit o->endReached();
                    },
                    Qt::QueuedConnection);
                return;
            }
        }
    }
};

// ---------------------------------------------------------------------------
// NativeAudioPlayer public interface

NativeAudioPlayer::NativeAudioPlayer(QObject *parent) : QObject(parent)
{
    m_volume = prefs().integer("audio/volume");
    m_stereoMode = prefs().integer("audio/stereoMode");
    if (m_stereoMode < 1 || m_stereoMode > 5)
        m_stereoMode = 1;
    m_deviceId = prefs().string("audio/device");
}

NativeAudioPlayer::~NativeAudioPlayer()
{
    stopWorker();
}

void NativeAudioPlayer::stopWorker()
{
    ++m_sessionGen;
    if (m_worker) {
        m_worker->requestAbort();
        m_worker->wait();
        delete m_worker;
        m_worker = nullptr;
    }
}

void NativeAudioPlayer::setState(State s)
{
    if (m_state == s)
        return;
    m_state = s;
    emit stateChanged(s);
}

void NativeAudioPlayer::applyOutputGain()
{
    if (m_worker) {
        const float gain = PipeWireOut::volumePercentToGain(m_volume) *
                           m_replayGainLinear.load(std::memory_order_relaxed);
        m_worker->out.setVolume(gain);
        m_worker->out.setMuted(m_muted);
    }
}

void NativeAudioPlayer::pushFilterSpecToWorker()
{
    if (!m_worker)
        return;
    const QString spec = buildAudioFilterSpec(m_rate, fx().data());
    {
        QMutexLocker lock(&m_worker->filterMutex);
        m_worker->wantedFilterSpec = spec;
    }
    m_worker->filtersDirty.store(true, std::memory_order_release);
}

void NativeAudioPlayer::startWorker(const QString &location, qint64 startMs, bool paused)
{
    stopWorker();
    auto *w = new Worker;
    w->owner = this;
    w->gen = m_sessionGen;
    w->location = location;
    w->startMs = std::max<qint64>(0, startMs);
    w->startPaused = paused;
    w->dummyOutput = m_dummyOutput.load(std::memory_order_relaxed) ||
                     prefs().string("audio/output") == QLatin1String("dummy");
    w->deviceId = m_deviceId;
    w->replayGainMode = prefs().string("audio/replayGain");
    w->wantedFilterSpec = buildAudioFilterSpec(m_rate, fx().data());
    m_worker = w;
    w->start();
}

void NativeAudioPlayer::open(const QString &location, qint64 startMs, bool startPaused)
{
    stopWorker();
    m_location = location;
    m_title.clear();
    m_artist.clear();
    m_album.clear();
    m_artwork.clear();
    m_length.store(0, std::memory_order_release);
    m_lastTime.store(std::max<qint64>(0, startMs), std::memory_order_release);
    m_seekable.store(false, std::memory_order_release);
    m_replayGainLinear.store(1.0f, std::memory_order_relaxed);
    m_deferredPlay = false;

    // Seed immediate metadata/duration from MusicIndex for instant UI feedback.
    const QUrl url(location);
    const QString localPath = url.isLocalFile() ? url.toLocalFile() : location;
    if (const MusicIndex::Track *t = musicIndex().track(localPath)) {
        m_title = t->displayTitle();
        m_artist = t->artist;
        m_album = t->album;
        m_artwork = t->art;
        if (t->duration > 0)
            m_length.store(t->duration, std::memory_order_release);
    }

    emit mediaChanged();
    if (!m_title.isEmpty() || !m_artist.isEmpty() || !m_artwork.isEmpty())
        emit metaChanged();
    if (m_length.load(std::memory_order_acquire) > 0)
        emit lengthChanged(m_length.load(std::memory_order_acquire));

    if (startPaused) {
        // Session restore / paused open: never touch audio hardware until play() is requested.
        m_deferredPlay = true;
        setState(Paused);
        emit timeChanged(m_lastTime.load(std::memory_order_acquire));
        return;
    }

    startWorker(location, startMs, false);
}

void NativeAudioPlayer::play()
{
    if (m_location.isEmpty())
        return;
    if (m_deferredPlay) {
        m_deferredPlay = false;
        startWorker(m_location, m_lastTime.load(std::memory_order_acquire), false);
        return;
    }
    if (!m_worker || m_state == Stopped || m_state == Ended || m_state == Error) {
        startWorker(m_location, 0, false);
        return;
    }
    m_worker->paused.store(false, std::memory_order_release);
    m_worker->out.setPaused(false);
    m_worker->requestWake();
    setState(Playing);
}

void NativeAudioPlayer::pause()
{
    if (m_deferredPlay)
        return;
    if (m_worker && m_state != Paused && m_state != Stopped && m_state != Ended && m_state != Idle) {
        m_worker->paused.store(true, std::memory_order_release);
        m_worker->out.setPaused(true);
        setState(Paused);
    }
}

void NativeAudioPlayer::stop()
{
    m_deferredPlay = false;
    stopWorker();
    m_lastTime.store(0, std::memory_order_release);
    setState(Stopped);
}

void NativeAudioPlayer::seek(qint64 ms)
{
    const qint64 len = m_length.load(std::memory_order_acquire);
    const qint64 clamped = len > 0 ? std::clamp<qint64>(ms, 0, len) : std::max<qint64>(0, ms);
    m_lastTime.store(clamped, std::memory_order_release);
    if (m_deferredPlay) {
        emit seeked(clamped);
        emit timeChanged(clamped);
        return;
    }
    if (m_worker) {
        m_worker->seekTargetMs.store(clamped, std::memory_order_release);
        m_worker->requestWake();
    }
}

void NativeAudioPlayer::setVolume(int percent)
{
    percent = std::clamp(percent, 0, 125);
    if (m_volume == percent)
        return;
    m_volume = percent;
    applyOutputGain();
    emit volumeChanged(percent);
}

void NativeAudioPlayer::setMuted(bool muted)
{
    if (m_muted == muted)
        return;
    m_muted = muted;
    applyOutputGain();
    emit mutedChanged(muted);
}

void NativeAudioPlayer::setRate(float rate)
{
    rate = std::clamp(rate, 0.25f, 4.0f);
    if (std::abs(m_rate - rate) < 0.001f)
        return;
    m_rate = rate;
    pushFilterSpecToWorker();
    emit rateChanged(rate);
}

void NativeAudioPlayer::setStereoMode(int mode)
{
    if (mode < 1 || mode > 5)
        mode = 1;
    m_stereoMode = mode;
    if (m_worker)
        m_worker->out.setStereoMode(mode);
}

void NativeAudioPlayer::setAudioDevice(const QString &id)
{
    if (m_deviceId == id)
        return;
    m_deviceId = id;
    if (m_worker && !m_location.isEmpty()) {
        const qint64 pos = time();
        const bool wasPaused = (m_state == Paused);
        startWorker(m_location, pos, wasPaused);
    }
}

void NativeAudioPlayer::markFiltersDirty()
{
    pushFilterSpecToWorker();
}

void NativeAudioPlayer::setPcmTap(PipeWireOut::PcmTap tap)
{
    {
        QMutexLocker lock(&m_tapMutex);
        m_pcmTap = tap;
    }
    if (m_worker)
        m_worker->out.setPcmTap(std::move(tap));
}

qint64 NativeAudioPlayer::time() const
{
    if (m_worker && !m_deferredPlay)
        return m_worker->currentTimeMs.load(std::memory_order_acquire);
    return m_lastTime.load(std::memory_order_acquire);
}

QString NativeAudioPlayer::title() const
{
    if (!m_title.isEmpty())
        return m_title;
    const QUrl url(m_location);
    const QString path = url.isLocalFile() ? url.toLocalFile() : m_location;
    const QString base = QFileInfo(path).completeBaseName();
    return base.isEmpty() ? m_location : base;
}

NativeAudioPlayer::TrackMeta NativeAudioPlayer::trackMeta() const
{
    QMutexLocker lock(&m_metaMutex);
    return m_trackMeta;
}
