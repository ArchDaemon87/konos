#include "datafile.h"
#include "subtitlecues.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QThreadPool>
#include <QUrl>
#include <algorithm>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace {

QString cleanSubtitleText(QString t)
{
    if (t.contains('{')) {
        static const QRegularExpression assDraw(
            R"(\{[^}]*\\p[1-9]\d*(?![a-zA-Z])[^}]*\}.*?(?:\{[^}]*\\p0(?![a-zA-Z0-9])[^}]*\}|$))",
            QRegularExpression::DotMatchesEverythingOption);
        t.replace(assDraw, QString());
        static const QRegularExpression assTags(R"(\{[^}]*\})");
        t.replace(assTags, QString());
    }
    if (t.contains('<')) {
        static const QRegularExpression htmlTags(R"(<[^>]*>)");
        t.replace(htmlTags, QString());
    }
    if (t.contains('&')) {
        t.replace(QLatin1String("&nbsp;"), QLatin1String(" "));
        t.replace(QLatin1String("&lt;"), QLatin1String("<"));
        t.replace(QLatin1String("&gt;"), QLatin1String(">"));
        t.replace(QLatin1String("&quot;"), QLatin1String("\""));
        t.replace(QLatin1String("&#39;"), QLatin1String("'"));
        t.replace(QLatin1String("&apos;"), QLatin1String("'"));
        t.replace(QLatin1String("&amp;"), QLatin1String("&"));
    }
    t.replace("\\N", " ").replace("\\n", " ").replace("\\h", " ");
    t.replace('\n', ' ');
    return t.simplified();
}

QString extractAssPayload(const QString &assLine)
{
    const bool hasDialoguePrefix = assLine.startsWith(QLatin1String("Dialogue:"), Qt::CaseInsensitive);
    const int commasToSkip = hasDialoguePrefix ? 9 : 8;
    qsizetype pos = 0;
    for (int i = 0; i < commasToSkip; ++i) {
        const qsizetype comma = assLine.indexOf(',', pos);
        if (comma < 0)
            return cleanSubtitleText(assLine);
        pos = comma + 1;
    }
    return cleanSubtitleText(assLine.mid(pos));
}

QByteArray serializeSrt(const QList<SubtitleCue> &cues)
{
    auto stamp = [](qint64 ms) {
        return QString("%1:%2:%3,%4")
            .arg(ms / 3600000, 2, 10, QChar('0'))
            .arg(ms / 60000 % 60, 2, 10, QChar('0'))
            .arg(ms / 1000 % 60, 2, 10, QChar('0'))
            .arg(ms % 1000, 3, 10, QChar('0'));
    };
    QString out;
    out.reserve(cues.size() * 64);
    int n = 0;
    for (const SubtitleCue &c : cues) {
        QString escaped = c.text;
        escaped.replace('&', QLatin1String("&amp;"));
        escaped.replace('<', QLatin1String("&lt;"));
        out += QString("%1\n%2 --> %3\n%4\n\n").arg(++n).arg(stamp(c.start), stamp(c.end), escaped);
    }
    return out.toUtf8();
}

} // namespace

SubtitleCues &SubtitleCues::instance()
{
    // Heap-allocated so QThreadPool workers never outlive a static destructor.
    static SubtitleCues *s = new SubtitleCues;
    return *s;
}

SubtitleCues::SubtitleCues()
{
    if (QCoreApplication *app = QCoreApplication::instance()) {
        connect(app, &QCoreApplication::aboutToQuit, this, [this] {
            m_cancel.store(true, std::memory_order_relaxed);
            for (const auto &tok : std::as_const(m_jobCancels))
                tok->store(true, std::memory_order_relaxed);
            m_jobCancels.clear();
        });
    }
}

QString SubtitleCues::embeddedKey(const QString &video, int index)
{
    return QString("embedded:%1:%2").arg(index).arg(video);
}

void SubtitleCues::invalidate(const QString &key)
{
    m_cues.remove(key);
    m_cueOrder.removeAll(key);
    m_fileStamps.remove(key);
    m_failures.remove(key);
}

void SubtitleCues::insertCues(const QString &key, const QList<Cue> &cues)
{
    constexpr int kMaxCachedTracks = 32;
    m_cues.insert(key, cues);
    m_cueOrder.removeAll(key);
    m_cueOrder.append(key);
    while (m_cueOrder.size() > kMaxCachedTracks) {
        const QString oldest = m_cueOrder.takeFirst();
        m_cues.remove(oldest);
        m_fileStamps.remove(oldest);
    }
}

SubtitleCues::State SubtitleCues::state(const QString &key)
{
    if (!key.startsWith("embedded:") && (m_cues.contains(key) || m_failures.contains(key))) {
        const QFileInfo fi(key);
        const FileStamp cur{fi.lastModified().toMSecsSinceEpoch(), fi.size()};
        if (m_fileStamps.value(key) != cur)
            invalidate(key);
    }
    if (m_cues.contains(key))
        return Ready;
    if (m_failures.contains(key))
        return Failed;
    if (m_loading.contains(key))
        return Loading;
    if (key.startsWith("embedded:"))
        extract(key);
    else
        loadFile(key);
    return m_cues.contains(key) ? Ready : m_failures.contains(key) ? Failed : Loading;
}

