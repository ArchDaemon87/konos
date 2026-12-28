#include "nativevideo.h"
#include "effects.h"
#include "locations.h"
#include "nativeaudiodsp.h"
#include "prefs.h"
#include "version.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QScopeGuard>
#include <QThread>
#include <QUrl>
#include <QWaitCondition>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#ifdef KONOS_HAS_AVDEVICE
#include <libavdevice/avdevice.h>
#endif
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/hwcontext.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace {

constexpr int kOutSampleRate = 48000;
constexpr int kOutChannels = 2;
constexpr size_t kMaxVideoQueueBytes = 24 * 1024 * 1024;
constexpr size_t kMaxAudioQueueBytes = 4 * 1024 * 1024;
constexpr size_t kMaxVideoQueuePackets = 180;
constexpr size_t kMaxAudioQueuePackets = 256;

QString dictVal(const AVDictionary *dict, std::initializer_list<const char *> keys)
{
    if (!dict)
        return {};
    for (const char *k : keys) {
        if (const AVDictionaryEntry *e = av_dict_get(dict, k, nullptr, 0); e && e->value && *e->value)
            return QString::fromUtf8(e->value).trimmed();
    }
    return {};
}

// Live zero-reencode MPEG-TS stream-copy recorder driven directly by the demux loop.
struct LiveRecorder {
    AVFormatContext *outFmt = nullptr;
    int inVideoIdx = -1;
    int inAudioIdx = -1;
    int outVideoIdx = -1;
    int outAudioIdx = -1;
    bool gotVideoKey = false;
    bool headerWritten = false;
    int64_t baseUs = AV_NOPTS_VALUE;
    int64_t lastVideoDts = AV_NOPTS_VALUE;
    int64_t lastAudioDts = AV_NOPTS_VALUE;
    QString path;

    bool isOpen() const { return outFmt != nullptr && headerWritten; }

    bool start(const QString &filePath, AVFormatContext *inFmt, int vIdx, int aIdx)
    {
        stop();
        if (filePath.isEmpty() || !inFmt || (vIdx < 0 && aIdx < 0))
            return false;
        QDir().mkpath(QFileInfo(filePath).absolutePath());
        const QByteArray enc = QFile::encodeName(filePath);
        if (avformat_alloc_output_context2(&outFmt, nullptr, "mpegts", enc.constData()) < 0 || !outFmt) {
            stop();
            return false;
        }
        auto addStream = [&](int inIdx) -> int {
            if (inIdx < 0 || unsigned(inIdx) >= inFmt->nb_streams)
                return -1;
            const AVStream *inSt = inFmt->streams[inIdx];
            AVStream *outSt = avformat_new_stream(outFmt, nullptr);
            if (!outSt)
                return -1;
            if (avcodec_parameters_copy(outSt->codecpar, inSt->codecpar) < 0)
                return -1;
            outSt->codecpar->codec_tag = 0;
            outSt->time_base = inSt->time_base;
            return outSt->index;
        };
        outVideoIdx = addStream(vIdx);
        outAudioIdx = addStream(aIdx);
        if (outVideoIdx < 0 && outAudioIdx < 0) {
            stop();
            return false;
        }
        if (!(outFmt->oformat->flags & AVFMT_NOFILE)) {
            if (avio_open(&outFmt->pb, enc.constData(), AVIO_FLAG_WRITE) < 0) {
                stop();
                return false;
            }
        }
        if (avformat_write_header(outFmt, nullptr) < 0) {
            stop();
            return false;
        }
        headerWritten = true;
        inVideoIdx = outVideoIdx >= 0 ? vIdx : -1;
        inAudioIdx = outAudioIdx >= 0 ? aIdx : -1;
        gotVideoKey = (inVideoIdx < 0);
        baseUs = AV_NOPTS_VALUE;
        lastVideoDts = lastAudioDts = AV_NOPTS_VALUE;
        path = filePath;
        return true;
    }

    void writePacket(AVFormatContext *inFmt, const AVPacket *src)
    {
        if (!outFmt || !headerWritten || !inFmt || !src)
            return;
        int outIdx = -1;
        int64_t *lastDts = nullptr;
        if (src->stream_index == inVideoIdx && outVideoIdx >= 0) {
            if (!gotVideoKey) {
                if (!(src->flags & AV_PKT_FLAG_KEY))
                    return;
                gotVideoKey = true;
            }
            outIdx = outVideoIdx;
            lastDts = &lastVideoDts;
        } else if (src->stream_index == inAudioIdx && outAudioIdx >= 0) {
            if (!gotVideoKey)
                return;
            outIdx = outAudioIdx;
            lastDts = &lastAudioDts;
        } else {
            return;
        }
        AVPacket *dup = av_packet_clone(src);
        if (!dup)
            return;
        const AVStream *inSt = inFmt->streams[src->stream_index];
        const AVStream *outSt = outFmt->streams[outIdx];
        const int64_t refDts = dup->dts != AV_NOPTS_VALUE ? dup->dts : dup->pts;
        if (refDts != AV_NOPTS_VALUE && inSt->time_base.den > 0) {
            const int64_t pktUs = av_rescale_q(refDts, inSt->time_base, AVRational{1, AV_TIME_BASE});
            if (baseUs == AV_NOPTS_VALUE)
                baseUs = pktUs;
            const int64_t baseInTb = av_rescale_q(baseUs, AVRational{1, AV_TIME_BASE}, inSt->time_base);
            if (dup->pts != AV_NOPTS_VALUE)
                dup->pts -= baseInTb;
            if (dup->dts != AV_NOPTS_VALUE)
                dup->dts -= baseInTb;
        }
        av_packet_rescale_ts(dup, inSt->time_base, outSt->time_base);
        // Ensure monotonically increasing DTS (preserving PTS >= DTS for B-frames).
        if (dup->dts != AV_NOPTS_VALUE) {
            if (dup->dts < 0) {
                const int64_t shift = -dup->dts;
                dup->dts = 0;
                if (dup->pts != AV_NOPTS_VALUE)
                    dup->pts += shift;
            }
            if (*lastDts != AV_NOPTS_VALUE && dup->dts <= *lastDts) {
                const int64_t shift = (*lastDts + 1) - dup->dts;
                dup->dts = *lastDts + 1;
                if (dup->pts != AV_NOPTS_VALUE && dup->pts < dup->dts)
                    dup->pts += shift;
            }
            *lastDts = dup->dts;
        }
        dup->stream_index = outIdx;
        dup->pos = -1;
        av_interleaved_write_frame(outFmt, dup);
        av_packet_free(&dup);
    }

    void stop()
    {
        if (outFmt) {
            if (outFmt->pb) {
                if (headerWritten)
                    av_write_trailer(outFmt);
                avio_closep(&outFmt->pb);
            }
            avformat_free_context(outFmt);
            outFmt = nullptr;
        }
        headerWritten = false;
        inVideoIdx = inAudioIdx = outVideoIdx = outAudioIdx = -1;
        gotVideoKey = false;
        baseUs = lastVideoDts = lastAudioDts = AV_NOPTS_VALUE;
        path.clear();
    }

    ~LiveRecorder() { stop(); }
};

// Thread-safe bounded packet queue with serial tags for instant seek flushing.
struct PacketQueue {
    struct Entry {
        AVPacket *pkt = nullptr; // nullptr => EOF sentinel
        quint64 serial = 0;
        bool isEof = false;
    };

    size_t maxBytes = 0;
    size_t maxPackets = 0;
    size_t bytes = 0;
    std::atomic<quint64> serial{1};
    bool aborted = false;
    std::function<void()> onSpaceFreed;
    QMutex mutex;
    QWaitCondition notEmpty;
    QWaitCondition notFull;
    std::deque<Entry> queue;

    void clearLocked()
    {
        for (Entry &e : queue) {
            if (e.pkt)
                av_packet_free(&e.pkt);
        }
        queue.clear();
        bytes = 0;
    }

    ~PacketQueue()
    {
        QMutexLocker lock(&mutex);
        clearLocked();
    }

    void flush()
    {
        std::function<void()> wake;
        {
            QMutexLocker lock(&mutex);
            clearLocked();
            serial.fetch_add(1, std::memory_order_acq_rel);
            notFull.wakeAll();
            notEmpty.wakeAll();
            wake = onSpaceFreed;
        }
        if (wake)
            wake();
    }

    void abort()
    {
        QMutexLocker lock(&mutex);
        aborted = true;
        clearLocked();
        notFull.wakeAll();
        notEmpty.wakeAll();
    }

    bool isEmpty()
    {
        QMutexLocker lock(&mutex);
        return queue.empty();
    }

    bool tryPush(AVPacket *src, bool allowOverflow = false)
    {
        QMutexLocker lock(&mutex);
        const size_t capBytes = allowOverflow ? (maxBytes * 4) : maxBytes;
        const size_t capPkts = allowOverflow ? (maxPackets * 4) : maxPackets;
        if (aborted || bytes >= capBytes || queue.size() >= capPkts)
            return false;
        AVPacket *copy = av_packet_alloc();
        if (!copy)
            return false;
        av_packet_move_ref(copy, src);
        const size_t sz = size_t(std::max(0, copy->size));
        bytes += sz;
        queue.push_back({copy, serial.load(std::memory_order_relaxed), false});
        notEmpty.wakeOne();
        return true;
    }

    bool push(AVPacket *src, quint64 *outSerial = nullptr)
    {
        QMutexLocker lock(&mutex);
        while (!aborted && (bytes >= maxBytes || queue.size() >= maxPackets))
            notFull.wait(&mutex, 20);
        if (aborted)
            return false;
        AVPacket *copy = av_packet_alloc();
        if (!copy)
            return false;
        av_packet_move_ref(copy, src);
        const size_t sz = size_t(std::max(0, copy->size));
        bytes += sz;
        const quint64 s = serial.load(std::memory_order_relaxed);
        queue.push_back({copy, s, false});
        if (outSerial)
            *outSerial = s;
        notEmpty.wakeOne();
        return true;
    }

    void pushEof()
    {
        QMutexLocker lock(&mutex);
        if (aborted)
            return;
        queue.push_back({nullptr, serial.load(std::memory_order_relaxed), true});
        notEmpty.wakeAll();
    }

    // Returns false if aborted; sets isEof=true for EOF sentinel.
    bool pop(AVPacket *dst, quint64 &pktSerial, bool &isEof)
    {
        std::function<void()> wake;
        {
            QMutexLocker lock(&mutex);
            while (!aborted && queue.empty())
                notEmpty.wait(&mutex, 20);
            if (aborted)
                return false;
            Entry e = queue.front();
            queue.pop_front();
            pktSerial = e.serial;
            isEof = e.isEof;
            if (e.pkt) {
                const size_t sz = size_t(std::max(0, e.pkt->size));
                bytes = bytes >= sz ? bytes - sz : 0;
                av_packet_move_ref(dst, e.pkt);
                av_packet_free(&e.pkt);
            }
            notFull.wakeOne();
            wake = onSpaceFreed;
        }
        if (wake)
            wake();
        return true;
    }

    quint64 currentSerial() const
    {
        return serial.load(std::memory_order_acquire);
    }
};

// On-demand yadif deinterlacer: only instantiated when frames are interlaced
// (or user forces a deinterlace mode), keeping progressive video zero-overhead.
struct VideoDeintGraph {
    AVFilterGraph *graph = nullptr;
    AVFilterContext *src = nullptr;
    AVFilterContext *sink = nullptr;
    int width = 0, height = 0;
    AVPixelFormat pixFmt = AV_PIX_FMT_NONE;
    QString mode;

    void reset()
    {
        avfilter_graph_free(&graph);
        src = nullptr;
        sink = nullptr;
        width = height = 0;
        pixFmt = AV_PIX_FMT_NONE;
        mode.clear();
    }

    bool init(int w, int h, AVPixelFormat fmt, AVRational timeBase, AVRational sar, const QString &deintMode)
    {
        reset();
        if (w <= 0 || h <= 0 || fmt == AV_PIX_FMT_NONE)
            return false;
        graph = avfilter_graph_alloc();
        if (!graph)
            return false;
        const AVFilter *buffer = avfilter_get_by_name("buffer");
        const AVFilter *buffersink = avfilter_get_by_name("buffersink");
        if (!buffer || !buffersink) {
            reset();
            return false;
        }
        const int tbNum = timeBase.num > 0 ? timeBase.num : 1;
        const int tbDen = timeBase.den > 0 ? timeBase.den : 1000;
        const int sarNum = sar.num > 0 ? sar.num : 1;
        const int sarDen = sar.den > 0 ? sar.den : 1;
        const QByteArray args = QStringLiteral("video_size=%1x%2:pix_fmt=%3:time_base=%4/%5:pixel_aspect=%6/%7")
                                    .arg(w)
                                    .arg(h)
                                    .arg(int(fmt))
                                    .arg(tbNum)
                                    .arg(tbDen)
                                    .arg(sarNum)
                                    .arg(sarDen)
                                    .toUtf8();
        if (avfilter_graph_create_filter(&src, buffer, "in", args.constData(), nullptr, graph) < 0 ||
            avfilter_graph_create_filter(&sink, buffersink, "out", nullptr, nullptr, graph) < 0) {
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
        const QByteArray spec = (deintMode == QLatin1String("yadif2x") || deintMode == QLatin1String("bob"))
                                    ? QByteArrayLiteral("yadif=mode=1:parity=-1:deint=0")
                                    : (deintMode == QLatin1String("auto")
                                           ? QByteArrayLiteral("yadif=mode=0:parity=-1:deint=1")
                                           : QByteArrayLiteral("yadif=mode=0:parity=-1:deint=0"));
        const int rc = avfilter_graph_parse_ptr(graph, spec.constData(), &inputs, &outputs, nullptr);
        avfilter_inout_free(&inputs);
        avfilter_inout_free(&outputs);
        if (rc < 0 || avfilter_graph_config(graph, nullptr) < 0) {
            reset();
            return false;
        }
        width = w;
        height = h;
        pixFmt = fmt;
        mode = deintMode;
        return true;
    }

    ~VideoDeintGraph() { reset(); }
};

AVPixelFormat selectVaapiFormat(AVCodecContext *, const AVPixelFormat *pixFmts)
{
    for (const AVPixelFormat *p = pixFmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_VAAPI)
            return AV_PIX_FMT_VAAPI;
    }
    return pixFmts[0];
}

bool codecSupportsVaapi(const AVCodec *codec)
{
    if (!codec)
        return false;
    for (int i = 0;; ++i) {
        const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
        if (!cfg)
            break;
        if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) && cfg->device_type == AV_HWDEVICE_TYPE_VAAPI)
            return true;
    }
    return false;
}

