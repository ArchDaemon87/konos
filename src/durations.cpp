#include "database.h"
#include "datafile.h"
#include "durations.h"
#include "library.h"
#include "musicindex.h"
#include "taglibopen.h"

#include <QCoreApplication>
#include <QFile>
#include <QFileInfo>
#include <QJsonObject>
#include <QStandardPaths>
#include <QThreadPool>

extern "C" {
#include <libavformat/avformat.h>
}

namespace {
QString legacyStoreFile()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/durations.json");
}
} // namespace

Durations &Durations::instance()
{
    static Durations *d = new Durations; // never destroyed, like the music index
    return *d;
}

Durations::Durations()
{
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(2000);
    connect(&m_saveTimer, &QTimer::timeout, this, &Durations::save);
    if (QCoreApplication::instance()) {
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &Durations::flush);
    }
    load();
}

void Durations::reloadFromStorage()
{
    m_saveTimer.stop();
    load();
}

void Durations::flush()
{
    if (m_saveTimer.isActive())
        m_saveTimer.stop();
    if (!m_dirtyPaths.isEmpty())
        save();
}

void Durations::load()
{
    m_byPath.clear();
    m_dirtyPaths.clear();

    Database &db = database();
    if (!db.ensureOpen())
        return;

    if (db.flag(QStringLiteral("migrated_durations")) != QLatin1String("1")) {
        const QString legacy = legacyStoreFile();
        if (QFile::exists(legacy)) {
            const QJsonObject o = DataFile::readJson(legacy);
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
            Database::Transaction tx(db);
            if (tx.active()) {
                Database::Statement ins(
                    db, "INSERT OR REPLACE INTO durations(path, mtime, duration) VALUES(?1, ?2, ?3);");
                for (auto it = m_byPath.constBegin(); it != m_byPath.constEnd(); ++it) {
                    ins.reset();
                    ins.bindText(1, it.key());
                    ins.bindInt64(2, it.value().mtime);
                    ins.bindInt64(3, it.value().ms);
                    ins.stepDone();
                }
                db.setFlag(QStringLiteral("migrated_durations"), QStringLiteral("1"));
                tx.commit();
            }
            return;
        }
        db.setFlag(QStringLiteral("migrated_durations"), QStringLiteral("1"));
    }

    Database::Statement st(db, "SELECT path, mtime, duration FROM durations;");
    while (st.stepRow())
        m_byPath.insert(st.text(0), {st.int64(1), st.int64(2)});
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
                    m_dirtyPaths.insert(path);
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
    if (m_dirtyPaths.isEmpty())
        return;
    Database &db = database();
    if (!db.ensureOpen())
        return;
    Database::Transaction tx(db);
    if (!tx.active())
        return;
    Database::Statement ins(db, "INSERT OR REPLACE INTO durations(path, mtime, duration) VALUES(?1, ?2, ?3);");
    for (const QString &path : m_dirtyPaths) {
        const auto it = m_byPath.constFind(path);
        if (it == m_byPath.cend())
            continue;
        ins.reset();
        ins.bindText(1, path);
        ins.bindInt64(2, it->mtime);
        ins.bindInt64(3, it->ms);
        ins.stepDone();
    }
    if (tx.commit())
        m_dirtyPaths.clear();
}