// ---------------------------------------------------------------------------

QList<SubtitleCues::Cue> SubtitleCues::parse(const QByteArray &data)
{
    return parseSubtitleCues(data);
}

// ---------------------------------------------------------------------------

void SubtitleCues::loadFile(const QString &key)
{
    const QFileInfo fi(key);
    m_fileStamps.insert(key, {fi.lastModified().toMSecsSinceEpoch(), fi.size()});
    QFile f(key);
    if (!f.open(QIODevice::ReadOnly) || f.size() > 20 * 1024 * 1024) {
        m_failures.insert(key, tr("Couldn't read the subtitle file."));
        return;
    }
    const QList<Cue> cues = parse(f.readAll());
    if (cues.isEmpty())
        m_failures.insert(key, tr("No timed lines found in this subtitle file."));
    else
        insertCues(key, cues);
}

QString SubtitleCues::plainFile(const QString &key)
{
    if (!m_cues.contains(key))
        return {};
    const bool embedded = key.startsWith("embedded:");
    QString sourcePath = key;
    if (embedded) {
        const QString rawVideo = key.section(':', 2);
        const QUrl u(rawVideo);
        sourcePath = u.isLocalFile() ? u.toLocalFile() : rawVideo;
    }
    const QFileInfo fi(sourcePath);
    const QString base = fi.completeBaseName();
    QByteArray hashInput = key.toUtf8();
    if (fi.exists())
        hashInput += QByteArray::number(fi.lastModified().toMSecsSinceEpoch()) + ":" + QByteArray::number(fi.size());
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/subtitles/plain/" +
                        QCryptographicHash::hash(hashInput, QCryptographicHash::Md5).toHex();
    const QString path = dir + "/" + base + ".plain.srt";
    if (QFile::exists(path))
        return path;
    return DataFile::write(path, serializeSrt(m_cues.value(key))) ? path : QString();
}

QList<SubtitleCues::Cue> SubtitleCues::extractEmbeddedCues(const QString &video, int index,
                                                          const std::atomic<bool> *cancel)
{
    if (video.isEmpty() || index < 0)
        return {};
    auto cancelled = [cancel] { return cancel && cancel->load(std::memory_order_relaxed); };
    AVFormatContext *fmt = nullptr;
    AVCodecContext *ctx = nullptr;
    AVPacket *pkt = nullptr;
    auto cleanup = qScopeGuard([&] {
        av_packet_free(&pkt);
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
    });

    fmt = avformat_alloc_context();
    if (!fmt)
        return {};
    if (cancel) {
        fmt->interrupt_callback.opaque = const_cast<std::atomic<bool> *>(cancel);
        fmt->interrupt_callback.callback = [](void *opaque) -> int {
            return static_cast<const std::atomic<bool> *>(opaque)->load(std::memory_order_relaxed) ? 1 : 0;
        };
    }

    const QByteArray encoded = QFile::encodeName(video);
    if (avformat_open_input(&fmt, encoded.constData(), nullptr, nullptr) != 0)
        return {};
    if (cancelled() || avformat_find_stream_info(fmt, nullptr) < 0)
        return {};

    int subStream = -1;
    int seenSub = 0;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
            if (seenSub == index) {
                subStream = int(i);
                break;
            }
            ++seenSub;
        }
    }
    if (subStream < 0)
        return {};

    AVStream *st = fmt->streams[subStream];
    if (const AVCodecDescriptor *desc = avcodec_descriptor_get(st->codecpar->codec_id);
        desc && (desc->props & AV_CODEC_PROP_BITMAP_SUB))
        return {}; // bitmap subtitle track (PGS, VobSub, DVB, XSUB)

    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec)
        return {};

    for (unsigned i = 0; i < fmt->nb_streams; ++i)
        if (int(i) != subStream)
            fmt->streams[i]->discard = AVDISCARD_ALL;

    ctx = avcodec_alloc_context3(codec);
    if (!ctx || avcodec_parameters_to_context(ctx, st->codecpar) < 0)
        return {};
    ctx->pkt_timebase = st->time_base;
    if (avcodec_open2(ctx, codec, nullptr) < 0)
        return {};
    pkt = av_packet_alloc();
    if (!pkt)
        return {};

    const int64_t containerStartUs = fmt->start_time != AV_NOPTS_VALUE ? fmt->start_time : 0;
    QList<Cue> cues;
    while (!cancelled() && av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index != subStream) {
            av_packet_unref(pkt);
            continue;
        }
        AVSubtitle sub{};
        int gotSub = 0;
        const int decoded = avcodec_decode_subtitle2(ctx, &sub, &gotSub, pkt);
        if (decoded >= 0 && gotSub) {
            int64_t ptsUs = AV_NOPTS_VALUE;
            if (sub.pts != AV_NOPTS_VALUE)
                ptsUs = sub.pts;
            else if (pkt->pts != AV_NOPTS_VALUE)
                ptsUs = av_rescale_q(pkt->pts, st->time_base, AV_TIME_BASE_Q);
            else if (pkt->dts != AV_NOPTS_VALUE)
                ptsUs = av_rescale_q(pkt->dts, st->time_base, AV_TIME_BASE_Q);

            if (ptsUs != AV_NOPTS_VALUE) {
                const qint64 baseMs = (ptsUs - containerStartUs) / 1000;
                const qint64 startMs = qMax<qint64>(0, baseMs + qint64(sub.start_display_time));
                qint64 endMs = 0;
                if (sub.end_display_time > sub.start_display_time && sub.end_display_time < 600000)
                    endMs = baseMs + qint64(sub.end_display_time);
                else if (pkt->duration > 0)
                    endMs = startMs + av_rescale_q(pkt->duration, st->time_base, AVRational{1, 1000});
                else
                    endMs = startMs + 3000;

                QStringList parts;
                bool sawBitmap = false;
                for (unsigned r = 0; sub.rects && r < sub.num_rects; ++r) {
                    const AVSubtitleRect *rect = sub.rects[r];
                    if (!rect)
                        continue;
                    if (rect->type == SUBTITLE_BITMAP) {
                        sawBitmap = true;
                        break;
                    }
                    QString line;
                    if (rect->type == SUBTITLE_TEXT && rect->text)
                        line = cleanSubtitleText(QString::fromUtf8(rect->text));
                    else if (rect->type == SUBTITLE_ASS && rect->ass)
                        line = extractAssPayload(QString::fromUtf8(rect->ass));
                    if (!line.isEmpty())
                        parts << line;
                }
                if (sawBitmap) {
                    avsubtitle_free(&sub);
                    av_packet_unref(pkt);
                    return {};
                }
                const QString text = parts.join(QChar(' ')).trimmed();
                if (!text.isEmpty() && endMs > startMs)
                    cues.append({startMs, endMs, text});
            }
            avsubtitle_free(&sub);
        }
        av_packet_unref(pkt);
    }

    if (cancelled())
        return {};
    std::stable_sort(cues.begin(), cues.end(), [](const Cue &a, const Cue &b) { return a.start < b.start; });
    return cues;
}