QString formatStreamLabel(const AVStream *st, int indexWithinType)
{
    const QString title = dictVal(st->metadata, {"title"});
    const QString lang = dictVal(st->metadata, {"language"});
    const QString codec = QString::fromUtf8(avcodec_get_name(st->codecpar->codec_id)).toUpper();
    QString name = !title.isEmpty() ? title : QObject::tr("Track %1").arg(indexWithinType + 1);
    if (!lang.isEmpty() && !name.contains(lang, Qt::CaseInsensitive))
        name += QStringLiteral(" [%1]").arg(lang);
    else if (title.isEmpty() && !codec.isEmpty())
        name += QStringLiteral(" (%1)").arg(codec);
    return name;
}

} // namespace

// ---------------------------------------------------------------------------
// Session: Demux thread + Audio decode thread + Video decode/present thread

class NativeVideoPlayer::Session : public QThread {
public:
    NativeVideoPlayer *owner = nullptr;
    quint64 gen = 0;
    QString location;
    qint64 startMs = 0;
    bool startPaused = false;
    bool dummyOutput = false;
    bool wantHwDecode = true;
    int decodeThreads = 0;
    QString deviceId;
    QString proxyUrl;
    int preferredResolution = 0;

    PipeWireOut out;
    PacketQueue videoQ;
    PacketQueue audioQ;

    std::atomic<bool> abort{false};
    std::atomic<bool> paused{false};
    std::atomic<qint64> seekTargetMs{-1};
    std::atomic<int> switchAudioStream{-2}; // -2: no change, -1: off, >=0: stream index
    std::atomic<int> switchVideoStream{-2};
    std::atomic<int> switchSubStream{-2};
    std::atomic<bool> externalAssActive{false};
    std::atomic<bool> filtersDirty{false};
    std::atomic<bool> deintDirty{true};
    std::atomic<bool> recordDirty{false};
    std::atomic<float> rate{1.0f};
    std::atomic<qint64> audioDelayMs{0};
    std::atomic<qint64> currentTimeMs{0};
    bool allowReconnect = true;
    bool dropLateFrames = true;
    int skipLoopMode = 0;
    bool fastDecode = false;

    // Shared master clock (in media seconds).
    mutable QMutex clockMutex;
    bool hasAudioClock = false;
    double clockBaseSec = 0.0;       // media seconds at clockBaseFrame / wallClock start
    qint64 clockBaseFrames = 0;      // out.playedFrames() when clockBaseSec was anchored
    QElapsedTimer wallClock;         // fallback clock when file has no audio stream
    double wallAccumSec = 0.0;       // accumulated media seconds before last pause/rate change
    bool wallRunning = false;

    QMutex filterMutex;
    QString wantedFilterSpec;
    QString deinterlaceMode;
    bool wantedRecording = false;
    QString wantedRecordPath;

    QMutex wakeMutex;
    QWaitCondition wakeCond;

    // EOF coordination across audio & video threads.
    std::atomic<bool> videoFinished{false};
    std::atomic<bool> audioFinished{false};

    Session()
    {
        videoQ.maxBytes = kMaxVideoQueueBytes;
        videoQ.maxPackets = kMaxVideoQueuePackets;
        audioQ.maxBytes = kMaxAudioQueueBytes;
        audioQ.maxPackets = kMaxAudioQueuePackets;
        videoQ.onSpaceFreed = [this] { requestWake(); };
        audioQ.onSpaceFreed = [this] { requestWake(); };
    }

    void requestWake()
    {
        QMutexLocker lock(&wakeMutex);
        wakeCond.wakeAll();
    }

    void requestAbort()
    {
        abort.store(true, std::memory_order_release);
        videoQ.abort();
        audioQ.abort();
        requestWake();
    }

    void anchorAudioClock(double mediaSec)
    {
        QMutexLocker lock(&clockMutex);
        hasAudioClock = true;
        clockBaseSec = mediaSec;
        clockBaseFrames = out.playedFrames();
    }

    void anchorWallClock(double mediaSec, bool running)
    {
        QMutexLocker lock(&clockMutex);
        hasAudioClock = false;
        wallAccumSec = mediaSec;
        wallRunning = running;
        wallClock.restart();
    }

    void setClockPaused(bool p)
    {
        QMutexLocker lock(&clockMutex);
        const double r = double(rate.load(std::memory_order_relaxed));
        if (!hasAudioClock) {
            if (p && wallRunning) {
                wallAccumSec += double(wallClock.nsecsElapsed()) * 1e-9 * r;
                wallRunning = false;
            } else if (!p && !wallRunning) {
                wallClock.restart();
                wallRunning = true;
            }
        }
    }

    void updateClockRate(float oldRate, float newRate)
    {
        QMutexLocker lock(&clockMutex);
        if (hasAudioClock) {
            const qint64 played = out.playedFrames();
            const qint64 delta = std::max<qint64>(0, played - clockBaseFrames);
            clockBaseSec += (double(delta) / double(kOutSampleRate)) * double(oldRate);
            clockBaseFrames = played;
        } else if (wallRunning) {
            wallAccumSec += double(wallClock.nsecsElapsed()) * 1e-9 * double(oldRate);
            wallClock.restart();
        }
        rate.store(newRate, std::memory_order_release);
    }

    double masterClockSec() const
    {
        QMutexLocker lock(&clockMutex);
        const double r = double(rate.load(std::memory_order_acquire));
        if (hasAudioClock) {
            const qint64 played = out.playedFrames();
            const qint64 delta = std::max<qint64>(0, played - clockBaseFrames);
            return clockBaseSec + (double(delta) / double(kOutSampleRate)) * r;
        }
        if (wallRunning)
            return wallAccumSec + double(wallClock.nsecsElapsed()) * 1e-9 * r;
        return wallAccumSec;
    }

protected:
    void run() override
    {
        AVFormatContext *fmt = nullptr;
        auto cleanupFmt = qScopeGuard([&] {
            avformat_close_input(&fmt);
            out.close();
        });

        auto postState = [this](NativeVideoPlayer::State s) {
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
                    o->setState(NativeVideoPlayer::Error);
                    emit o->errorOccurred(msg);
                },
                Qt::QueuedConnection);
        };

        postState(NativeVideoPlayer::Opening);

        const QUrl url(location);
        const bool isV4l2 = location.startsWith(QLatin1String("v4l2://"));
        const bool isPulse = location.startsWith(QLatin1String("pulse://"));
        const bool isCapture = isV4l2 || isPulse;
        const bool isRemote = !isCapture && locations::isUrl(location) && !url.isLocalFile();
        QString openTarget = url.isLocalFile() ? url.toLocalFile() : location;
        const AVInputFormat *forcedInFmt = nullptr;
#ifdef KONOS_HAS_AVDEVICE
        if (isCapture) {
            static std::once_flag devOnce;
            std::call_once(devOnce, [] { avdevice_register_all(); });
            if (isV4l2) {
                forcedInFmt = av_find_input_format("video4linux2,v4l2");
                if (!forcedInFmt)
                    forcedInFmt = av_find_input_format("v4l2");
                openTarget = location.mid(7);
            } else {
                forcedInFmt = av_find_input_format("pulse");
                openTarget = location.mid(8);
                if (openTarget.isEmpty())
                    openTarget = QStringLiteral("default");
            }
        }
