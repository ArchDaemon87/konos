#include "seekpreview.h"
#include "theme.h"

#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QPainter>
#include <QPainterPath>
#include <QThread>
#include <QTransform>
#include <QUrl>
#include <QWaitCondition>

#include <atomic>
#include <cmath>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libswscale/swscale.h>
}

struct SeekPreviewer::Worker : public QThread {
    SeekPreviewer *owner = nullptr;
    QMutex mutex;
    QWaitCondition wake;
    bool quit = false;
    std::atomic<bool> abort{false};
    bool closeRequested = false;
    bool hasJob = false;
    QString jobPath;
    QSize jobSize;
    qint64 jobTimeMs = 0;

    // Owned exclusively by run().
    QString openPath;
    AVFormatContext *fmt = nullptr;
    AVCodecContext *ctx = nullptr;
    SwsContext *sws = nullptr;
    AVPacket *pkt = nullptr;
    AVFrame *frame = nullptr;
    int videoStream = -1;
    int rotationDeg = 0; // clockwise 0 / 90 / 180 / 270
    int swsSrcW = 0, swsSrcH = 0, swsSrcFmt = -1;
    int swsCs = -1, swsSrcRange = -1;
    QSize swsDstSize;
    int64_t lastKeyPts = AV_NOPTS_VALUE;
    QSize lastKeySize;
    QImage lastKeyImage;

    void closeDecoder()
    {
        sws_freeContext(sws);
        sws = nullptr;
        swsSrcW = swsSrcH = 0;
        swsSrcFmt = -1;
        swsCs = swsSrcRange = -1;
        swsDstSize = {};
        lastKeyPts = AV_NOPTS_VALUE;
        lastKeySize = {};
        lastKeyImage = {};
        rotationDeg = 0;
        av_frame_free(&frame);
        av_packet_free(&pkt);
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        videoStream = -1;
        openPath.clear();
    }

    static int rotationFromMatrix(const uint8_t *data, size_t size)
    {
        if (!data || size < 9 * sizeof(int32_t))
            return 0;
        // av_display_rotation_get returns counter-clockwise degrees; convert to clockwise 0/90/180/270.
        const double ccw = av_display_rotation_get(reinterpret_cast<const int32_t *>(data));
        if (std::isnan(ccw))
            return 0;
        int cw = int(std::lround(-ccw)) % 360;
        if (cw < 0)
            cw += 360;
        return ((cw + 45) / 90 * 90) % 360;
    }