QString SubtitleCues::cacheFile(const QString &video, int index) const
{
    const QFileInfo fi(video);
    const QByteArray id = video.toUtf8() + QByteArray::number(fi.lastModified().toSecsSinceEpoch()) +
                          QByteArray::number(fi.size()) + "#" + QByteArray::number(index);
    return QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/subtitles/" +
           QCryptographicHash::hash(id, QCryptographicHash::Md5).toHex() + ".srt";
}

void SubtitleCues::extract(const QString &key)
{
    const int index = key.section(':', 1, 1).toInt();
    const QString rawVideo = key.section(':', 2);
    const QUrl u(rawVideo);
    const QString video = u.isLocalFile() ? u.toLocalFile() : rawVideo;
    const QString cached = cacheFile(video, index);
    if (QFile f(cached); f.open(QIODevice::ReadOnly)) {
        const QList<Cue> cues = parse(f.readAll());
        if (!cues.isEmpty()) {
            insertCues(key, cues);
            return;
        }
    }
    if (!QFileInfo(video).isFile()) {
        m_failures.insert(key, tr("Timing is only available for files on this computer."));
        return;
    }
    // Cancel any in-flight embedded extraction for a different file so switching videos
    // doesn't waste disk/CPU finishing an obsolete full-file demux.
    for (auto it = m_jobCancels.begin(); it != m_jobCancels.end();) {
        if (it.key() != key && it.key().section(':', 2) != rawVideo) {
            it.value()->store(true, std::memory_order_relaxed);
            m_loading.remove(it.key());
            it = m_jobCancels.erase(it);
        } else {
            ++it;
        }
    }
    auto jobCancel = std::make_shared<std::atomic<bool>>(false);
    m_jobCancels.insert(key, jobCancel);
    m_loading.insert(key);
    QThreadPool::globalInstance()->start([this, key, video, index, cached, jobCancel] {
        const QList<Cue> cues = extractEmbeddedCues(video, index, jobCancel.get());
        if (m_cancel.load(std::memory_order_relaxed) || jobCancel->load(std::memory_order_relaxed))
            return;
        if (!cues.isEmpty()) {
            QDir().mkpath(QFileInfo(cached).absolutePath());
            DataFile::write(cached, serializeSrt(cues));
        }
        QMetaObject::invokeMethod(this, [this, key, cues, jobCancel] {
            if (m_cancel.load(std::memory_order_relaxed) || jobCancel->load(std::memory_order_relaxed))
                return;
            m_jobCancels.remove(key);
            m_loading.remove(key);
            if (cues.isEmpty())
                m_failures.insert(key, tr("No timing available for this track (it may be picture-based)."));
            else
                insertCues(key, cues);
            emit ready(key);
        }, Qt::QueuedConnection);
    });
}
