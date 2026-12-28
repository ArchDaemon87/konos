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
    connect(&m_saveTimer, &QTimer::timeout, this, [this] { save(true); });
    if (QCoreApplication::instance()) {
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &Durations::flush);
    }
    load();
}

void Durations::reloadFromStorage()
{
    ++m_epoch;
    m_saveTimer.stop();
    m_queue.clear();
    m_queued.clear();
    load();
}

void Durations::flush()
{
    if (m_saveTimer.isActive())
        m_saveTimer.stop();
    if (!m_dirtyPaths.isEmpty() || !m_pendingMigrationFlag.isEmpty())
        save(false);
}

void Durations::load()
{
    m_byPath.clear();
    m_dirtyPaths.clear();
    m_failedPaths.clear();
    m_pendingMigrationFlag.clear();

    Database &db = database();
    if (!db.ensureOpen())
        return;

    bool flagOk = false;
    const QString migrated = db.flag(QStringLiteral("migrated_durations"), &flagOk);
    if (!flagOk)
        return;
    if (migrated != QLatin1String("1")) {
        const QString legacy = legacyStoreFile();
        if (QFile::exists(legacy)) {
            bool readOk = true;
            const QJsonObject o = DataFile::readJson(legacy, &readOk);
            if (!readOk)
                return;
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
            for (auto it = m_byPath.constBegin(); it != m_byPath.constEnd(); ++it)
                m_dirtyPaths.insert(it.key());
            m_pendingMigrationFlag = QStringLiteral("migrated_durations");
            save(true);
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
    if (location.isEmpty() || Library::isUrl(location))
        return 0; // streams have no fixed length
    if (Library::isAudioFile(location)) {
        if (const MusicIndex::Track *t = musicIndex().track(location); t && t->duration > 0)
            return t->duration;
    }
    if (const auto it = m_byPath.constFind(location); it != m_byPath.cend())
        return it->ms;
    if (m_failedPaths.contains(location))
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
        const quint64 epoch = m_epoch;
        ++m_inFlight;
        QThreadPool::globalInstance()->start([this, path, epoch] {
            const qint64 ms = probeDurationMs(path);
            const qint64 mtime = QFileInfo(path).lastModified().toSecsSinceEpoch();
            QMetaObject::invokeMethod(this, [this, path, ms, mtime, epoch] {
                --m_inFlight;
                if (epoch != m_epoch) {
                    pump();
                    return;
                }
                m_queued.remove(path);
                if (ms >= 0) {
                    m_byPath.insert(path, {mtime, ms});
                    m_dirtyPaths.insert(path);
                    m_saveTimer.start();
                } else {
                    m_failedPaths.insert(path);
                }
                emit ready(path);
                pump();
            }, Qt::QueuedConnection);
        });
    }
}

bool Durations::save(bool retryOnFail)
{
    if (m_dirtyPaths.isEmpty() && m_pendingMigrationFlag.isEmpty())
        return true;
    Database &db = database();
    if (!db.ensureOpen()) {
        if (retryOnFail)
            m_saveTimer.start(5000);
        return false;
    }
    Database::Transaction tx(db);
    if (!tx.active()) {
        if (retryOnFail)
            m_saveTimer.start(5000);
        return false;
    }
    bool ok = true;
    Database::Statement ins(db, "INSERT OR REPLACE INTO durations(path, mtime, duration) VALUES(?1, ?2, ?3);");
    for (const QString &path : m_dirtyPaths) {
        const auto it = m_byPath.constFind(path);
        if (it == m_byPath.cend())
            continue;
        ins.reset();
        ins.bindText(1, path);
        ins.bindInt64(2, it->mtime);
        ins.bindInt64(3, it->ms);
        if (!ins.stepDone()) {
            ok = false;
            break;
        }
    }
    if (ok && !m_pendingMigrationFlag.isEmpty())
        ok = db.setFlag(m_pendingMigrationFlag, QStringLiteral("1"));
    if (ok && tx.commit()) {
        m_dirtyPaths.clear();
        m_pendingMigrationFlag.clear();
        return true;
    }
    if (retryOnFail)
        m_saveTimer.start(5000);
    return false;
}
