#include "datafile.h"
#include "durations.h"
#include "library.h"
#include "musicindex.h"
#include "taglibopen.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QThreadPool>

extern "C" {
#include <libavformat/avformat.h>
}

namespace {
QString storeFile()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/durations.json";
}
} // namespace

Durations &Durations::instance()
{
    static Durations *d = new Durations; // never destroyed, like the music index
    return *d;
}

Durations::Durations()
{
    const QJsonObject o = DataFile::readJson(storeFile());
    for (auto it = o.begin(); it != o.end(); ++it) {
        const QString k = it.key();
        const qsizetype sep = k.lastIndexOf('\n');
        const QString path = sep > 0 ? k.left(sep) : k;
        const qint64 mtime = sep > 0 ? k.mid(sep + 1).toLongLong() : 0;
        const qint64 ms = qint64(it.value().toDouble());
        // Keep the newest mtime entry per path (automatically prunes stale duplicates).
        const auto cur = m_byPath.constFind(path);
        if (cur == m_byPath.cend() || mtime >= cur->mtime)
            m_byPath.insert(path, {mtime, ms});
    }
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(2000);
    connect(&m_saveTimer, &QTimer::timeout, this, &Durations::save);
    if (QCoreApplication::instance()) {
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, [this] {
            if (m_saveTimer.isActive()) {
                m_saveTimer.stop();
                save();
            }
        });
    }
}

qint64 Durations::probeDurationMs(const QString &path)
{
    if (path.isEmpty())
        return -1;
    if (Library::isAudioFile(path)) {
        TagLib::FileRef ref = openTagLibFile(path, true);
        if (!ref.isNull() && ref.audioProperties()) {
            const qint64 ms = qint64(ref.audioProperties()->lengthInMilliseconds());
            if (ms > 0)
                return ms;
        }
    }
    AVFormatContext *fmt = nullptr;
    const QByteArray encoded = QFile::encodeName(path);
    if (avformat_open_input(&fmt, encoded.constData(), nullptr, nullptr) != 0)
        return -1;
    qint64 ms = -1;
    if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) {
        ms = fmt->duration / (AV_TIME_BASE / 1000);
    } else if (avformat_find_stream_info(fmt, nullptr) >= 0 && fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) {
        ms = fmt->duration / (AV_TIME_BASE / 1000);
    }
    avformat_close_input(&fmt);
    return ms;
}

qint64 Durations::duration(const QString &location)
{
    if (const MusicIndex::Track *t = musicIndex().track(location); t && t->duration > 0)
        return t->duration;
    if (location.isEmpty() || Library::isUrl(location))
        return 0; // streams have no fixed length
    if (const auto it = m_byPath.constFind(location); it != m_byPath.cend())
        return it->ms;
    if (!QFileInfo(location).isFile())
        return 0;
    if (!m_queued.contains(location)) {
        m_queued.insert(location);
        m_queue.enqueue(location);
        pump();
    }
    return -1;
}

void Durations::pump()
{
    while (m_inFlight < 4 && !m_queue.isEmpty()) {
        const QString path = m_queue.dequeue();
        ++m_inFlight;
        QThreadPool::globalInstance()->start([this, path] {
            const qint64 ms = probeDurationMs(path);
            const qint64 mtime = QFileInfo(path).lastModified().toSecsSinceEpoch();
            QMetaObject::invokeMethod(this, [this, path, ms, mtime] {
                --m_inFlight;
                m_queued.remove(path);
                if (ms >= 0) {
                    m_byPath.insert(path, {mtime, ms});
                    m_saveTimer.start();
                }
                emit ready(path);
                pump();
            }, Qt::QueuedConnection);
        });
    }
}

void Durations::save()
{
    QJsonObject o;
    for (auto it = m_byPath.constBegin(); it != m_byPath.constEnd(); ++it)
        o.insert(it.key() + '\n' + QString::number(it.value().mtime), double(it.value().ms));
    DataFile::write(storeFile(), QJsonDocument(o).toJson(QJsonDocument::Compact));
}
