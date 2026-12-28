#include "datafile.h"
#include "library.h"
#include "waveform.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QSet>
#include <QStandardPaths>
#include <QThreadPool>
#include <algorithm>
#include <cmath>
#include <cstdint>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace {
QSet<QString> &failed()
{
    static QSet<QString> set;
    return set;
}

// Compute peak magnitude in [start, end) across up to 8 channels, hoisting
// format & planar dispatch out of the inner sample loop for auto-vectorization.
float slicePeak(const AVFrame *frame, int start, int end, int channels)
{
    if (channels <= 0 || start >= end)
        return 0.0f;
    const AVSampleFormat fmt = AVSampleFormat(frame->format);
    const int chCount = qBound(1, channels, 8);
    uint8_t *const *planes = frame->extended_data ? frame->extended_data : frame->data;
    if (!planes || !planes[0])
        return 0.0f;

    switch (fmt) {
    case AV_SAMPLE_FMT_FLTP: {
        float peak = 0.0f;
        for (int ch = 0; ch < chCount; ++ch) {
            const auto *p = reinterpret_cast<const float *>(planes[ch]);
            if (!p)
                continue;
            for (int i = start; i < end; ++i) {
                const float v = std::abs(p[i]);
                if (v > peak)
                    peak = v;
            }
        }
        return std::min(1.0f, peak);
    }
    case AV_SAMPLE_FMT_FLT: {
        const auto *p = reinterpret_cast<const float *>(planes[0]);
        float peak = 0.0f;
        const int n = end * channels;
        for (int i = start * channels; i < n; i += channels) {
            for (int ch = 0; ch < chCount; ++ch) {
                const float v = std::abs(p[i + ch]);
                if (v > peak)
                    peak = v;
            }
        }
        return std::min(1.0f, peak);
    }
    case AV_SAMPLE_FMT_S16P: {
        int peak = 0;
        for (int ch = 0; ch < chCount; ++ch) {
            const auto *p = reinterpret_cast<const int16_t *>(planes[ch]);
            if (!p)
                continue;
            for (int i = start; i < end; ++i) {
                const int v = p[i] < 0 ? -int(p[i]) : int(p[i]);
                if (v > peak)
                    peak = v;
            }
        }
        return std::min(1.0f, float(peak) * (1.0f / 32768.0f));
    }
    case AV_SAMPLE_FMT_S16: {
        const auto *p = reinterpret_cast<const int16_t *>(planes[0]);
        int peak = 0;
        const int n = end * channels;
        for (int i = start * channels; i < n; i += channels) {
            for (int ch = 0; ch < chCount; ++ch) {
                const int s = int(p[i + ch]);
                const int v = s < 0 ? -s : s;
                if (v > peak)
                    peak = v;
            }
        }
        return std::min(1.0f, float(peak) * (1.0f / 32768.0f));
    }
    case AV_SAMPLE_FMT_S32P: {
        int64_t peak = 0;
        for (int ch = 0; ch < chCount; ++ch) {
            const auto *p = reinterpret_cast<const int32_t *>(planes[ch]);
            if (!p)
                continue;
            for (int i = start; i < end; ++i) {
                const int64_t s = int64_t(p[i]);
                const int64_t v = s < 0 ? -s : s;
                if (v > peak)
                    peak = v;
            }
        }
        return std::min(1.0f, float(double(peak) * (1.0 / 2147483648.0)));
    }
    case AV_SAMPLE_FMT_S32: {
        const auto *p = reinterpret_cast<const int32_t *>(planes[0]);
        int64_t peak = 0;
        const int n = end * channels;
        for (int i = start * channels; i < n; i += channels) {
            for (int ch = 0; ch < chCount; ++ch) {
                const int64_t s = int64_t(p[i + ch]);
                const int64_t v = s < 0 ? -s : s;
                if (v > peak)
                    peak = v;
            }
        }
        return std::min(1.0f, float(double(peak) * (1.0 / 2147483648.0)));
    }
    case AV_SAMPLE_FMT_DBLP: {
        double peak = 0.0;
        for (int ch = 0; ch < chCount; ++ch) {
            const auto *p = reinterpret_cast<const double *>(planes[ch]);
            if (!p)
                continue;
            for (int i = start; i < end; ++i) {
                const double v = std::abs(p[i]);
                if (v > peak)
                    peak = v;
            }
        }
        return std::min(1.0f, float(peak));
    }
    case AV_SAMPLE_FMT_DBL: {
        const auto *p = reinterpret_cast<const double *>(planes[0]);
        double peak = 0.0;
        const int n = end * channels;
        for (int i = start * channels; i < n; i += channels) {
            for (int ch = 0; ch < chCount; ++ch) {
                const double v = std::abs(p[i + ch]);
                if (v > peak)
                    peak = v;
            }
        }
        return std::min(1.0f, float(peak));
    }
    case AV_SAMPLE_FMT_U8P: {
        int peak = 0;
        for (int ch = 0; ch < chCount; ++ch) {
            const uint8_t *p = planes[ch];
            if (!p)
                continue;
            for (int i = start; i < end; ++i) {
                const int d = int(p[i]) - 128;
                const int v = d < 0 ? -d : d;
                if (v > peak)
                    peak = v;
            }
        }
        return std::min(1.0f, float(peak) * (1.0f / 128.0f));
    }
    case AV_SAMPLE_FMT_U8: {
        const uint8_t *p = planes[0];
        int peak = 0;
        const int n = end * channels;
        for (int i = start * channels; i < n; i += channels) {
            for (int ch = 0; ch < chCount; ++ch) {
                const int d = int(p[i + ch]) - 128;
                const int v = d < 0 ? -d : d;
                if (v > peak)
                    peak = v;
            }
        }
        return std::min(1.0f, float(peak) * (1.0f / 128.0f));
    }
    default:
        return 0.0f;
    }
}
} // namespace