#endif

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
            const QString scheme = url.scheme().toLower();
            av_dict_set(&opts, "user_agent", "Konos/" KONOS_VERSION, 0);
            av_dict_set(&opts, "rw_timeout", "15000000", 0);
            if (scheme == QLatin1String("rtsp") || scheme == QLatin1String("rtsps")) {
                av_dict_set(&opts, "rtsp_transport", "tcp", 0);
            } else {
                if (allowReconnect) {
                    av_dict_set(&opts, "reconnect", "1", 0);
                    av_dict_set(&opts, "reconnect_streamed", "1", 0);
                    av_dict_set(&opts, "reconnect_delay_max", "5", 0);
                }
                av_dict_set(&opts, "icy", "1", 0);
                if (!proxyUrl.isEmpty())
                    av_dict_set(&opts, "http_proxy", proxyUrl.toUtf8().constData(), 0);
            }
        }
        const QByteArray encoded = (isRemote || isPulse) ? openTarget.toUtf8() : QFile::encodeName(openTarget);
        const int openRc = avformat_open_input(&fmt, encoded.constData(), forcedInFmt, &opts);
        av_dict_free(&opts);
        if (abort.load(std::memory_order_acquire))
            return;
        if (openRc < 0 || avformat_find_stream_info(fmt, nullptr) < 0 || abort.load(std::memory_order_acquire)) {
            if (!abort.load(std::memory_order_acquire))
                postError(QObject::tr("Could not open “%1”.").arg(QFileInfo(openTarget).fileName().isEmpty()
                                                                       ? location
                                                                       : QFileInfo(openTarget).fileName()));
            return;
        }

        // Enumerate all tracks and container chapters.
        int bestVideo = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (bestVideo >= 0 && (fmt->streams[bestVideo]->disposition & AV_DISPOSITION_ATTACHED_PIC))
            bestVideo = -1;
        // For adaptive HLS/DASH streams with multiple video variants, honor video/streamResolution.
        // preferredResolution == -1 means "Best" (highest available resolution).
        if (isRemote && (preferredResolution > 0 || preferredResolution == -1)) {
            int chosenV = -1;
            int bestScore = INT_MAX;
            for (unsigned i = 0; i < fmt->nb_streams; ++i) {
                const AVStream *st = fmt->streams[i];
                if (st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO || (st->disposition & AV_DISPOSITION_ATTACHED_PIC))
                    continue;
                const int h = st->codecpar->height;
                if (h <= 0)
                    continue;
                const int score = (preferredResolution < 0)
                                      ? -h
                                      : ((h <= preferredResolution) ? (preferredResolution - h)
                                                                    : (100000 + (h - preferredResolution)));
                if (score < bestScore) {
                    bestScore = score;
                    chosenV = int(i);
                }
            }
            if (chosenV >= 0)
                bestVideo = chosenV;
        }
        int bestAudio = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, bestVideo, nullptr, 0);

        // Discard inactive video/audio streams so HLS/DASH demuxers don't fetch unused variants.
        auto updateStreamDiscard = [&](int vIdx, int aIdx, int sIdx) {
            for (unsigned i = 0; i < fmt->nb_streams; ++i) {
                const AVMediaType mt = fmt->streams[i]->codecpar->codec_type;
                if (mt == AVMEDIA_TYPE_VIDEO)
                    fmt->streams[i]->discard = (int(i) == vIdx) ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
                else if (mt == AVMEDIA_TYPE_AUDIO)
                    fmt->streams[i]->discard = (int(i) == aIdx) ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
                else if (mt == AVMEDIA_TYPE_SUBTITLE)
                    fmt->streams[i]->discard = (sIdx < 0 || int(i) == sIdx) ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
            }
        };
        updateStreamDiscard(bestVideo, bestAudio, -1);

        QList<StreamTrack> discoveredTracks;
        int vIdx = 0, aIdx = 0, sIdx = 0;
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            const AVStream *st = fmt->streams[i];
            if (st->disposition & AV_DISPOSITION_ATTACHED_PIC)
                continue;
            const AVMediaType mt = st->codecpar->codec_type;
            if (mt != AVMEDIA_TYPE_VIDEO && mt != AVMEDIA_TYPE_AUDIO && mt != AVMEDIA_TYPE_SUBTITLE)
                continue;
            StreamTrack tr;
            tr.id = int(i);
            tr.language = dictVal(st->metadata, {"language"});
            tr.description = dictVal(st->metadata, {"title"});
            tr.codec = QString::fromUtf8(avcodec_get_name(st->codecpar->codec_id)).toUpper();
            tr.bitrate = quint32(std::max<int64_t>(0, st->codecpar->bit_rate));
            if (mt == AVMEDIA_TYPE_AUDIO) {
                tr.type = 0;
                tr.name = formatStreamLabel(st, aIdx++);
                tr.channels = st->codecpar->ch_layout.nb_channels;
                tr.sampleRate = st->codecpar->sample_rate;
                if (bestAudio < 0)
                    bestAudio = int(i);
            } else if (mt == AVMEDIA_TYPE_VIDEO) {
                tr.type = 1;
                tr.name = formatStreamLabel(st, vIdx++);
                tr.width = st->codecpar->width;
                tr.height = st->codecpar->height;
                if (st->avg_frame_rate.den > 0 && st->avg_frame_rate.num > 0)
                    tr.fps = av_q2d(st->avg_frame_rate);
                if (bestVideo < 0)
                    bestVideo = int(i);
            } else {
                tr.type = 2;
                tr.subtitleIndex = sIdx;
                tr.name = formatStreamLabel(st, sIdx++);
                if (const AVCodecDescriptor *desc = avcodec_descriptor_get(st->codecpar->codec_id))
                    tr.isBitmapSubtitle = (desc->props & AV_CODEC_PROP_BITMAP_SUB) != 0;
            }
            discoveredTracks.append(tr);
        }

        if (bestVideo < 0 && bestAudio < 0) {
            postError(QObject::tr("Could not open “%1”.").arg(location));
            return;
        }

        // Extract embedded font attachments (TTF/OTF in MKV/MP4) for libass rendering.
        if (gen == owner->m_sessionGen.load(std::memory_order_acquire)) {
            owner->m_subRenderer.clearFonts();
            for (unsigned i = 0; i < fmt->nb_streams; ++i) {
                const AVStream *st = fmt->streams[i];
                if (st->codecpar->codec_type != AVMEDIA_TYPE_ATTACHMENT)
                    continue;
                if (!st->codecpar->extradata || st->codecpar->extradata_size <= 0)
                    continue;
                const QString fname = dictVal(st->metadata, {"filename", "FILENAME"});
                const QString mime = dictVal(st->metadata, {"mimetype", "MIMETYPE"}).toLower();
                const bool isFont = st->codecpar->codec_id == AV_CODEC_ID_TTF || st->codecpar->codec_id == AV_CODEC_ID_OTF ||
                                    mime.contains(QLatin1String("font")) || mime.contains(QLatin1String("truetype")) ||
                                    mime.contains(QLatin1String("opentype")) ||
                                    fname.endsWith(QLatin1String(".ttf"), Qt::CaseInsensitive) ||
                                    fname.endsWith(QLatin1String(".otf"), Qt::CaseInsensitive) ||
                                    fname.endsWith(QLatin1String(".ttc"), Qt::CaseInsensitive);
                if (isFont) {
                    owner->m_subRenderer.addFontAttachment(
                        fname, QByteArray(reinterpret_cast<const char *>(st->codecpar->extradata),
                                          st->codecpar->extradata_size));
                }
            }
            if (bestVideo >= 0 && fmt->streams[bestVideo]->codecpar->width > 0 &&
                fmt->streams[bestVideo]->codecpar->height > 0) {
                owner->m_subRenderer.setVideoStorageSize(
                    QSize(fmt->streams[bestVideo]->codecpar->width, fmt->streams[bestVideo]->codecpar->height));
            }
        }

        const int64_t containerStartUs = fmt->start_time != AV_NOPTS_VALUE ? fmt->start_time : 0;
        qint64 durationMs = 0;
        if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0)
            durationMs = fmt->duration / 1000;
        else if (bestVideo >= 0 && fmt->streams[bestVideo]->duration != AV_NOPTS_VALUE &&
                 fmt->streams[bestVideo]->time_base.den > 0)
            durationMs = av_rescale_q(fmt->streams[bestVideo]->duration, fmt->streams[bestVideo]->time_base,
                                      AVRational{1, 1000});
        // HLS/DASH VOD demuxers use AVFMT_NOFILE (fmt->pb == nullptr) but still support av_seek_frame.
        const bool canSeek = durationMs > 0 && (!fmt->pb || (fmt->pb->seekable & AVIO_SEEKABLE_NORMAL));

        QList<ChapterInfo> discoveredChapters;
        for (unsigned i = 0; i < fmt->nb_chapters; ++i) {
            const AVChapter *ch = fmt->chapters[i];
            if (!ch || ch->time_base.den <= 0)
                continue;
            const qint64 startChapterMs =
                std::max<qint64>(0, av_rescale_q(ch->start, ch->time_base, AVRational{1, 1000}) - containerStartUs / 1000);
            QString name = dictVal(ch->metadata, {"title"});
            if (name.isEmpty())
                name = QObject::tr("Chapter %1").arg(i + 1);
            discoveredChapters.append({int(i), name, startChapterMs});
        }

        const QString metaTitle = dictVal(fmt->metadata, {"title", "TITLE"});
        const QString metaArtist = dictVal(fmt->metadata, {"artist", "ARTIST"});
        const QString metaAlbum = dictVal(fmt->metadata, {"album", "ALBUM"});

        int activeVideo = bestVideo;
        int activeAudio = bestAudio;

        QMetaObject::invokeMethod(
            owner,
            [o = owner, g = gen, durationMs, canSeek, metaTitle, metaArtist, metaAlbum, discoveredTracks,
             discoveredChapters, activeAudio, activeVideo] {
                if (o->m_sessionGen != g)
                    return;
                o->m_length.store(durationMs, std::memory_order_release);
                o->m_seekable.store(canSeek, std::memory_order_release);
                {
                    QMutexLocker lock(&o->m_metaMutex);
                    o->m_tracks = discoveredTracks;
                    o->m_chapters = discoveredChapters;
                    o->m_selectedAudio = activeAudio;
                    o->m_selectedVideo = activeVideo;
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
                if (durationMs > 0)
                    emit o->lengthChanged(durationMs);
                if (metaDirty)
                    emit o->metaChanged();
                emit o->tracksChanged();
                if (!discoveredChapters.isEmpty())
                    emit o->chaptersChanged();
            },
            Qt::QueuedConnection);

        // Open audio output if there is an audio stream.
        if (activeAudio >= 0) {
            if (abort.load(std::memory_order_acquire) || gen != owner->m_sessionGen.load(std::memory_order_acquire))
                return;
            if (!out.open({kOutSampleRate, kOutChannels}, deviceId, dummyOutput)) {
                // Fall back to dummy output if audio server unavailable so video still plays.
                out.open({kOutSampleRate, kOutChannels}, {}, true);
            }
            if (abort.load(std::memory_order_acquire) || gen != owner->m_sessionGen.load(std::memory_order_acquire))
                return;
            out.setVolume(PipeWireOut::volumePercentToGain(owner->m_volume.load(std::memory_order_relaxed)) *
                          owner->m_replayGainLinear.load(std::memory_order_relaxed));
            out.setMuted(abort.load(std::memory_order_acquire) ? true
                                                               : owner->m_muted.load(std::memory_order_relaxed));
            out.setStereoMode(owner->m_stereoMode.load(std::memory_order_relaxed));
            {
                QMutexLocker lock(&owner->m_cbMutex);
                if (!abort.load(std::memory_order_acquire) && gen == owner->m_sessionGen.load(std::memory_order_acquire))
                    out.setPcmTap(owner->m_pcmTap);
            }
        }

        // Apply initial start position if resuming.
        double initialSec = 0.0;
        if (startMs > 0 && canSeek) {
            const int64_t targetUs = containerStartUs + startMs * 1000;
            if (av_seek_frame(fmt, -1, targetUs, AVSEEK_FLAG_BACKWARD) >= 0) {
                initialSec = double(startMs) / 1000.0;
                currentTimeMs.store(startMs, std::memory_order_release);
            }
        }

        const bool initPaused = startPaused || paused.load(std::memory_order_acquire);
        if (activeAudio >= 0) {
            out.flush((qint64(initialSec * 1000.0) * kOutSampleRate) / 1000);
            anchorAudioClock(initialSec);
        } else {
            anchorWallClock(initialSec, !initPaused);
        }

        if (initPaused) {
            paused.store(true, std::memory_order_release);
            if (activeAudio >= 0)
                out.setPaused(true);
            postState(NativeVideoPlayer::Paused);
        } else {
            QMetaObject::invokeMethod(
                owner,
                [o = owner, g = gen] {
                    if (o->m_sessionGen == g &&
                        (!o->m_session || !o->m_session->paused.load(std::memory_order_acquire)))
                        o->setState(NativeVideoPlayer::Playing);
                },
                Qt::QueuedConnection);
        }

        // Track active streams & decoder serials for audio/video threads.
        std::atomic<int> curAudioIdx{activeAudio};
        std::atomic<int> curVideoIdx{activeVideo};
        std::atomic<bool> showSeekFrame{startPaused || startMs > 0};
        std::atomic<double> seekTargetSec{initialSec};
        std::atomic<double> audioSeekTargetSec{startMs > 0 ? initialSec : -1.0};

        // -----------------------------------------------------------------
        // Audio Decode Thread
        std::unique_ptr<QThread> audioThread;
        if (activeAudio >= 0) {
            audioFinished.store(false, std::memory_order_relaxed);
            audioThread.reset(QThread::create([&] {
                AVCodecContext *aCtx = nullptr;
                SwrContext *swr = nullptr;
                AVSampleFormat swrInFmt = AV_SAMPLE_FMT_NONE;
                int swrInRate = 0;
                AVChannelLayout swrInLayout{};
                AVPacket *pkt = av_packet_alloc();
                AVFrame *frame = av_frame_alloc();
                NativeAudioDsp dsp;
                int openedStream = -1;
                quint64 lastSerial = 0;
                bool clockAnchored = false;
                std::vector<float> resampBuf;

                auto closeAudio = [&] {
                    dsp.reset();
                    swr_free(&swr);
                    av_channel_layout_uninit(&swrInLayout);
                    swrInFmt = AV_SAMPLE_FMT_NONE;
                    swrInRate = 0;
                    avcodec_free_context(&aCtx);
                    openedStream = -1;
                };
                auto guard = qScopeGuard([&] {
                    closeAudio();
                    av_frame_free(&frame);
                    av_packet_free(&pkt);
                    audioFinished.store(true, std::memory_order_release);
                    requestWake();
                });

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
                    AVChannelLayout outL{};
                    av_channel_layout_default(&outL, kOutChannels);
                    const bool ok = swr_alloc_set_opts2(&swr, &outL, AV_SAMPLE_FMT_FLT, kOutSampleRate, &cleanIn, fmtIn,
                                                        cleanRate, 0, nullptr) >= 0 &&
                                    swr_init(swr) >= 0;
                    av_channel_layout_uninit(&outL);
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

                auto openAudioStream = [&](int idx) -> bool {
                    closeAudio();
                    if (idx < 0 || unsigned(idx) >= fmt->nb_streams)
                        return false;
                    AVStream *st = fmt->streams[idx];
                    const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
                    if (!dec)
                        return false;
                    aCtx = avcodec_alloc_context3(dec);
                    if (!aCtx || avcodec_parameters_to_context(aCtx, st->codecpar) < 0 ||
                        avcodec_open2(aCtx, dec, nullptr) < 0) {
                        closeAudio();
                        return false;
                    }
                    if (aCtx->sample_fmt != AV_SAMPLE_FMT_NONE &&
                        !ensureSwr(aCtx->sample_fmt, aCtx->sample_rate, aCtx->ch_layout)) {
                        closeAudio();
                        return false;
                    }
                    openedStream = idx;
                    return true;
                };

                auto syncAudioFilters = [&] {
                    filtersDirty.store(false, std::memory_order_relaxed);
                    QString spec;
                    {
                        QMutexLocker lock(&filterMutex);
                        spec = wantedFilterSpec;
                    }
                    if (spec != dsp.spec())
                        dsp.init(kOutSampleRate, spec);
                };

                auto writeOut = [&](const float *pcm, int frames, quint64 serial) -> bool {
                    int off = 0;
                    while (off < frames && !abort.load(std::memory_order_acquire)) {
                        if (audioQ.currentSerial() != serial)
                            return false;
                        if (out.hasError()) {
                            anchorWallClock(masterClockSec(), !paused.load(std::memory_order_acquire));
                            return false;
                        }
                        if (paused.load(std::memory_order_acquire)) {
                            QMutexLocker lock(&wakeMutex);
                            while (paused.load(std::memory_order_acquire) && !abort.load(std::memory_order_acquire) &&
                                   audioQ.currentSerial() == serial)
                                wakeCond.wait(&wakeMutex);
                            continue;
                        }
                        const int w = out.writeFrames(pcm + size_t(off) * kOutChannels, frames - off);
                        off += w;
                        if (out.isDummy()) {
                            out.drainDummy(std::max(512, w));
                            QMutexLocker lock(&wakeMutex);
                            wakeCond.wait(&wakeMutex, 4);
                        } else if (off < frames) {
                            QMutexLocker lock(&wakeMutex);
                            wakeCond.wait(&wakeMutex, 16);
                        }
                    }
                    return !abort.load(std::memory_order_acquire) && !out.hasError();
                };

                auto pushPcm = [&](const float *pcm, int frames, quint64 serial) -> bool {
                    return dsp.process(pcm, frames, [&](const float *outPcm, int outFrames) {
                        return writeOut(outPcm, outFrames, serial);
                    });
                };

                if (!openAudioStream(activeAudio))
                    anchorWallClock(masterClockSec(), !paused.load(std::memory_order_acquire));
                syncAudioFilters();

                while (!abort.load(std::memory_order_acquire)) {
                    quint64 pktSerial = 0;
                    bool isEof = false;
                    if (!audioQ.pop(pkt, pktSerial, isEof))
                        break;

                    const int wantStream = curAudioIdx.load(std::memory_order_acquire);
                    if (wantStream != openedStream) {
                        if (!openAudioStream(wantStream))
                            anchorWallClock(masterClockSec(), !paused.load(std::memory_order_acquire));
                        syncAudioFilters();
                        clockAnchored = false;
                    }

                    if (pktSerial != lastSerial) {
                        if (aCtx)
                            avcodec_flush_buffers(aCtx);
                        if (swr) {
                            swr_close(swr);
                            swr_init(swr);
                        }
                        if (dsp.isActive())
                            dsp.init(kOutSampleRate, dsp.spec());
                        lastSerial = pktSerial;
                        clockAnchored = false;
                    }

                    if (filtersDirty.load(std::memory_order_relaxed))
                        syncAudioFilters();

                    if (isEof) {
                        if (aCtx) {
                            avcodec_send_packet(aCtx, nullptr);
                            while (avcodec_receive_frame(aCtx, frame) == 0) {
                                if (!ensureSwr(AVSampleFormat(frame->format), frame->sample_rate, frame->ch_layout)) {
                                    av_frame_unref(frame);
                                    continue;
                                }
                                const int est = swr_get_out_samples(swr, frame->nb_samples) + 32;
                                if (int(resampBuf.size()) < est * kOutChannels)
                                    resampBuf.resize(size_t(est) * kOutChannels);
                                uint8_t *dst[1] = {reinterpret_cast<uint8_t *>(resampBuf.data())};
                                const int n = swr_convert(swr, dst, est,
                                                          const_cast<const uint8_t **>(frame->extended_data),
                                                          frame->nb_samples);
                                av_frame_unref(frame);
                                if (n > 0 && !pushPcm(resampBuf.data(), n, pktSerial))
                                    break;
                            }
                        }
                        dsp.flush([&](const float *outPcm, int outFrames) {
                            return writeOut(outPcm, outFrames, pktSerial);
                        });
                        out.setFinished(true);
                        while (!abort.load(std::memory_order_acquire) && !out.hasError() && !out.isDrained() &&
                               audioQ.currentSerial() == pktSerial) {
                            if (out.isDummy())
                                out.drainDummy(2048);
                            else {
                                QMutexLocker lock(&wakeMutex);
                                wakeCond.wait(&wakeMutex, 12);
                            }
                        }
                        if (audioQ.currentSerial() != pktSerial)
                            continue;
                        // Stay alive in case user seeks back before the other stream finishes!
                        audioFinished.store(true, std::memory_order_release);
                        requestWake();
                        continue;
                    }
                    audioFinished.store(false, std::memory_order_relaxed);

                    if (out.hasError()) {
                        anchorWallClock(masterClockSec(), !paused.load(std::memory_order_acquire));
                        av_packet_unref(pkt);
                        continue;
                    }

                    if (!aCtx || pkt->stream_index != openedStream) {
                        av_packet_unref(pkt);
                        continue;
                    }
                    if (avcodec_send_packet(aCtx, pkt) == 0) {
                        AVStream *st = fmt->streams[openedStream];
                        while (!abort.load(std::memory_order_acquire) && avcodec_receive_frame(aCtx, frame) == 0) {
                            double ptsSec = -1.0;
                            if (frame->pts != AV_NOPTS_VALUE && st->time_base.den > 0) {
                                ptsSec = std::max(0.0, double(frame->pts) * av_q2d(st->time_base) -
                                                           double(containerStartUs) * 1e-6);
                            }
                            const double trimTarget = audioSeekTargetSec.load(std::memory_order_relaxed);
                            if (!clockAnchored && trimTarget > 0.0 && ptsSec >= 0.0 && ptsSec + 0.015 < trimTarget) {
                                av_frame_unref(frame);
                                continue;
                            }
                            if (!clockAnchored && ptsSec >= 0.0) {
                                audioSeekTargetSec.store(-1.0, std::memory_order_relaxed);
                                anchorAudioClock(trimTarget > 0.0 ? std::max(ptsSec, trimTarget) : ptsSec);
                                clockAnchored = true;
                            }
                            if (!ensureSwr(AVSampleFormat(frame->format), frame->sample_rate, frame->ch_layout)) {
                                av_frame_unref(frame);
                                continue;
                            }
                            const int est = swr_get_out_samples(swr, frame->nb_samples) + 32;
                            if (int(resampBuf.size()) < est * kOutChannels)
                                resampBuf.resize(size_t(est) * kOutChannels);
                            uint8_t *dst[1] = {reinterpret_cast<uint8_t *>(resampBuf.data())};
                            const int n = swr_convert(swr, dst, est,
                                                      const_cast<const uint8_t **>(frame->extended_data),
                                                      frame->nb_samples);
                            av_frame_unref(frame);
                            if (n > 0 && !pushPcm(resampBuf.data(), n, pktSerial))
                                break;
                        }
                    }
                    av_packet_unref(pkt);
                }
            }));
            audioThread->start();
        } else {
            audioFinished.store(true, std::memory_order_relaxed);
        }

        // -----------------------------------------------------------------
        // Video Decode & Presentation Thread
        std::unique_ptr<QThread> videoThread;
        if (activeVideo >= 0) {
            videoFinished.store(false, std::memory_order_relaxed);
            videoThread.reset(QThread::create([&] {
                AVCodecContext *vCtx = nullptr;
                AVBufferRef *hwDevCtx = nullptr;
                SwsContext *sws = nullptr;
                AVPacket *pkt = av_packet_alloc();
                AVFrame *frame = av_frame_alloc();
                AVFrame *swFrame = av_frame_alloc();
                AVFrame *deintFrame = av_frame_alloc();
                AVFrame *convFrame = av_frame_alloc();
                VideoDeintGraph deintGraph;
                int swsW = 0, swsH = 0, swsFmt = -1;
                int openedStream = -1;
                bool usingVaapi = false;
                bool vaapiDisabled = false;
                bool vaapiReopenOnKey = false;
                int vaapiErrors = 0;
                bool wallClockAnchored = false;
                quint64 lastSerial = 0;
                double lastVideoPts = 0.0;
                int skippedSeekFrames = 0;

                auto closeVideo = [&] {
                    deintGraph.reset();
                    sws_freeContext(sws);
                    sws = nullptr;
                    swsW = swsH = 0;
                    swsFmt = -1;
                    avcodec_free_context(&vCtx);
                    av_buffer_unref(&hwDevCtx);
                    openedStream = -1;
                    usingVaapi = false;
                };
                auto guard = qScopeGuard([&] {
                    closeVideo();
                    av_frame_free(&convFrame);
                    av_frame_free(&deintFrame);
                    av_frame_free(&swFrame);
                    av_frame_free(&frame);
                    av_packet_free(&pkt);
                    videoFinished.store(true, std::memory_order_release);
                    requestWake();
                });

                auto applyDecodeTuning = [&](AVCodecContext *ctx, bool swMode) {
                    if (swMode) {
                        ctx->thread_count =
                            decodeThreads > 0 ? decodeThreads : std::min(8, std::max(2, QThread::idealThreadCount()));
                        ctx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
                    }
                    if (skipLoopMode >= 4)
                        ctx->skip_loop_filter = AVDISCARD_ALL;
                    else if (skipLoopMode == 3)
                        ctx->skip_loop_filter = AVDISCARD_NONKEY;
                    else if (skipLoopMode == 2)
                        ctx->skip_loop_filter = AVDISCARD_BIDIR;
                    else if (skipLoopMode == 1)
                        ctx->skip_loop_filter = AVDISCARD_NONREF;
                    if (fastDecode)
                        ctx->flags2 |= AV_CODEC_FLAG2_FAST;
                };

                auto openVideoStream = [&](int idx) -> bool {
                    closeVideo();
                    if (idx < 0 || unsigned(idx) >= fmt->nb_streams)
                        return false;
                    AVStream *st = fmt->streams[idx];
                    const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
                    if (!dec)
                        return false;
                    vCtx = avcodec_alloc_context3(dec);
                    if (!vCtx || avcodec_parameters_to_context(vCtx, st->codecpar) < 0) {
                        closeVideo();
                        return false;
                    }
                    // Attempt VA-API hardware decode: try available /dev/dri/renderD* nodes (auto-detect first).
                    if (wantHwDecode && !vaapiDisabled && codecSupportsVaapi(dec)) {
                        QStringList renderNodes;
                        const QDir driDir(QStringLiteral("/dev/dri"));
                        for (const QString &entry : driDir.entryList({QStringLiteral("renderD*")}, QDir::System | QDir::Readable, QDir::Name))
                            renderNodes << driDir.filePath(entry);
                        for (const QString &node : renderNodes) {
                            const QByteArray enc = QFile::encodeName(node);
                            if (av_hwdevice_ctx_create(&hwDevCtx, AV_HWDEVICE_TYPE_VAAPI, enc.constData(), nullptr, 0) == 0) {
                                vCtx->hw_device_ctx = av_buffer_ref(hwDevCtx);
                                vCtx->get_format = &selectVaapiFormat;
                                usingVaapi = true;
                                break;
                            }
                        }
                        if (!usingVaapi && av_hwdevice_ctx_create(&hwDevCtx, AV_HWDEVICE_TYPE_VAAPI, nullptr, nullptr, 0) == 0) {
                            vCtx->hw_device_ctx = av_buffer_ref(hwDevCtx);
                            vCtx->get_format = &selectVaapiFormat;
                            usingVaapi = true;
                        }
                    }
                    applyDecodeTuning(vCtx, !usingVaapi);
                    if (avcodec_open2(vCtx, dec, nullptr) < 0) {
                        if (usingVaapi) {
                            // Clean fallback to software decode if VA-API open fails.
                            vaapiDisabled = true;
                            closeVideo();
                            vCtx = avcodec_alloc_context3(dec);
                            if (!vCtx || avcodec_parameters_to_context(vCtx, st->codecpar) < 0) {
                                closeVideo();
                                return false;
                            }
                            applyDecodeTuning(vCtx, true);
                            if (avcodec_open2(vCtx, dec, nullptr) < 0) {
                                closeVideo();
                                return false;
                            }
                        } else {
                            closeVideo();
                            return false;
                        }
                    }
                    openedStream = idx;
                    vaapiErrors = 0;
                    if (gen == owner->m_sessionGen.load(std::memory_order_acquire))
                        owner->m_hwDecode.store(usingVaapi, std::memory_order_relaxed);
                    return true;
                };

                auto emitCpuFrame = [&](AVFrame *cpu, const AVStream *st, AVRational ptsTb, quint64 pktSerial) {
                    if (cpu->width <= 0 || cpu->height <= 0)
                        return;

                    double ptsSec = lastVideoPts;
                    const int64_t bestPts = cpu->best_effort_timestamp != AV_NOPTS_VALUE ? cpu->best_effort_timestamp : cpu->pts;
                    if (bestPts != AV_NOPTS_VALUE && ptsTb.den > 0)
                        ptsSec = std::max(0.0, double(bestPts) * av_q2d(ptsTb) - double(containerStartUs) * 1e-6);
                    lastVideoPts = ptsSec;

                    // Anchor wall clock to the first video PTS when there is no audio clock
                    // (fixes stalls on v4l2:// or video-only clips with non-zero start PTS).
                    if (!wallClockAnchored && bestPts != AV_NOPTS_VALUE) {
                        bool noAudio = false;
                        {
                            QMutexLocker lock(&clockMutex);
                            noAudio = !hasAudioClock;
                        }
                        if (noAudio) {
                            anchorWallClock(ptsSec, !paused.load(std::memory_order_acquire));
                            wallClockAnchored = true;
                        }
                    }

                    const bool isSeekPreview = showSeekFrame.load(std::memory_order_acquire);
                    if (isSeekPreview) {
                        // Skip pre-target frames after backward keyframe seek until near target (cap skips).
                        if (skippedSeekFrames < 120 && ptsSec + 0.08 < seekTargetSec.load(std::memory_order_relaxed) &&
                            videoQ.currentSerial() == pktSerial) {
                            ++skippedSeekFrames;
                            return;
                        }
                        skippedSeekFrames = 0;
                        showSeekFrame.store(false, std::memory_order_release);
                    } else {
                        // Synchronize video presentation to the master audio (or wall) clock.
                        while (!abort.load(std::memory_order_acquire) && videoQ.currentSerial() == pktSerial) {
                            if (paused.load(std::memory_order_acquire)) {
                                QMutexLocker lock(&wakeMutex);
                                while (paused.load(std::memory_order_acquire) && !abort.load(std::memory_order_acquire) &&
                                       videoQ.currentSerial() == pktSerial)
                                    wakeCond.wait(&wakeMutex);
                                continue;
                            }
                            const double master = masterClockSec() + double(audioDelayMs.load(std::memory_order_relaxed)) * 1e-3;
                            const double r = std::max(0.25, double(rate.load(std::memory_order_acquire)));
                            const double diff = (ptsSec - master) / r;
                            if (!out.isDummy() && dropLateFrames && diff < -0.090)
                                return; // late frame: drop to preserve lip-sync
                            if (diff <= 0.002)
                                break;
                            const unsigned long maxSleep = out.isDummy() ? 4ul : 16ul;
                            const unsigned long sleepMs =
                                std::min<unsigned long>(maxSleep, std::max<unsigned long>(1, static_cast<unsigned long>(diff * 1000.0)));
                            QMutexLocker lock(&wakeMutex);
                            wakeCond.wait(&wakeMutex, sleepMs);
                        }
                    }
                    if (abort.load(std::memory_order_acquire) || videoQ.currentSerial() != pktSerial)
                        return;

                    // Choose native pixel format or convert exotic formats via sws_scale to I420.
                    const bool allow10 = owner->m_allow10Bit.load(std::memory_order_relaxed);
                    PixelFmt outFmt = PixelFmt::I420;
                    AVFrame *ready = cpu;
                    if (cpu->format == AV_PIX_FMT_NV12) {
                        outFmt = PixelFmt::NV12;
                    } else if (cpu->format == AV_PIX_FMT_P010LE && allow10) {
                        outFmt = PixelFmt::P010;
                    } else if (cpu->format == AV_PIX_FMT_YUV420P10LE && allow10) {
                        outFmt = PixelFmt::I0AL;
                    } else if (cpu->format == AV_PIX_FMT_YUV420P || cpu->format == AV_PIX_FMT_YUVJ420P) {
                        outFmt = PixelFmt::I420;
                    } else {
                        if (!sws || swsW != cpu->width || swsH != cpu->height || swsFmt != cpu->format) {
                            sws = sws_getCachedContext(sws, cpu->width, cpu->height, AVPixelFormat(cpu->format),
                                                       cpu->width, cpu->height, AV_PIX_FMT_YUV420P, SWS_BILINEAR,
                                                       nullptr, nullptr, nullptr);
                            swsW = cpu->width;
                            swsH = cpu->height;
                            swsFmt = cpu->format;
                        }
                        if (!sws)
                            return;
                        if (convFrame->width != cpu->width || convFrame->height != cpu->height ||
                            convFrame->format != AV_PIX_FMT_YUV420P) {
                            av_frame_unref(convFrame);
                            convFrame->format = AV_PIX_FMT_YUV420P;
                            convFrame->width = cpu->width;
                            convFrame->height = cpu->height;
                            if (av_frame_get_buffer(convFrame, 32) < 0)
                                return;
                        }
                        sws_scale(sws, cpu->data, cpu->linesize, 0, cpu->height, convFrame->data, convFrame->linesize);
                        ready = convFrame;
                        outFmt = PixelFmt::I420;
                    }

                    unsigned dw = unsigned(ready->width);
                    unsigned dh = unsigned(ready->height);
                    const AVRational sar =
                        (cpu->sample_aspect_ratio.num > 0 && cpu->sample_aspect_ratio.den > 0)
                            ? cpu->sample_aspect_ratio
                            : st->sample_aspect_ratio;
                    if (sar.num > 0 && sar.den > 0 && sar.num != sar.den)
                        dw = unsigned(std::llround(double(dw) * double(sar.num) / double(sar.den)));

                    const bool bt709 =
                        cpu->colorspace == AVCOL_SPC_BT709 ||
                        (cpu->colorspace == AVCOL_SPC_UNSPECIFIED && (ready->width >= 1280 || ready->height >= 720));

                    FrameData fd;
                    fd.format = outFmt;
                    fd.width = unsigned(ready->width);
                    fd.height = unsigned(ready->height);
                    fd.displayWidth = std::max(2u, dw);
                    fd.displayHeight = std::max(2u, dh);
                    fd.bt709 = bt709;
                    for (int p = 0; p < 3; ++p) {
                        fd.planes[p] = ready->data[p];
                        fd.linesize[p] = ready->linesize[p];
                    }

                    if (gen != owner->m_sessionGen.load(std::memory_order_acquire))
                        return;
                    FrameCallback cb;
                    {
                        QMutexLocker lock(&owner->m_cbMutex);
                        cb = owner->m_frameCallback;
                    }
                    if (cb)
                        cb(fd);
                };

                QString cachedDeintMode;
                auto presentFrame = [&](AVFrame *srcFrame, const AVStream *st, quint64 pktSerial) {
                    if (abort.load(std::memory_order_acquire) || videoQ.currentSerial() != pktSerial)
                        return;
                    const int64_t rawPts =
                        srcFrame->best_effort_timestamp != AV_NOPTS_VALUE ? srcFrame->best_effort_timestamp : srcFrame->pts;
                    const bool havePts = rawPts != AV_NOPTS_VALUE && st->time_base.den > 0;
                    const double srcSec =
                        havePts ? std::max(0.0, double(rawPts) * av_q2d(st->time_base) - double(containerStartUs) * 1e-6)
                                : 0.0;

                    // Fast-skip pre-target seek frames BEFORE expensive VA-API GPU->CPU readback and yadif!
                    if (showSeekFrame.load(std::memory_order_acquire)) {
                        if (havePts && skippedSeekFrames < 300 &&
                            srcSec + 0.08 < seekTargetSec.load(std::memory_order_relaxed)) {
                            ++skippedSeekFrames;
                            return;
                        }
                    } else if (!out.isDummy() && dropLateFrames && !paused.load(std::memory_order_acquire) && havePts) {
                        // Drop clearly late frames BEFORE expensive VA-API GPU->CPU readback and yadif!
                        const double master =
                            masterClockSec() + double(audioDelayMs.load(std::memory_order_relaxed)) * 1e-3;
                        const double r = std::max(0.25, double(rate.load(std::memory_order_acquire)));
                        if ((srcSec - master) / r < -0.090)
                            return;
                    }

                    // Transfer VA-API GPU surface to system NV12/P010 planes.
                    AVFrame *cpu = srcFrame;
                    if (srcFrame->format == AV_PIX_FMT_VAAPI) {
                        av_frame_unref(swFrame);
                        if (av_hwframe_transfer_data(swFrame, srcFrame, 0) < 0) {
                            ++vaapiErrors;
                            return;
                        }
                        vaapiErrors = 0;
                        av_frame_copy_props(swFrame, srcFrame);
                        cpu = swFrame;
                    } else if (usingVaapi) {
                        // VA-API get_format silently fell back to software on a single-threaded context:
                        // mark HW decode off now and reopen multithreaded software cleanly on the next keyframe.
                        if (gen == owner->m_sessionGen.load(std::memory_order_acquire))
                            owner->m_hwDecode.store(false, std::memory_order_relaxed);
                        vaapiReopenOnKey = true;
                    }
                    if (cpu->width <= 0 || cpu->height <= 0)
                        return;

                    // Optional yadif deinterlacing (zero overhead on progressive video).
                    if (deintDirty.exchange(false, std::memory_order_acquire)) {
                        QMutexLocker lock(&filterMutex);
                        cachedDeintMode = deinterlaceMode;
                    }
                    const QString &dMode = cachedDeintMode;
                    const bool wantDeint =
                        !dMode.isEmpty() && dMode != QLatin1String("off") &&
                        (dMode != QLatin1String("auto") || (cpu->flags & AV_FRAME_FLAG_INTERLACED) != 0 ||
                         deintGraph.graph != nullptr);
                    if (!wantDeint) {
                        if (deintGraph.graph)
                            deintGraph.reset();
                        emitCpuFrame(cpu, st, st->time_base, pktSerial);
                        return;
                    }
                    if (!deintGraph.graph || deintGraph.width != cpu->width || deintGraph.height != cpu->height ||
                        deintGraph.pixFmt != AVPixelFormat(cpu->format) || deintGraph.mode != dMode) {
                        if (!deintGraph.init(cpu->width, cpu->height, AVPixelFormat(cpu->format), st->time_base,
                                             st->sample_aspect_ratio, dMode)) {
                            emitCpuFrame(cpu, st, st->time_base, pktSerial);
                            return;
                        }
                    }
                    if (av_buffersrc_add_frame_flags(deintGraph.src, cpu, AV_BUFFERSRC_FLAG_KEEP_REF) >= 0) {
                        const AVRational outTb = av_buffersink_get_time_base(deintGraph.sink);
                        while (!abort.load(std::memory_order_acquire) && videoQ.currentSerial() == pktSerial &&
                               av_buffersink_get_frame(deintGraph.sink, deintFrame) >= 0) {
                            emitCpuFrame(deintFrame, st, outTb, pktSerial);
                            av_frame_unref(deintFrame);
                        }
                    } else {
                        emitCpuFrame(cpu, st, st->time_base, pktSerial);
                    }
                };

                openVideoStream(activeVideo);

                while (!abort.load(std::memory_order_acquire)) {
                    quint64 pktSerial = 0;
                    bool isEof = false;
                    if (!videoQ.pop(pkt, pktSerial, isEof))
                        break;

                    const int wantStream = curVideoIdx.load(std::memory_order_acquire);
                    if (wantStream != openedStream)
                        openVideoStream(wantStream);

                    if (pktSerial != lastSerial) {
                        if (vCtx)
                            avcodec_flush_buffers(vCtx);
                        deintGraph.reset();
                        skippedSeekFrames = 0;
                        wallClockAnchored = false;
                        lastSerial = pktSerial;
                    }

                    if (isEof) {
                        if (vCtx && openedStream >= 0) {
                            avcodec_send_packet(vCtx, nullptr);
                            AVStream *st = fmt->streams[openedStream];
                            while (!abort.load(std::memory_order_acquire) && avcodec_receive_frame(vCtx, frame) == 0) {
                                presentFrame(frame, st, pktSerial);
                                av_frame_unref(frame);
                            }
                            if (deintGraph.graph && av_buffersrc_add_frame(deintGraph.src, nullptr) >= 0) {
                                const AVRational outTb = av_buffersink_get_time_base(deintGraph.sink);
                                while (!abort.load(std::memory_order_acquire) && videoQ.currentSerial() == pktSerial &&
                                       av_buffersink_get_frame(deintGraph.sink, deintFrame) >= 0) {
                                    emitCpuFrame(deintFrame, st, outTb, pktSerial);
                                    av_frame_unref(deintFrame);
                                }
                            }
                        }
                        if (videoQ.currentSerial() != pktSerial)
                            continue;
                        // Stay alive in case user seeks back before audio finishes!
                        videoFinished.store(true, std::memory_order_release);
                        requestWake();
                        continue;
                    }
                    videoFinished.store(false, std::memory_order_relaxed);

                    if (!vCtx || pkt->stream_index != openedStream) {
                        av_packet_unref(pkt);
                        continue;
                    }
                    if (usingVaapi && vaapiReopenOnKey && (pkt->flags & AV_PKT_FLAG_KEY)) {
                        vaapiReopenOnKey = false;
                        vaapiDisabled = true;
                        openVideoStream(openedStream);
                        if (!vCtx) {
                            av_packet_unref(pkt);
                            continue;
                        }
                    }
                    const int sendRc = avcodec_send_packet(vCtx, pkt);
                    if (sendRc == 0) {
                        AVStream *st = fmt->streams[openedStream];
                        while (!abort.load(std::memory_order_acquire) && avcodec_receive_frame(vCtx, frame) == 0) {
                            presentFrame(frame, st, pktSerial);
                            av_frame_unref(frame);
                        }
                    } else if (usingVaapi && sendRc != AVERROR(EAGAIN)) {
                        ++vaapiErrors;
                    }
                    if (usingVaapi && vaapiErrors >= 3) {
                        vaapiReopenOnKey = false;
                        vaapiDisabled = true;
                        if (openVideoStream(openedStream) && vCtx && sendRc < 0 && avcodec_send_packet(vCtx, pkt) == 0) {
                            AVStream *st = fmt->streams[openedStream];
                            while (!abort.load(std::memory_order_acquire) && avcodec_receive_frame(vCtx, frame) == 0) {
                                presentFrame(frame, st, pktSerial);
                                av_frame_unref(frame);
                            }
                        }
                    }
                    av_packet_unref(pkt);
                }
            }));
            videoThread->start();
        } else {
            videoFinished.store(true, std::memory_order_relaxed);
        }

        // Ensure helper threads are always joined on exit.
        auto joinWorkers = qScopeGuard([&] {
            videoQ.abort();
            audioQ.abort();
            requestWake();
            if (videoThread)
                videoThread->wait();
            if (audioThread)
                audioThread->wait();
        });

        // -----------------------------------------------------------------
        // Demux Loop (runs on Session thread) + Embedded Subtitle Decoder + Live Recorder
        AVPacket *pkt = av_packet_alloc();
        AVCodecContext *subCtx = nullptr;
        LiveRecorder recorder;
        int activeSub = -1;
        bool activeSubIsBitmap = false;
        QString lastIcyTitle = metaTitle;
        auto freePktAndSub = qScopeGuard([&] {
            recorder.stop();
            avcodec_free_context(&subCtx);
            av_packet_free(&pkt);
        });
        if (!pkt)
            return;

        auto syncRecorder = [&] {
            recordDirty.store(false, std::memory_order_relaxed);
            bool wantRec = false;
            QString recPath;
            {
                QMutexLocker lock(&filterMutex);
                wantRec = wantedRecording;
                recPath = wantedRecordPath;
            }
            if (!wantRec) {
                recorder.stop();
            } else if (!recorder.isOpen() || recorder.path != recPath) {
                if (!recorder.start(recPath, fmt, activeVideo, activeAudio)) {
                    {
                        QMutexLocker lock(&filterMutex);
                        wantedRecording = false;
                        wantedRecordPath.clear();
                    }
                    QMetaObject::invokeMethod(
                        owner,
                        [o = owner, g = gen, recPath] {
                            if (o->m_sessionGen != g)
                                return;
                            o->m_recording = false;
                            o->m_recordPath.clear();
                            emit o->recordingChanged(false);
                            emit o->errorOccurred(QObject::tr("Could not open “%1”.").arg(recPath));
                        },
                        Qt::QueuedConnection);
                }
            }
        };
        syncRecorder();

        auto closeSubStream = [&] {
            avcodec_free_context(&subCtx);
            activeSub = -1;
            activeSubIsBitmap = false;
        };

        auto clearSubIfCurrent = [&] {
            if (gen == owner->m_sessionGen.load(std::memory_order_acquire))
                owner->m_subRenderer.clearTrack();
        };

        auto openSubStream = [&](int idx) {
            closeSubStream();
            if (idx < 0 || unsigned(idx) >= fmt->nb_streams) {
                if (!externalAssActive.load(std::memory_order_acquire))
                    clearSubIfCurrent();
                return;
            }
            AVStream *st = fmt->streams[idx];
            if (st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE) {
                clearSubIfCurrent();
                return;
            }
            const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
            if (!dec) {
                clearSubIfCurrent();
                return;
            }
            subCtx = avcodec_alloc_context3(dec);
            if (!subCtx || avcodec_parameters_to_context(subCtx, st->codecpar) < 0) {
                closeSubStream();
                clearSubIfCurrent();
                return;
            }
            subCtx->pkt_timebase = st->time_base;
            if (avcodec_open2(subCtx, dec, nullptr) < 0) {
                closeSubStream();
                clearSubIfCurrent();
                return;
            }
            const AVCodecDescriptor *desc = avcodec_descriptor_get(st->codecpar->codec_id);
            activeSubIsBitmap = desc && ((desc->props & AV_CODEC_PROP_BITMAP_SUB) != 0);
            activeSub = idx;

            QSize canvasSize(1920, 1080);
            if (subCtx->width > 0 && subCtx->height > 0)
                canvasSize = QSize(subCtx->width, subCtx->height);
            else if (activeVideo >= 0 && fmt->streams[activeVideo]->codecpar->width > 0 &&
                     fmt->streams[activeVideo]->codecpar->height > 0)
                canvasSize = QSize(fmt->streams[activeVideo]->codecpar->width, fmt->streams[activeVideo]->codecpar->height);

            if (activeSubIsBitmap) {
                if (gen == owner->m_sessionGen.load(std::memory_order_acquire))
                    owner->m_subRenderer.initBitmapMode(canvasSize);
            } else {
                QByteArray header;
                if (subCtx->subtitle_header && subCtx->subtitle_header_size > 0)
                    header = QByteArray(reinterpret_cast<const char *>(subCtx->subtitle_header),
                                        subCtx->subtitle_header_size);
                else if (st->codecpar->extradata && st->codecpar->extradata_size > 0)
                    header = QByteArray(reinterpret_cast<const char *>(st->codecpar->extradata),
                                        st->codecpar->extradata_size);
                if (gen == owner->m_sessionGen.load(std::memory_order_acquire))
                    owner->m_subRenderer.initAssStream(header);
            }
        };

        auto decodeSubPacket = [&](AVPacket *spkt) {
            if (!subCtx || activeSub < 0 || unsigned(activeSub) >= fmt->nb_streams)
                return;
            AVStream *st = fmt->streams[activeSub];
            AVSubtitle sub{};
            int gotSub = 0;
            if (avcodec_decode_subtitle2(subCtx, &sub, &gotSub, spkt) < 0 || !gotSub)
                return;
            auto freeSub = qScopeGuard([&] { avsubtitle_free(&sub); });

            qint64 baseMs = 0;
            if (sub.pts != AV_NOPTS_VALUE)
                baseMs = std::max<qint64>(0, (sub.pts - containerStartUs) / 1000);
            else if (spkt->pts != AV_NOPTS_VALUE && st->time_base.den > 0)
                baseMs = std::max<qint64>(0, av_rescale_q(spkt->pts, st->time_base, AVRational{1, 1000}) -
                                                 containerStartUs / 1000);
            else
                baseMs = currentTimeMs.load(std::memory_order_relaxed);

            qint64 durMs = 0;
            if (spkt->duration > 0 && st->time_base.den > 0)
                durMs = av_rescale_q(spkt->duration, st->time_base, AVRational{1, 1000});
            if (durMs <= 0 && sub.end_display_time > sub.start_display_time && sub.end_display_time < 600000u)
                durMs = qint64(sub.end_display_time - sub.start_display_time);

            if (activeSubIsBitmap) {
                QSize canvasSize(1920, 1080);
                if (subCtx->width > 0 && subCtx->height > 0)
                    canvasSize = QSize(subCtx->width, subCtx->height);
                else if (activeVideo >= 0 && fmt->streams[activeVideo]->codecpar->width > 0 &&
                         fmt->streams[activeVideo]->codecpar->height > 0)
                    canvasSize = QSize(fmt->streams[activeVideo]->codecpar->width,
                                       fmt->streams[activeVideo]->codecpar->height);

                QList<NativeSubtitleRenderer::BitmapRect> rects;
                for (unsigned i = 0; i < sub.num_rects; ++i) {
                    const AVSubtitleRect *r = sub.rects[i];
                    if (!r || r->type != SUBTITLE_BITMAP || r->w <= 0 || r->h <= 0 || !r->data[0] || !r->data[1])
                        continue;
                    const auto *pal = reinterpret_cast<const uint32_t *>(r->data[1]);
                    QImage img(r->w, r->h, QImage::Format_ARGB32_Premultiplied);
                    for (int y = 0; y < r->h; ++y) {
                        const uint8_t *src = r->data[0] + size_t(y) * size_t(r->linesize[0]);
                        auto *dst = reinterpret_cast<uint32_t *>(img.scanLine(y));
                        for (int x = 0; x < r->w; ++x) {
                            const uint32_t c = pal[src[x]];
                            const uint32_t a = (c >> 24) & 0xFFu;
                            if (a == 0) {
                                dst[x] = 0;
                            } else if (a == 255u) {
                                dst[x] = c;
                            } else {
                                const uint32_t pr = (((c >> 16) & 0xFFu) * a + 127u) / 255u;
                                const uint32_t pg = (((c >> 8) & 0xFFu) * a + 127u) / 255u;
                                const uint32_t pb = ((c & 0xFFu) * a + 127u) / 255u;
                                dst[x] = (a << 24) | (pr << 16) | (pg << 8) | pb;
                            }
                        }
                    }
                    rects.append({std::move(img), r->x, r->y});
                }
                const qint64 startMs = baseMs + qint64(sub.start_display_time);
                const qint64 endMs = (sub.end_display_time > sub.start_display_time && sub.end_display_time < 600000u)
                                         ? (baseMs + qint64(sub.end_display_time))
                                         : (startMs + (durMs > 0 ? durMs : 10000));
                if (gen != owner->m_sessionGen.load(std::memory_order_acquire))
                    return;
                owner->m_subRenderer.pushBitmapCue(startMs, endMs, std::move(rects), canvasSize);
                QMetaObject::invokeMethod(
                    owner,
                    [o = owner, g = gen] {
                        if (o->m_sessionGen == g)
                            emit o->subtitleOverlayUpdated();
                    },
                    Qt::QueuedConnection);
            } else {
                bool fed = false;
                if (gen != owner->m_sessionGen.load(std::memory_order_acquire))
                    return;
                for (unsigned i = 0; i < sub.num_rects; ++i) {
                    const AVSubtitleRect *r = sub.rects[i];
                    if (r && r->type == SUBTITLE_ASS && r->ass && *r->ass) {
                        owner->m_subRenderer.feedAssChunk(QByteArray(r->ass), baseMs, durMs > 0 ? durMs : 4000);
                        fed = true;
                    }
                }
                if (fed) {
                    QMetaObject::invokeMethod(
                        owner,
                        [o = owner, g = gen] {
                            if (o->m_sessionGen == g)
                                emit o->subtitleOverlayUpdated();
                        },
                        Qt::QueuedConnection);
                }
            }
        };

        QElapsedTimer timeEmitClock;
        timeEmitClock.start();
        qint64 lastEmittedMs = -1;
        bool demuxEof = false;
        bool hasPendingPkt = false;

        auto emitTime = [&](bool force) {
            const qint64 ms = qint64(masterClockSec() * 1000.0);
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

        while (!abort.load(std::memory_order_acquire)) {
            // Live audio/video track switches.
            const int reqA = switchAudioStream.exchange(-2, std::memory_order_acq_rel);
            if (reqA != -2 && reqA != activeAudio) {
                activeAudio = reqA;
                curAudioIdx.store(activeAudio, std::memory_order_release);
                updateStreamDiscard(activeVideo, activeAudio, activeSub);
                if (activeAudio < 0) {
                    out.flush(0);
                    anchorWallClock(masterClockSec(), !paused.load(std::memory_order_acquire));
                }
                audioQ.flush();
                if (hasPendingPkt) {
                    av_packet_unref(pkt);
                    hasPendingPkt = false;
                }
                if (activeAudio >= 0 && canSeek && seekTargetMs.load(std::memory_order_relaxed) < 0) {
                    seekTargetMs.store(std::max<qint64>(0, currentTimeMs.load(std::memory_order_relaxed)),
                                       std::memory_order_release);
                }
            }
            const int reqV = switchVideoStream.exchange(-2, std::memory_order_acq_rel);
            if (reqV != -2 && reqV != activeVideo) {
                activeVideo = reqV;
                curVideoIdx.store(activeVideo, std::memory_order_release);
                updateStreamDiscard(activeVideo, activeAudio, activeSub);
                if (activeVideo >= 0 && unsigned(activeVideo) < fmt->nb_streams &&
                    fmt->streams[activeVideo]->codecpar->width > 0 && fmt->streams[activeVideo]->codecpar->height > 0 &&
                    gen == owner->m_sessionGen.load(std::memory_order_acquire)) {
                    owner->m_subRenderer.setVideoStorageSize(
                        QSize(fmt->streams[activeVideo]->codecpar->width, fmt->streams[activeVideo]->codecpar->height));
                }
                videoQ.flush();
                if (hasPendingPkt) {
                    av_packet_unref(pkt);
                    hasPendingPkt = false;
                }
                if (activeVideo >= 0 && canSeek && seekTargetMs.load(std::memory_order_relaxed) < 0) {
                    seekTargetMs.store(std::max<qint64>(0, currentTimeMs.load(std::memory_order_relaxed)),
                                       std::memory_order_release);
                }
            }
            const int reqS = switchSubStream.exchange(-2, std::memory_order_acq_rel);
            if (reqS != -2 && reqS != activeSub) {
                openSubStream(reqS);
                updateStreamDiscard(activeVideo, activeAudio, activeSub);
                // Re-seek to current position when enabling an embedded subtitle stream
                // so already-demuxed packets around the current timestamp are decoded immediately.
                if (activeSub >= 0 && canSeek && seekTargetMs.load(std::memory_order_relaxed) < 0) {
                    seekTargetMs.store(std::max<qint64>(0, currentTimeMs.load(std::memory_order_relaxed)),
                                       std::memory_order_release);
                }
            }

            // Seek requests.
            const qint64 reqSeek = seekTargetMs.exchange(-1, std::memory_order_acq_rel);
            if (reqSeek >= 0 && canSeek) {
                if (hasPendingPkt) {
                    av_packet_unref(pkt);
                    hasPendingPkt = false;
                }
                const qint64 clampedSeek = durationMs > 0 ? std::clamp<qint64>(reqSeek, 0, durationMs)
                                                          : std::max<qint64>(0, reqSeek);
                const int64_t targetUs = containerStartUs + clampedSeek * 1000;
                if (av_seek_frame(fmt, -1, targetUs, AVSEEK_FLAG_BACKWARD) >= 0) {
                    const double sec = double(clampedSeek) / 1000.0;
                    seekTargetSec.store(sec, std::memory_order_relaxed);
                    audioSeekTargetSec.store(sec, std::memory_order_relaxed);
                    showSeekFrame.store(true, std::memory_order_release);
                    videoQ.flush();
                    audioQ.flush();
                    if (subCtx)
                        avcodec_flush_buffers(subCtx);
                    if (gen == owner->m_sessionGen.load(std::memory_order_acquire))
                        owner->m_subRenderer.clearDynamicCues();
                    if (activeAudio >= 0) {
                        out.flush((clampedSeek * kOutSampleRate) / 1000);
                        anchorAudioClock(sec);
                    } else {
                        anchorWallClock(sec, !paused.load(std::memory_order_acquire));
                    }
                    demuxEof = false;
                    if (videoThread && activeVideo >= 0)
                        videoFinished.store(false, std::memory_order_release);
                    if (audioThread && activeAudio >= 0)
                        audioFinished.store(false, std::memory_order_release);
                    currentTimeMs.store(clampedSeek, std::memory_order_release);
                    requestWake();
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

            if (recordDirty.load(std::memory_order_relaxed))
                syncRecorder();

            emitTime(false);

            if (demuxEof) {
                if (!paused.load(std::memory_order_acquire) &&
                    videoFinished.load(std::memory_order_acquire) && audioFinished.load(std::memory_order_acquire)) {
                    recorder.stop();
                    emitTime(true);
                    QMetaObject::invokeMethod(
                        owner,
                        [o = owner, g = gen] {
                            if (o->m_sessionGen != g)
                                return;
                            o->setState(NativeVideoPlayer::Ended);
                            emit o->endReached();
                        },
                        Qt::QueuedConnection);
                    return;
                }
                QMutexLocker lock(&wakeMutex);
                wakeCond.wait(&wakeMutex, 25);
                continue;
            }

            if (!hasPendingPkt) {
                const int rr = av_read_frame(fmt, pkt);
                if (rr < 0) {
                    demuxEof = true;
                    videoQ.pushEof();
                    audioQ.pushEof();
                    continue;
                }
                if (recorder.isOpen())
                    recorder.writePacket(fmt, pkt);
                if (isRemote) {
                    const QString icy = dictVal(fmt->metadata, {"StreamTitle"});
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
                hasPendingPkt = true;
            }

            if (pkt->stream_index == activeVideo) {
                const bool peerStarved =
                    audioThread && activeAudio >= 0 && !audioFinished.load(std::memory_order_acquire) && audioQ.isEmpty();
                if (videoQ.tryPush(pkt, peerStarved)) {
                    hasPendingPkt = false;
                } else {
                    QMutexLocker lock(&wakeMutex);
                    wakeCond.wait(&wakeMutex, 12);
                }
            } else if (pkt->stream_index == activeAudio) {
                const bool peerStarved =
                    videoThread && activeVideo >= 0 && !videoFinished.load(std::memory_order_acquire) && videoQ.isEmpty();
                if (audioQ.tryPush(pkt, peerStarved)) {
                    hasPendingPkt = false;
                } else {
                    QMutexLocker lock(&wakeMutex);
                    wakeCond.wait(&wakeMutex, 12);
                }
            } else if (activeSub >= 0 && pkt->stream_index == activeSub) {
                decodeSubPacket(pkt);
                av_packet_unref(pkt);
                hasPendingPkt = false;
            } else {
                av_packet_unref(pkt);
                hasPendingPkt = false;
            }
        }
    }
};

// ---------------------------------------------------------------------------
// NativeVideoPlayer public interface

NativeVideoPlayer::NativeVideoPlayer(QObject *parent) : QObject(parent)
{
    m_volume.store(prefs().integer("audio/volume"), std::memory_order_relaxed);
    int sm = prefs().integer("audio/stereoMode");
    if (sm < 1 || sm > 5)
        sm = 1;
    m_stereoMode.store(sm, std::memory_order_relaxed);
    m_deviceId = prefs().string("audio/device");
    m_deinterlace = prefs().string("video/deinterlace");
}

NativeVideoPlayer::~NativeVideoPlayer()
{
    stopSession(true);
    const QList<Session *> retiring = m_retiring;
    m_retiring.clear();
    for (Session *s : retiring) {
        if (!s)
            continue;
        s->disconnect(this);
        s->out.setPcmTap({});
        s->requestAbort();
        s->wait();
        delete s;
    }
}

void NativeVideoPlayer::setFrameCallback(FrameCallback cb)
{
    QMutexLocker lock(&m_cbMutex);
    m_frameCallback = std::move(cb);
}

void NativeVideoPlayer::setPcmTap(PipeWireOut::PcmTap tap)
{
    {
        QMutexLocker lock(&m_cbMutex);
        m_pcmTap = tap;
    }
    for (Session *s : m_retiring) {
        if (s)
            s->out.setPcmTap({});
    }
    if (m_session)
        m_session->out.setPcmTap(std::move(tap));
}

void NativeVideoPlayer::stopSession(bool waitSync)
{
    m_sessionGen.fetch_add(1, std::memory_order_acq_rel);
    if (m_session) {
        Session *s = m_session;
        m_session = nullptr;
        s->out.setMuted(true);
        s->out.setPcmTap({});
        s->requestAbort();
        if (waitSync) {
            s->wait();
            delete s;
        } else {
            m_retiring.append(s);
            connect(s, &QThread::finished, this, [this, s] {
                if (m_retiring.removeAll(s) > 0)
                    s->deleteLater();
            });
            if (s->isFinished() && m_retiring.removeAll(s) > 0) {
                s->disconnect(this);
                s->wait();
                delete s;
            }
        }
    }
    m_hwDecode.store(false, std::memory_order_relaxed);
}

void NativeVideoPlayer::setState(State s)
{
    if (m_state == s)
        return;
    m_state = s;
    emit stateChanged(s);
}

void NativeVideoPlayer::applyOutputGain()
{
    if (m_session) {
        const float gain = PipeWireOut::volumePercentToGain(m_volume.load(std::memory_order_relaxed)) *
                           m_replayGainLinear.load(std::memory_order_relaxed);
        m_session->out.setVolume(gain);
        m_session->out.setMuted(m_muted.load(std::memory_order_relaxed));
    }
}

void NativeVideoPlayer::pushFilterSpecToSession()
{
    if (!m_session)
        return;
    const QString spec =
        NativeAudioDsp::buildFilterSpec(m_rate, fx().data(), kOutSampleRate, prefs().flag("audio/timeStretch"));
    {
        QMutexLocker lock(&m_session->filterMutex);
        m_session->wantedFilterSpec = spec;
    }
    m_session->filtersDirty.store(true, std::memory_order_release);
}

void NativeVideoPlayer::startSession(const QString &location, qint64 startMs, bool paused)
{
    stopSession();
    auto *s = new Session;
    s->owner = this;
    s->gen = m_sessionGen;
    s->location = location;
    s->startMs = std::max<qint64>(0, startMs);
    s->startPaused = paused;
    s->dummyOutput = prefs().string("audio/output") == QLatin1String("dummy");
    s->wantHwDecode = prefs().flag("video/hw");
    s->decodeThreads = prefs().integer("performance/threads");
    s->allowReconnect = prefs().flag("network/reconnect");
    s->dropLateFrames = prefs().flag("video/dropLate");
    s->skipLoopMode = prefs().integer("performance/skipLoop");
    s->fastDecode = prefs().flag("performance/fastDecode");
    s->deviceId = m_deviceId;
    s->proxyUrl = prefs().string("network/proxy").trimmed();
    s->preferredResolution = prefs().integer("video/streamResolution");
    s->rate.store(m_rate, std::memory_order_relaxed);
    s->audioDelayMs.store(m_audioDelayMs, std::memory_order_relaxed);
    s->wantedFilterSpec =
        NativeAudioDsp::buildFilterSpec(m_rate, fx().data(), kOutSampleRate, prefs().flag("audio/timeStretch"));
    s->deinterlaceMode = m_deinterlace;
    s->deintDirty.store(true, std::memory_order_relaxed);
    s->wantedRecording = m_recording;
    s->wantedRecordPath = m_recordPath;
    m_session = s;
    s->start();
}

void NativeVideoPlayer::open(const QString &location, qint64 startMs, bool startPaused)
{
    stopSession();
    m_subRenderer.resetAll();
    m_location = location;
    m_title.clear();
    m_artist.clear();
    m_album.clear();
    m_length.store(0, std::memory_order_release);
    m_lastTime.store(std::max<qint64>(0, startMs), std::memory_order_release);
    m_seekable.store(false, std::memory_order_release);
    m_deferredPlay = false;
    {
        QMutexLocker lock(&m_metaMutex);
        m_tracks.clear();
        m_chapters.clear();
        m_selectedAudio = -1;
        m_selectedVideo = -1;
    }

    emit mediaChanged();
    if (startPaused) {
        m_deferredPlay = true;
        setState(Paused);
        emit timeChanged(m_lastTime.load(std::memory_order_acquire));
        return;
    }
    startSession(location, startMs, false);
}

void NativeVideoPlayer::play()
{
    if (m_location.isEmpty())
        return;
    if (m_deferredPlay) {
        m_deferredPlay = false;
        startSession(m_location, m_lastTime.load(std::memory_order_acquire), false);
        return;
    }
    if (!m_session || m_state == Stopped || m_state == Ended || m_state == Error) {
        startSession(m_location, 0, false);
        return;
    }
    m_session->paused.store(false, std::memory_order_release);
    m_session->setClockPaused(false);
    m_session->out.setPaused(false);
    m_session->requestWake();
    setState(Playing);
}

void NativeVideoPlayer::pause()
{
    if (m_deferredPlay)
        return;
    if (m_session && m_state != Paused && m_state != Stopped && m_state != Ended && m_state != Idle) {
        m_session->paused.store(true, std::memory_order_release);
        m_session->setClockPaused(true);
        m_session->out.setPaused(true);
        setState(Paused);
    }
}

void NativeVideoPlayer::stop()
{
    m_deferredPlay = false;
    stopSession();
    m_lastTime.store(0, std::memory_order_release);
    setState(Stopped);
}

void NativeVideoPlayer::seek(qint64 ms)
{
    const qint64 len = m_length.load(std::memory_order_acquire);
    const qint64 clamped = len > 0 ? std::clamp<qint64>(ms, 0, len) : std::max<qint64>(0, ms);
    m_lastTime.store(clamped, std::memory_order_release);
    if (m_deferredPlay) {
        emit seeked(clamped);
        emit timeChanged(clamped);
        return;
    }
    if (m_session) {
        m_session->seekTargetMs.store(clamped, std::memory_order_release);
        m_session->requestWake();
    }
}

void NativeVideoPlayer::setVolume(int percent)
{
    percent = std::clamp(percent, 0, 125);
    if (m_volume.exchange(percent, std::memory_order_relaxed) == percent)
        return;
    applyOutputGain();
}

void NativeVideoPlayer::setMuted(bool muted)
{
    if (m_muted.exchange(muted, std::memory_order_relaxed) == muted)
        return;
    applyOutputGain();
}

void NativeVideoPlayer::setRate(float rate)
{
    rate = std::clamp(rate, 0.25f, 4.0f);
    if (std::abs(m_rate - rate) < 0.001f)
        return;
    const float prev = m_rate;
    m_rate = rate;
    if (m_session)
        m_session->updateClockRate(prev, rate);
    pushFilterSpecToSession();
}

void NativeVideoPlayer::setAudioDelay(qint64 ms)
{
    m_audioDelayMs = ms;
    if (m_session)
        m_session->audioDelayMs.store(ms, std::memory_order_relaxed);
}

void NativeVideoPlayer::setStereoMode(int mode)
{
    if (mode < 1 || mode > 5)
        mode = 1;
    m_stereoMode.store(mode, std::memory_order_relaxed);
    if (m_session)
        m_session->out.setStereoMode(mode);
}

void NativeVideoPlayer::setAudioDevice(const QString &id)
{
    if (m_deviceId == id)
        return;
    m_deviceId = id;
    if (m_session && !m_location.isEmpty() && (m_state == Playing || m_state == Paused || m_state == Opening)) {
        const qint64 pos = time();
        const bool wasPaused = (m_state == Paused);
        startSession(m_location, pos, wasPaused);
    }
}

void NativeVideoPlayer::setDeinterlace(const QString &mode)
{
    m_deinterlace = mode;
    if (m_session) {
        {
            QMutexLocker lock(&m_session->filterMutex);
            m_session->deinterlaceMode = mode;
        }
        m_session->deintDirty.store(true, std::memory_order_release);
    }
}

void NativeVideoPlayer::setRecording(bool on, const QString &outputPath)
{
    m_recording = on;
    m_recordPath = on ? outputPath : QString();
    if (m_session) {
        {
            QMutexLocker lock(&m_session->filterMutex);
            m_session->wantedRecording = m_recording;
            m_session->wantedRecordPath = m_recordPath;
        }
        m_session->recordDirty.store(true, std::memory_order_release);
        m_session->requestWake();
    }
}

void NativeVideoPlayer::markFiltersDirty()
{
    pushFilterSpecToSession();
}

void NativeVideoPlayer::setAudioTrack(int streamId)
{
    {
        QMutexLocker lock(&m_metaMutex);
        m_selectedAudio = streamId;
    }
    if (m_session) {
        m_session->switchAudioStream.store(streamId, std::memory_order_release);
        m_session->requestWake();
    }
    emit tracksChanged();
}

void NativeVideoPlayer::setVideoTrack(int streamId)
{
    {
        QMutexLocker lock(&m_metaMutex);
        m_selectedVideo = streamId;
    }
    if (m_session) {
        m_session->switchVideoStream.store(streamId, std::memory_order_release);
        m_session->requestWake();
    }
    emit tracksChanged();
}

void NativeVideoPlayer::setSubtitleTrack(int streamId)
{
    if (m_session)
        m_session->externalAssActive.store(false, std::memory_order_release);
    if (streamId < 0)
        m_subRenderer.clearTrack();
    if (m_session) {
        m_session->switchSubStream.store(streamId, std::memory_order_release);
        m_session->requestWake();
    }
}

bool NativeVideoPlayer::loadExternalAssSubtitle(const QString &path)
{
    const bool ok = m_subRenderer.loadAssFile(path);
    if (m_session) {
        m_session->externalAssActive.store(ok, std::memory_order_release);
        m_session->switchSubStream.store(-1, std::memory_order_release);
        m_session->requestWake();
    }
    return ok;
}

void NativeVideoPlayer::clearSubtitleOverlay()
{
    if (m_session) {
        m_session->externalAssActive.store(false, std::memory_order_release);
        m_session->switchSubStream.store(-1, std::memory_order_release);
        m_session->requestWake();
    }
    m_subRenderer.clearTrack();
}

NativeSubtitleRenderer::Overlay NativeVideoPlayer::renderSubtitleOverlay(qint64 timeMs, QSize targetPx)
{
    return m_subRenderer.render(timeMs, targetPx);
}

int NativeVideoPlayer::audioTrack() const
{
    QMutexLocker lock(&m_metaMutex);
    return m_selectedAudio;
}

int NativeVideoPlayer::videoTrack() const
{
    QMutexLocker lock(&m_metaMutex);
    return m_selectedVideo;
}

QList<NativeVideoPlayer::StreamTrack> NativeVideoPlayer::tracks() const
{
    QMutexLocker lock(&m_metaMutex);
    return m_tracks;
}

QList<NativeVideoPlayer::ChapterInfo> NativeVideoPlayer::chapters() const
{
    QMutexLocker lock(&m_metaMutex);
    return m_chapters;
}

int NativeVideoPlayer::currentChapter() const
{
    const qint64 t = time();
    QMutexLocker lock(&m_metaMutex);
    int cur = -1;
    for (int i = 0; i < m_chapters.size(); ++i) {
        if (m_chapters[i].startMs <= t)
            cur = i;
        else
            break;
    }
    return cur;
}

void NativeVideoPlayer::setChapter(int index)
{
    qint64 startMs = -1;
    {
        QMutexLocker lock(&m_metaMutex);
        if (index >= 0 && index < m_chapters.size())
            startMs = m_chapters[index].startMs;
    }
    if (startMs >= 0)
        seek(startMs);
}

qint64 NativeVideoPlayer::time() const
{
    if (m_session && !m_deferredPlay)
        return m_session->currentTimeMs.load(std::memory_order_acquire);
    return m_lastTime.load(std::memory_order_acquire);
}

QString NativeVideoPlayer::title() const
{
    if (!m_title.isEmpty())
        return m_title;
    const QUrl url(m_location);
    const QString path = url.isLocalFile() ? url.toLocalFile() : m_location;
    const QString name = QFileInfo(path).fileName();
    return name.isEmpty() ? m_location : name;
}