    bool openDecoder(const QString &path)
    {
        if (openPath == path && fmt && ctx)
            return true;
        closeDecoder();
        fmt = avformat_alloc_context();
        if (!fmt)
            return false;
        fmt->interrupt_callback.opaque = &abort;
        fmt->interrupt_callback.callback = [](void *opaque) -> int {
            return static_cast<const std::atomic<bool> *>(opaque)->load(std::memory_order_relaxed) ? 1 : 0;
        };
        // Trim initial stream probing latency on large multi-track MKVs.
        fmt->probesize = 2 * 1024 * 1024;
        fmt->max_analyze_duration = 2 * AV_TIME_BASE;
        const QByteArray encoded = QFile::encodeName(path);
        if (avformat_open_input(&fmt, encoded.constData(), nullptr, nullptr) != 0) {
            closeDecoder();
            return false;
        }
        if (avformat_find_stream_info(fmt, nullptr) < 0) {
            closeDecoder();
            return false;
        }
        const AVCodec *codec = nullptr;
        videoStream = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
        // Never pick an embedded cover-art poster stream (AV_DISPOSITION_ATTACHED_PIC).
        if (videoStream >= 0 && (fmt->streams[videoStream]->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
            videoStream = -1;
            codec = nullptr;
            for (unsigned i = 0; i < fmt->nb_streams; ++i) {
                AVStream *s = fmt->streams[i];
                if (s->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(s->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
                    codec = avcodec_find_decoder(s->codecpar->codec_id);
                    if (codec) {
                        videoStream = int(i);
                        break;
                    }
                }
            }
        }
        if (videoStream < 0 || !codec) {
            closeDecoder();
            return false;
        }
        for (unsigned i = 0; i < fmt->nb_streams; ++i)
            if (int(i) != videoStream)
                fmt->streams[i]->discard = AVDISCARD_ALL;
        AVStream *st = fmt->streams[videoStream];
        if (const AVPacketSideData *sd = av_packet_side_data_get(
                st->codecpar->coded_side_data, st->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX))
            rotationDeg = rotationFromMatrix(sd->data, sd->size);
        ctx = avcodec_alloc_context3(codec);
        if (!ctx || avcodec_parameters_to_context(ctx, st->codecpar) < 0) {
            closeDecoder();
            return false;
        }
        ctx->thread_count = 2;
        // Skipping deblocking/SAO on thumbnails downscaled to <=224 px cuts decode time 20-35%.
        ctx->skip_loop_filter = AVDISCARD_ALL;
        if (avcodec_open2(ctx, codec, nullptr) < 0) {
            closeDecoder();
            return false;
        }
        pkt = av_packet_alloc();
        frame = av_frame_alloc();
        if (!pkt || !frame) {
            closeDecoder();
            return false;
        }
        openPath = path;
        return true;
    }

    QImage decodeAt(const QString &path, qint64 timeMs, const QSize &size)
    {
        if (!openDecoder(path))
            return {};
        AVStream *st = fmt->streams[videoStream];
        if (st->time_base.num <= 0 || st->time_base.den <= 0)
            return {};
        const int64_t baseTs = st->start_time != AV_NOPTS_VALUE
                                   ? st->start_time
                                   : (fmt->start_time != AV_NOPTS_VALUE
                                          ? av_rescale_q(fmt->start_time, AV_TIME_BASE_Q, st->time_base)
                                          : 0);
        const int64_t targetTs = baseTs + av_rescale_q(timeMs, AVRational{1, 1000}, st->time_base);
        if (av_seek_frame(fmt, videoStream, targetTs, AVSEEK_FLAG_BACKWARD) < 0 &&
            av_seek_frame(fmt, videoStream, targetTs, 0) < 0)
            return {};
        avcodec_flush_buffers(ctx);

        // Decode the first keyframe/frame at or near the seek point.
        // If the first video packet lands on the exact same keyframe PTS we just decoded,
        // reuse the implicitly shared QImage and skip decode + sws_scale entirely.
        bool gotFrame = false;
        int videoPackets = 0;
        int totalPackets = 0;
        int64_t firstVideoPts = AV_NOPTS_VALUE;
        while (!gotFrame && videoPackets < 120 && totalPackets < 1200 && av_read_frame(fmt, pkt) >= 0) {
            ++totalPackets;
            if (pkt->stream_index == videoStream) {
                ++videoPackets;
                if (videoPackets == 1) {
                    firstVideoPts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
                    if (firstVideoPts != AV_NOPTS_VALUE && firstVideoPts == lastKeyPts && lastKeySize == size &&
                        !lastKeyImage.isNull()) {
                        av_packet_unref(pkt);
                        return lastKeyImage;
                    }
                }
                const int sent = avcodec_send_packet(ctx, pkt);
                if (sent == 0 || sent == AVERROR(EAGAIN)) {
                    if (avcodec_receive_frame(ctx, frame) == 0)
                        gotFrame = true;
                    else if (sent == AVERROR(EAGAIN)) {
                        if (avcodec_send_packet(ctx, pkt) == 0 && avcodec_receive_frame(ctx, frame) == 0)
                            gotFrame = true;
                    }
                }
            }
            av_packet_unref(pkt);
        }
        if (!gotFrame && avcodec_send_packet(ctx, nullptr) == 0)
            gotFrame = avcodec_receive_frame(ctx, frame) == 0;
        if (!gotFrame || frame->width <= 0 || frame->height <= 0) {
            av_frame_unref(frame);
            return {};
        }

        int rot = rotationDeg;
        if (const AVFrameSideData *fsd = av_frame_get_side_data(frame, AV_FRAME_DATA_DISPLAYMATRIX))
            rot = rotationFromMatrix(fsd->data, fsd->size);
        const QSize scaleSize = (rot == 90 || rot == 270) ? size.transposed() : size;

        const bool swsChanged = !sws || swsSrcW != frame->width || swsSrcH != frame->height ||
                                swsSrcFmt != frame->format || swsDstSize != scaleSize;
        if (swsChanged) {
            sws = sws_getCachedContext(sws, frame->width, frame->height, AVPixelFormat(frame->format),
                                       scaleSize.width(), scaleSize.height(), AV_PIX_FMT_RGB32, SWS_BILINEAR,
                                       nullptr, nullptr, nullptr);
            swsSrcW = frame->width;
            swsSrcH = frame->height;
            swsSrcFmt = frame->format;
            swsDstSize = scaleSize;
            swsCs = swsSrcRange = -1;
        }
        QImage img;
        if (sws) {
            const int cs = frame->colorspace == AVCOL_SPC_BT709        ? SWS_CS_ITU709
                           : (frame->colorspace == AVCOL_SPC_BT2020_NCL || frame->colorspace == AVCOL_SPC_BT2020_CL)
                               ? SWS_CS_BT2020
                           : (frame->colorspace == AVCOL_SPC_SMPTE170M || frame->colorspace == AVCOL_SPC_BT470BG)
                               ? SWS_CS_ITU601
                           : (frame->width >= 1280 || frame->height >= 720) ? SWS_CS_ITU709
                                                                            : SWS_CS_ITU601;
            const bool isYuvj = frame->format == AV_PIX_FMT_YUVJ420P || frame->format == AV_PIX_FMT_YUVJ422P ||
                                frame->format == AV_PIX_FMT_YUVJ444P || frame->format == AV_PIX_FMT_YUVJ440P;
            const int srcRange = (frame->color_range == AVCOL_RANGE_JPEG ||
                                  (frame->color_range == AVCOL_RANGE_UNSPECIFIED && isYuvj))
                                     ? 1
                                     : 0;
            if (cs != swsCs || srcRange != swsSrcRange) {
                sws_setColorspaceDetails(sws, sws_getCoefficients(cs), srcRange, sws_getCoefficients(SWS_CS_ITU709), 1,
                                         0, 1 << 16, 1 << 16);
                swsCs = cs;
                swsSrcRange = srcRange;
            }
            img = QImage(scaleSize, QImage::Format_RGB32);
            uint8_t *dstData[4] = {img.bits(), nullptr, nullptr, nullptr};
            int dstLinesize[4] = {int(img.bytesPerLine()), 0, 0, 0};
            sws_scale(sws, frame->data, frame->linesize, 0, frame->height, dstData, dstLinesize);
            if (rot != 0)
                img = img.transformed(QTransform().rotate(rot), Qt::FastTransformation);
        }
        av_frame_unref(frame);
        if (!img.isNull() && firstVideoPts != AV_NOPTS_VALUE) {
            lastKeyPts = firstVideoPts;
            lastKeySize = size;
            lastKeyImage = img;
        }
        return img;
    }

    void run() override
    {
        for (;;) {
            QString path;
            QSize size;
            qint64 timeMs = 0;
            bool doClose = false;
            {
                QMutexLocker lock(&mutex);
                while (!quit && !hasJob && !closeRequested)
                    wake.wait(&mutex);
                if (quit)
                    break;
                if (closeRequested) {
                    closeRequested = false;
                    doClose = true;
                } else if (hasJob) {
                    hasJob = false;
                    path = jobPath;
                    size = jobSize;
                    timeMs = jobTimeMs;
                }
            }
            if (doClose) {
                closeDecoder();
                continue;
            }
            if (path.isEmpty())
                continue;
            const QImage img = decodeAt(path, timeMs, size);
            if (!img.isNull()) {
                QMetaObject::invokeMethod(owner, [owner = this->owner, path, size, timeMs, img] {
                    if (owner->m_cacheFor != path || owner->m_cacheSize != size)
                        return;
                    const qsizetype kb = qMax<qsizetype>(1, img.sizeInBytes() / 1024);
                    owner->m_cache.insert(timeMs, new QImage(img), int(kb));
                    if (owner->m_wantedKey == timeMs)
                        emit owner->frameReady(timeMs, img);
                }, Qt::QueuedConnection);
            }
        }
        closeDecoder();
    }
};

SeekPreviewer::SeekPreviewer(QObject *parent) : QObject(parent)
{
    m_idle.setSingleShot(true);
    m_idle.setInterval(15000);
    connect(&m_idle, &QTimer::timeout, this, [this] {
        if (m_worker) {
            QMutexLocker lock(&m_worker->mutex);
            m_worker->closeRequested = true;
            m_worker->hasJob = false;
            m_worker->wake.wakeOne();
        }
        m_cache.clear();
    });
}

SeekPreviewer::~SeekPreviewer()
{
    m_idle.stop();
    if (m_worker) {
        m_worker->abort.store(true, std::memory_order_relaxed);
        {
            QMutexLocker lock(&m_worker->mutex);
            m_worker->quit = true;
            m_worker->wake.wakeOne();
        }
        m_worker->wait();
        delete m_worker;
        m_worker = nullptr;
    }
}

void SeekPreviewer::ensureWorker()
{
    if (m_worker)
        return;
    m_worker = new Worker;
    m_worker->owner = this;
    m_worker->start(QThread::LowPriority);
}

bool SeekPreviewer::supports(const QString &location)
{
    const QUrl url(location);
    if (url.isValid() && url.scheme().size() > 1)
        return url.isLocalFile();
    return QFileInfo(location).isFile();
}

void SeekPreviewer::request(const QString &location, qint64 timeMs, const QSize &aspect, int width)
{
    if (!supports(location) || aspect.isEmpty())
        return;
    m_idle.stop();
    const QUrl url(location);
    const QString path = url.isLocalFile() ? url.toLocalFile() : location;
    const qint64 key = bucket(qMax<qint64>(0, timeMs));
    const int w = qMax(2, width & ~1);
    const QSize size(w, qMax(2, int(qRound(double(w) * aspect.height() / aspect.width())) & ~1));
    if (m_cacheFor != path || m_cacheSize != size) {
        m_cache.clear();
        m_cacheFor = path;
        m_cacheSize = size;
    }
    m_wantedKey = key;
    if (QImage *hit = m_cache.object(key)) {
        emit frameReady(key, *hit);
        return;
    }
    ensureWorker();
    {
        QMutexLocker lock(&m_worker->mutex);
        m_worker->closeRequested = false;
        m_worker->jobPath = path;
        m_worker->jobSize = size;
        m_worker->jobTimeMs = key;
        m_worker->hasJob = true;
        m_worker->wake.wakeOne();
    }
}

void SeekPreviewer::idle()
{
    m_wantedKey = -1;
    m_idle.start();
}

// ---------------------------------------------------------------------------

SeekPreviewPopup::SeekPreviewPopup(QWidget *parent) : QWidget(parent)
{
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setAttribute(Qt::WA_NoSystemBackground);
    hide();
}

void SeekPreviewPopup::showAt(const QPoint &anchor, const QString &time, const QSize &aspect)
{
    m_time = time;
    m_aspect = aspect;
    const int pad = 8, timeH = 30;
    QSize s;
    if (aspect.isEmpty()) {
        QFont f = font();
        f.setPixelSize(13);
        f.setFeature(QFont::Tag("tnum"), 1);
        s = QSize(QFontMetrics(f).horizontalAdvance(time) + 28, 32);
    } else {
        const QSize t = thumbSize(aspect);
        s = QSize(qMax(t.width(), 110) + 2 * pad, t.height() + pad + timeH);
    }
    const QWidget *p = parentWidget();
    if (!p)
        return;
    const int x = qBound(8, anchor.x() - s.width() / 2, qMax(8, p->width() - s.width() - 8));
    const int y = qMax(8, anchor.y() - s.height() - 10);
    setGeometry(x, y, s.width(), s.height());
    if (!isVisible())
        show();
    raise();
    update();
}

void SeekPreviewPopup::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const Palette &c = theme().pal();
    const QRectF card = QRectF(rect()).adjusted(0.5, 0.5, -0.5, -0.5);
    p.setPen(QPen(c.border, 1));
    p.setBrush(theme().tone(QColor(0x1c, 0x1c, 0x1c)));
    p.drawRoundedRect(card, 12, 12);

    QFont f = font();
    f.setPixelSize(13);
    f.setFeature(QFont::Tag("tnum"), 1);
    p.setFont(f);
    p.setPen(theme().tone(QColor(0xe6, 0xe6, 0xe6)));
    if (m_aspect.isEmpty()) {
        p.drawText(rect(), Qt::AlignCenter, m_time);
        return;
    }
    const int pad = 8;
    const QSize t = thumbSize(m_aspect);
    const QRectF thumb((width() - t.width()) / 2.0, pad, t.width(), t.height());
    QPainterPath clip;
    clip.addRoundedRect(thumb, 7, 7);
    p.fillPath(clip, c.videoBg);
    if (!m_image.isNull()) {
        p.save();
        p.setClipPath(clip);
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        p.drawImage(thumb, m_image);
        p.restore();
    }
    p.drawText(QRectF(0, thumb.bottom(), width(), 30), Qt::AlignCenter, m_time);
}