Waveform &Waveform::instance()
{
    static Waveform *w = new Waveform; // never destroyed, like the music index
    return *w;
}

bool Waveform::supports(const QString &location)
{
    return !location.isEmpty() && !Library::isUrl(location) &&
           (Library::isAudioFile(location) || Library::isVideoFile(location)) && QFileInfo(location).isFile();
}

Waveform::Waveform()
    : m_cacheDir(QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/waveforms")
{
    m_memory.setMaxCost(64);
    QDir().mkpath(m_cacheDir);
    if (QCoreApplication::instance()) {
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, [this] {
            m_cancel.store(true, std::memory_order_relaxed);
            if (m_jobCancel)
                m_jobCancel->store(true, std::memory_order_relaxed);
            m_queue.clear();
        });
    }
}

QString Waveform::cacheFile(const QString &path, const char *suffix) const
{
    const QFileInfo fi(path);
    const QByteArray key = path.toUtf8() + QByteArray::number(fi.lastModified().toSecsSinceEpoch()) +
                           QByteArray::number(fi.size());
    return m_cacheDir + "/" + QCryptographicHash::hash(key, QCryptographicHash::Md5).toHex() + suffix;
}

QVector<float> Waveform::peaks(const QString &path)
{
    if (QVector<float> *p = m_memory.object(path))
        return *p;
    if (!supports(path) || failed().contains(path))
        return {};
    QFile f(cacheFile(path));
    if (f.open(QIODevice::ReadOnly)) {
        const QByteArray data = f.readAll();
        if (data.size() == kBins) {
            QVector<float> out(kBins);
            for (int i = 0; i < kBins; ++i)
                out[i] = quint8(data[i]) / 255.0f;
            m_memory.insert(path, new QVector<float>(out));
            return out;
        }
    }
    if (m_current != path) {
        // LIFO priority: cancel any in-flight decode of a skipped track and keep
        // m_running = true until that worker unwinds so rapid skipping never
        // spawns concurrent heavy FFmpeg decoders on the global thread pool.
        // Clear m_current so re-requesting the cancelled track (A -> B -> A) queues it again.
        if (m_running && m_jobCancel) {
            m_jobCancel->store(true, std::memory_order_relaxed);
            m_current.clear();
        }
        m_queue.removeAll(path);
        m_queue.prepend(path);
        start();
    }
    return {};
}

