#include "nativeaudio.h"
#include "datafile.h"
#include "effects.h"
#include "locations.h"
#include "musicindex.h"
#include "nativeaudiodsp.h"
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
#include <QWaitCondition>

#include <algorithm>
#include <cmath>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/replaygain.h>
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

// Parses ReplayGain tags, Opus R128 gains, or FFmpeg AVReplayGain side data into
// a linear gain multiplier, clamped against peak to prevent digital clipping.
float parseReplayGainLinear(const AVDictionary *fmtMeta, const AVStream *st, const QString &mode)
{
    if (mode != QLatin1String("track") && mode != QLatin1String("album"))
        return 1.0f;
    const AVDictionary *stMeta = st ? st->metadata : nullptr;
    auto readKey = [&](const char *k) -> QString {
        QString v = dictValue(stMeta, {k});
        if (v.isEmpty())
            v = dictValue(fmtMeta, {k});
        return v;
    };
    const bool album = (mode == QLatin1String("album"));
    float db = 0.0f;
    bool haveDb = false;
    float peak = 0.0f;

    // 1. FFmpeg parsed AV_PKT_DATA_REPLAYGAIN side data.
    if (st && st->codecpar) {
        if (const AVPacketSideData *sd = av_packet_side_data_get(
                st->codecpar->coded_side_data, st->codecpar->nb_coded_side_data, AV_PKT_DATA_REPLAYGAIN);
            sd && sd->size >= sizeof(AVReplayGain)) {
            const auto *rg = reinterpret_cast<const AVReplayGain *>(sd->data);
            const int32_t g = (album && rg->album_gain != INT32_MIN) ? rg->album_gain : rg->track_gain;
            const uint32_t pk = (album && rg->album_peak != 0) ? rg->album_peak : rg->track_peak;
            if (g != INT32_MIN) {
                db = float(g) / 100000.0f;
                haveDb = true;
            }
            if (pk != 0)
                peak = float(pk) / 100000.0f;
        }
    }

    // 2. Standard replaygain_* tags.
    if (!haveDb) {
        QString raw = album ? readKey("replaygain_album_gain") : readKey("replaygain_track_gain");
        if (raw.isEmpty())
            raw = readKey("replaygain_track_gain");
        if (!raw.isEmpty()) {
            raw.remove(QStringLiteral("dB"), Qt::CaseInsensitive);
            bool ok = false;
            const float parsed = raw.trimmed().toFloat(&ok);
            if (ok && std::isfinite(parsed)) {
                db = parsed;
                haveDb = true;
            }
        }
    }

    // 3. Opus R128_*_GAIN (Q7.8 dB relative to -23 LUFS; +5 dB aligns with -18 LUFS ReplayGain).
    if (!haveDb) {
        QString raw = album ? readKey("R128_ALBUM_GAIN") : readKey("R128_TRACK_GAIN");
        if (raw.isEmpty())
            raw = readKey("R128_TRACK_GAIN");
        if (!raw.isEmpty()) {
            bool ok = false;
            const int q78 = raw.trimmed().toInt(&ok);
            if (ok) {
                db = float(q78) / 256.0f + 5.0f;
                haveDb = true;
            }
        }
    }
    if (!haveDb)
        return 1.0f;

    if (peak <= 0.0f) {
        QString rawPk = album ? readKey("replaygain_album_peak") : readKey("replaygain_track_peak");
        if (rawPk.isEmpty())
            rawPk = readKey("replaygain_track_peak");
        bool ok = false;
        const float parsed = rawPk.trimmed().toFloat(&ok);
        if (ok && std::isfinite(parsed) && parsed > 0.0f)
            peak = parsed;
    }

    float linear = std::pow(10.0f, std::clamp(db, -24.0f, 12.0f) / 20.0f);
    if (peak > 0.0f && linear * peak > 1.0f)
        linear = 1.0f / peak;
    return linear;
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
    QString proxyUrl;
    bool allowReconnect = true;
    int initVolume = 80;
    bool initMuted = false;
    int initStereoMode = 1;
    std::atomic<float> activeRate{1.0f};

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

protected:
    void run() override
    {
        AVFormatContext *fmt = nullptr;
        AVCodecContext *codecCtx = nullptr;
        SwrContext *swr = nullptr;
        AVPacket *pkt = nullptr;
        AVFrame *frame = nullptr;
        NativeAudioDsp dsp;

        auto cleanup = qScopeGuard([&] {
            dsp.reset();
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
            if (allowReconnect) {
                av_dict_set(&opts, "reconnect", "1", 0);
                av_dict_set(&opts, "reconnect_streamed", "1", 0);
                av_dict_set(&opts, "reconnect_delay_max", "5", 0);
            }
            av_dict_set(&opts, "icy", "1", 0);
            av_dict_set(&opts, "rw_timeout", "15000000", 0);
            if (!proxyUrl.isEmpty())
                av_dict_set(&opts, "http_proxy", proxyUrl.toUtf8().constData(), 0);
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

        const float rgLinear = parseReplayGainLinear(fmt->metadata, st, replayGainMode);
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

        // Helper to (re-)configure resampler to Float32 interleaved stereo at 48 kHz.
        AVSampleFormat swrInFmt = AV_SAMPLE_FMT_NONE;
        int swrInRate = 0;
        AVChannelLayout swrInLayout{};
        auto ensureSwr = [&](AVSampleFormat fmtIn, int rateIn, const AVChannelLayout &layoutIn) -> bool {
            if (fmtIn == AV_SAMPLE_FMT_NONE)
                return false;
            const int cleanRate = rateIn > 0 ? rateIn : kOutSampleRate;
            AVChannelLayout cleanIn{};
            if (layoutIn.nb_channels > 0)
                av_channel_layout_copy(&cleanIn, &layoutIn);
            else
                av_channel_layout_default(&cleanIn, 2);
            if (swr && swrInFmt == fmtIn && swrInRate == cleanRate &&
                av_channel_layout_compare(&swrInLayout, &cleanIn) == 0) {
                av_channel_layout_uninit(&cleanIn);
                return true;
            }
            swr_free(&swr);
            AVChannelLayout outLayout{};
            av_channel_layout_default(&outLayout, kOutChannels);
            const bool ok = swr_alloc_set_opts2(&swr, &outLayout, AV_SAMPLE_FMT_FLT, kOutSampleRate, &cleanIn, fmtIn,
                                                cleanRate, 0, nullptr) >= 0 &&
                            swr_init(swr) >= 0;
            av_channel_layout_uninit(&outLayout);
            if (ok) {
                av_channel_layout_uninit(&swrInLayout);
                swrInLayout = cleanIn;
                swrInFmt = fmtIn;
                swrInRate = cleanRate;
            } else {
                av_channel_layout_uninit(&cleanIn);
                swr_free(&swr);
            }
            return ok;
        };
        auto cleanupSwrLayout = qScopeGuard([&] { av_channel_layout_uninit(&swrInLayout); });
        if (codecCtx->sample_fmt != AV_SAMPLE_FMT_NONE &&
            !ensureSwr(codecCtx->sample_fmt, codecCtx->sample_rate, codecCtx->ch_layout)) {
            postError(QObject::tr("Could not open “%1”.").arg(location));
            return;
        }

        // Open PipeWire output (or dummy sink for headless tests).
        if (abort.load(std::memory_order_acquire) || gen != owner->m_sessionGen.load(std::memory_order_acquire))
            return;
        if (!out.open({kOutSampleRate, kOutChannels}, deviceId, dummyOutput)) {
            postError(QObject::tr("Could not open “%1”.").arg(location));
            return;
        }
        out.setVolume(PipeWireOut::volumePercentToGain(owner->m_volume.load(std::memory_order_relaxed)) * rgLinear);
        out.setMuted(abort.load(std::memory_order_acquire) ? true : owner->m_muted.load(std::memory_order_relaxed));
        out.setStereoMode(owner->m_stereoMode.load(std::memory_order_relaxed));
        {
            QMutexLocker lock(&owner->m_tapMutex);
            if (!abort.load(std::memory_order_acquire) && gen == owner->m_sessionGen.load(std::memory_order_acquire))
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
                out.flush(0);
                currentTimeMs.store(startMs, std::memory_order_release);
            }
        }

        // Honor pause() requested while still in Opening state as well as startPaused.
        if (startPaused || paused.load(std::memory_order_acquire)) {
            paused.store(true, std::memory_order_release);
            out.setPaused(true);
            postState(NativeAudioPlayer::Paused);
        } else {
            QMetaObject::invokeMethod(
                owner,
                [o = owner, g = gen] {
                    if (o->m_sessionGen == g && (!o->m_worker || !o->m_worker->paused.load(std::memory_order_acquire)))
                        o->setState(NativeAudioPlayer::Playing);
                },
                Qt::QueuedConnection);
        }

        pkt = av_packet_alloc();
        frame = av_frame_alloc();
        if (!pkt || !frame) {
            postError(QObject::tr("Could not open “%1”.").arg(location));
            return;
        }

        // Rate-aware media clock: PipeWire plays post-DSP output frames at 48 kHz,
        // so media time advances by (playedFrames - clockBaseFrames) * clockRate / 48000.
        double clockBaseMs = double(streamPosMs);
        qint64 clockBaseFrames = out.playedFrames();
        float clockRate = std::clamp(activeRate.load(std::memory_order_acquire), 0.25f, 4.0f);
        auto mediaTimeMs = [&]() -> qint64 {
            const qint64 df = std::max<qint64>(0, out.playedFrames() - clockBaseFrames);
            return qint64(std::llround(clockBaseMs + (double(df) * 1000.0 * double(clockRate)) / double(kOutSampleRate)));
        };
        auto anchorMediaClock = [&](qint64 ms, float rateVal) {
            clockBaseMs = double(std::max<qint64>(0, ms));
            clockBaseFrames = out.playedFrames();
            clockRate = std::clamp(rateVal, 0.25f, 4.0f);
        };

        // Build initial DSP chain if tempo != 1.0 or audio effects are active.
        auto syncFilters = [&] {
            filtersDirty.store(false, std::memory_order_relaxed);
            QString spec;
            {
                QMutexLocker lock(&filterMutex);
                spec = wantedFilterSpec;
            }
            const float newRate = std::clamp(activeRate.load(std::memory_order_acquire), 0.25f, 4.0f);
            if (std::abs(newRate - clockRate) > 0.001f)
                anchorMediaClock(mediaTimeMs(), newRate);
            if (spec != dsp.spec())
                dsp.init(kOutSampleRate, spec);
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

        auto writeAllToOut = [&](const float *interleaved, int frames) -> bool {
            int offset = 0;
            while (offset < frames && !abort.load(std::memory_order_acquire)) {
                if (out.hasError())
                    return false;
                if (seekTargetMs.load(std::memory_order_acquire) >= 0)
                    return false;
                if (paused.load(std::memory_order_acquire)) {
                    QMutexLocker lock(&wakeMutex);
                    while (paused.load(std::memory_order_acquire) && !abort.load(std::memory_order_acquire) &&
                           seekTargetMs.load(std::memory_order_acquire) < 0)
                        wakeCond.wait(&wakeMutex);
                    continue;
                }
                const int written = out.writeFrames(interleaved + size_t(offset) * kOutChannels, frames - offset);
                offset += written;
                if (dummyOutput)
                    out.drainDummy(std::max(512, written));
                if (offset < frames) {
                    const int waitMs = out.bufferedFrames() > 12288 ? 40 : 16;
                    QMutexLocker lock(&wakeMutex);
                    wakeCond.wait(&wakeMutex, waitMs);
                }
            }
            return !abort.load(std::memory_order_acquire) && !out.hasError();
        };

        auto emitTimeIfDue = [&](bool force) {
            const qint64 ms = mediaTimeMs();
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
            return dsp.process(pcm, frames, writeAllToOut);
        };

        while (!abort.load(std::memory_order_acquire)) {
            if (out.hasError()) {
                postError(QObject::tr("Could not open “%1”.").arg(location));
                return;
            }
            // Handle seek requests immediately.
            const qint64 reqSeek = seekTargetMs.exchange(-1, std::memory_order_acq_rel);
            if (reqSeek >= 0 && canSeek) {
                const qint64 clampedSeek = durationMs > 0 ? std::clamp<qint64>(reqSeek, 0, durationMs) : std::max<qint64>(0, reqSeek);
                const int64_t targetUs = containerStartUs + clampedSeek * 1000;
                if (av_seek_frame(fmt, -1, targetUs, AVSEEK_FLAG_BACKWARD) >= 0) {
                    avcodec_flush_buffers(codecCtx);
                    if (swr) {
                        swr_close(swr);
                        swr_init(swr);
                    }
                    if (dsp.isActive())
                        dsp.init(kOutSampleRate, dsp.spec());
                    out.flush(0);
                    anchorMediaClock(clampedSeek, activeRate.load(std::memory_order_acquire));
                    demuxEof = false;
                    decoderFlushed = false;
                    clockSynced = false; // re-anchor to actual post-seek decoded PTS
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
                        if (avcodec_send_packet(codecCtx, nullptr) < 0)
                            decoderFlushed = true;
                    } else if (!abort.load(std::memory_order_acquire)) {
                        // Stream read error -> treat as EOF if already played data, else error.
                        if (out.playedFrames() > 0) {
                            demuxEof = true;
                            if (avcodec_send_packet(codecCtx, nullptr) < 0)
                                decoderFlushed = true;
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
                if (rec == AVERROR(EAGAIN)) {
                    if (demuxEof) {
                        const int rc = avcodec_send_packet(codecCtx, nullptr);
                        if (rc < 0)
                            decoderFlushed = true;
                    }
                    break;
                }
                if (rec == AVERROR_EOF) {
                    decoderFlushed = true;
                    break;
                }
                if (rec < 0) {
                    if (demuxEof)
                        decoderFlushed = true;
                    break;
                }

                if (!clockSynced && frame->pts != AV_NOPTS_VALUE && st->time_base.den > 0) {
                    const qint64 frameMs =
                        std::max<qint64>(0, av_rescale_q(frame->pts, st->time_base, AVRational{1, 1000}) -
                                                containerStartUs / 1000);
                    anchorMediaClock(frameMs, activeRate.load(std::memory_order_acquire));
                    clockSynced = true;
                }

                if (!ensureSwr(AVSampleFormat(frame->format), frame->sample_rate, frame->ch_layout)) {
                    av_frame_unref(frame);
                    continue;
                }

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
                if (swr) {
                    const int tailEst = swr_get_out_samples(swr, 0) + 64;
                    if (tailEst > 0) {
                        if (int(resampBuf.size()) < tailEst * kOutChannels)
                            resampBuf.resize(size_t(tailEst) * kOutChannels);
                        uint8_t *outPlanes[1] = {reinterpret_cast<uint8_t *>(resampBuf.data())};
                        const int flushed = swr_convert(swr, outPlanes, tailEst, nullptr, 0);
                        if (flushed > 0)
                            pushResampled(resampBuf.data(), flushed);
                    }
                }
                dsp.flush(writeAllToOut);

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
    m_volume.store(prefs().integer("audio/volume"), std::memory_order_relaxed);
    const int sm = prefs().integer("audio/stereoMode");
    m_stereoMode.store((sm >= 1 && sm <= 5) ? sm : 1, std::memory_order_relaxed);
    m_deviceId = prefs().string("audio/device");
}

NativeAudioPlayer::~NativeAudioPlayer()
{
    stopWorker(true);
    const QList<QThread *> retiring = m_retiring;
    m_retiring.clear();
    for (QThread *t : retiring) {
        if (!t)
            continue;
        t->disconnect(this);
        t->wait();
        delete t;
    }
}

void NativeAudioPlayer::stopWorker(bool waitSync)
{
    m_sessionGen.fetch_add(1, std::memory_order_acq_rel);
    if (m_worker) {
        Worker *w = m_worker;
        m_worker = nullptr;
        w->out.setMuted(true);
        w->out.setPcmTap({});
        w->requestAbort();
        if (waitSync) {
            w->wait();
            delete w;
        } else {
            // Connect BEFORE checking isFinished() to avoid a TOCTOU leak in m_retiring.
            m_retiring.append(w);
            connect(w, &QThread::finished, this, [this, w] {
                if (m_retiring.removeAll(w) > 0)
                    w->deleteLater();
            });
            if (w->isFinished() && m_retiring.removeAll(w) > 0) {
                w->disconnect(this);
                w->wait();
                delete w;
            }
        }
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
        const float gain = PipeWireOut::volumePercentToGain(m_volume.load(std::memory_order_relaxed)) *
                           m_replayGainLinear.load(std::memory_order_relaxed);
        m_worker->out.setVolume(gain);
        m_worker->out.setMuted(m_muted.load(std::memory_order_relaxed));
    }
}

void NativeAudioPlayer::pushFilterSpecToWorker()
{
    if (!m_worker)
        return;
    const float r = m_rate.load(std::memory_order_relaxed);
    const QString spec = NativeAudioDsp::buildFilterSpec(r, fx().data(), kOutSampleRate, prefs().flag("audio/timeStretch"));
    {
        QMutexLocker lock(&m_worker->filterMutex);
        m_worker->wantedFilterSpec = spec;
    }
    m_worker->activeRate.store(r, std::memory_order_release);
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
    w->dummyOutput = prefs().string("audio/output") == QLatin1String("dummy");
    w->deviceId = m_deviceId;
    w->replayGainMode = prefs().string("audio/replayGain");
    w->proxyUrl = prefs().string("network/proxy").trimmed();
    w->allowReconnect = prefs().flag("network/reconnect");
    w->initVolume = m_volume.load(std::memory_order_relaxed);
    w->initMuted = m_muted.load(std::memory_order_relaxed);
    w->initStereoMode = m_stereoMode.load(std::memory_order_relaxed);
    const float r = m_rate.load(std::memory_order_relaxed);
    w->activeRate.store(r, std::memory_order_relaxed);
    w->wantedFilterSpec =
        NativeAudioDsp::buildFilterSpec(r, fx().data(), kOutSampleRate, prefs().flag("audio/timeStretch"));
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
    if (m_volume.exchange(percent, std::memory_order_relaxed) == percent)
        return;
    applyOutputGain();
    emit volumeChanged(percent);
}

void NativeAudioPlayer::setMuted(bool muted)
{
    if (m_muted.exchange(muted, std::memory_order_relaxed) == muted)
        return;
    applyOutputGain();
    emit mutedChanged(muted);
}

void NativeAudioPlayer::setRate(float rate)
{
    rate = std::clamp(rate, 0.25f, 4.0f);
    if (std::abs(m_rate.load(std::memory_order_relaxed) - rate) < 0.001f)
        return;
    m_rate.store(rate, std::memory_order_relaxed);
    pushFilterSpecToWorker();
    emit rateChanged(rate);
}

void NativeAudioPlayer::setStereoMode(int mode)
{
    if (mode < 1 || mode > 5)
        mode = 1;
    m_stereoMode.store(mode, std::memory_order_relaxed);
    if (m_worker)
        m_worker->out.setStereoMode(mode);
}

void NativeAudioPlayer::setAudioDevice(const QString &id)
{
    if (m_deviceId == id)
        return;
    m_deviceId = id;
    if (m_worker && !m_location.isEmpty() && (m_state == Playing || m_state == Paused || m_state == Opening)) {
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
    if (!tap) {
        for (QThread *t : std::as_const(m_retiring)) {
            if (auto *w = static_cast<Worker *>(t))
                w->out.setPcmTap({});
        }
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