QVector<float> Waveform::detail(const QString &path)
{
    if (path == m_detailPath)
        return m_detail;
    QFile f(cacheFile(path, ".hi"));
    if (!f.open(QIODevice::ReadOnly)) {
        // Outlines cached before detail existed: decode once to get it, never loop infinitely.
        if (!m_detailMigrated.contains(path) && (m_memory.contains(path) || QFile::exists(cacheFile(path)))) {
            m_detailMigrated.insert(path);
            m_memory.remove(path);
            QFile::remove(cacheFile(path));
            peaks(path);
        }
        return {};
    }
    const QByteArray data = f.readAll();
    m_detailPath = path;
    m_detail.resize(data.size());
    for (int i = 0; i < data.size(); ++i)
        m_detail[i] = quint8(data[i]) / 255.0f;
    return m_detail;
}

QVector<float> Waveform::decodeBuckets(const QString &path, const std::atomic<bool> *cancel)
{
    QVector<float> buckets;
    auto cancelled = [cancel] { return cancel && cancel->load(std::memory_order_relaxed); };
    if (cancelled())
        return buckets;

    AVFormatContext *fmt = avformat_alloc_context();
    if (!fmt)
        return buckets;
    if (cancel) {
        fmt->interrupt_callback.callback = [](void *opaque) -> int {
            return static_cast<const std::atomic<bool> *>(opaque)->load(std::memory_order_relaxed) ? 1 : 0;
        };
        fmt->interrupt_callback.opaque = const_cast<std::atomic<bool> *>(cancel);
    }
    const QByteArray encoded = QFile::encodeName(path);
    if (avformat_open_input(&fmt, encoded.constData(), nullptr, nullptr) != 0)
        return buckets;
    auto closeFmt = qScopeGuard([&] { avformat_close_input(&fmt); });

    if (avformat_find_stream_info(fmt, nullptr) < 0 || cancelled())
        return buckets;

    const AVCodec *codec = nullptr;
    const int streamIdx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &codec, 0);
    if (streamIdx < 0 || !codec)
        return buckets;

    // Skip video and subtitle streams while demuxing.
    for (unsigned i = 0; i < fmt->nb_streams; ++i)
        if (int(i) != streamIdx)
            fmt->streams[i]->discard = AVDISCARD_ALL;

    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    if (!ctx)
        return buckets;
    auto freeCtx = qScopeGuard([&] { avcodec_free_context(&ctx); });
    if (avcodec_parameters_to_context(ctx, fmt->streams[streamIdx]->codecpar) < 0)
        return buckets;
    if (avcodec_open2(ctx, codec, nullptr) < 0)
        return buckets;

    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    auto freeIO = qScopeGuard([&] {
        av_frame_free(&frame);
        av_packet_free(&pkt);
    });
    if (!pkt || !frame)
        return buckets;

    if (fmt->duration > 0 && fmt->duration != AV_NOPTS_VALUE) {
        const qint64 est = qBound(qint64(100), qint64((fmt->duration * 100) / AV_TIME_BASE + 16), qint64(4000000));
        buckets.reserve(qsizetype(est));
    }

    constexpr qsizetype kMaxBuckets = 4000000;
    double inBucket = 0.0;
    float current = 0.0f;
    auto consumeFrame = [&] {
        const int rawRate = frame->sample_rate > 0 ? frame->sample_rate : ctx->sample_rate;
        const int rate = rawRate >= 100 ? rawRate : 48000;
        const int channels = frame->ch_layout.nb_channels > 0 ? frame->ch_layout.nb_channels : ctx->ch_layout.nb_channels;
        const double per = std::max(1.0, double(rate) / 100.0); // exact 10 ms bucket (avoids drift on 22050/11025 Hz)
        int pos = 0;
        while (pos < frame->nb_samples && buckets.size() < kMaxBuckets) {
            if (inBucket >= per) {
                buckets.append(current);
                current = 0.0f;
                inBucket -= per;
            }
            const int need = std::max(1, int(std::ceil(per - inBucket)));
            const int take = qMin(frame->nb_samples - pos, need);
            current = qMax(current, slicePeak(frame, pos, pos + take, channels));
            pos += take;
            inBucket += double(take);
        }
        if (inBucket >= per && buckets.size() < kMaxBuckets) {
            buckets.append(current);
            current = 0.0f;
            inBucket -= per;
        }
    };

    while (!cancelled() && buckets.size() < kMaxBuckets && av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == streamIdx) {
            int rc = avcodec_send_packet(ctx, pkt);
            if (rc == AVERROR(EAGAIN)) {
                while (avcodec_receive_frame(ctx, frame) == 0) {
                    consumeFrame();
                    av_frame_unref(frame);
                }
                rc = avcodec_send_packet(ctx, pkt);
            }
            if (rc == 0) {
                while (avcodec_receive_frame(ctx, frame) == 0) {
                    consumeFrame();
                    av_frame_unref(frame);
                }
            }
        }
        av_packet_unref(pkt);
    }
    if (cancelled())
        return {};
    if (buckets.size() < kMaxBuckets && avcodec_send_packet(ctx, nullptr) == 0) {
        while (buckets.size() < kMaxBuckets && avcodec_receive_frame(ctx, frame) == 0) {
            consumeFrame();
            av_frame_unref(frame);
        }
    }
    if (inBucket > 0 && buckets.size() < kMaxBuckets)
        buckets.append(current);
    return buckets;
}

void Waveform::start()
{
    if (m_running || m_queue.isEmpty() || m_cancel.load(std::memory_order_relaxed))
        return;
    m_running = true;
    m_current = m_queue.dequeue();
    const QString path = m_current;
    const QString binFile = cacheFile(path);
    const QString hiFile = cacheFile(path, ".hi");
    const quint64 jobGen = ++m_jobGen;
    auto jobCancel = std::make_shared<std::atomic<bool>>(false);
    m_jobCancel = jobCancel;
    QThreadPool::globalInstance()->start([this, path, binFile, hiFile, jobGen, jobCancel] {
        const QVector<float> b = decodeBuckets(path, jobCancel.get());
        const bool wasCancelled =
            m_cancel.load(std::memory_order_relaxed) || jobCancel->load(std::memory_order_relaxed);
        QVector<float> out;
        QVector<float> detailOut;
        if (!wasCancelled && b.size() >= 10) {
            out.fill(0.0f, kBins);
            for (int i = 0; i < kBins; ++i) {
                const qsizetype from = qsizetype(double(i) * b.size() / kBins);
                const qsizetype to = qMax(from + 1, qsizetype(double(i + 1) * b.size() / kBins));
                for (qsizetype j = from; j < to && j < b.size(); ++j)
                    out[i] = qMax(out[i], b[j]);
            }
            QVector<float> nth = out;
            const qsizetype p98 = qsizetype(kBins * 0.98);
            std::nth_element(nth.begin(), nth.begin() + p98, nth.end());
            const float top = qMax(0.02f, nth[p98]);
            QByteArray data(kBins, 0);
            for (int i = 0; i < kBins; ++i) {
                out[i] = std::pow(qMin(1.0f, out[i] / top), 0.75f);
                data[i] = char(quint8(std::lround(out[i] * 255)));
            }
            DataFile::write(binFile, data);

            const qsizetype per = qsizetype(100 / kDetailRate);
            QByteArray hi(int((b.size() + per - 1) / per), 0);
            detailOut.resize(hi.size());
            for (int i = 0; i < hi.size(); ++i) {
                float v = 0.0f;
                for (qsizetype j = qsizetype(i) * per; j < qsizetype(i + 1) * per && j < b.size(); ++j)
                    v = qMax(v, b[j]);
                const quint8 q = quint8(std::lround(std::pow(qMin(1.0f, v / top), 0.75f) * 255));
                hi[i] = char(q);
                detailOut[i] = q / 255.0f;
            }
            DataFile::write(hiFile, hi);
        }
        QMetaObject::invokeMethod(
            this,
            [this, path, jobGen, wasCancelled, out = std::move(out), detailOut = std::move(detailOut)]() mutable {
                if (m_cancel.load(std::memory_order_relaxed))
                    return;
                if (wasCancelled || jobGen != m_jobGen) {
                    m_running = false;
                    m_current.clear();
                    start();
                    return;
                }
                finish(path, std::move(out), std::move(detailOut));
            },
            Qt::QueuedConnection);
    });
}

void Waveform::finish(const QString &path, QVector<float> peaksOut, QVector<float> detailOut)
{
    m_running = false;
    m_current.clear();

    if (peaksOut.size() != kBins) {
        failed().insert(path);
    } else {
        m_detailPath = path;
        m_detail = std::move(detailOut);
        m_memory.insert(path, new QVector<float>(std::move(peaksOut)));
        emit ready(path);
    }
    start();
}
