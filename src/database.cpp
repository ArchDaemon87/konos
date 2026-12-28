#include "database.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>

#include <sqlite3.h>

namespace {

QString defaultDbPath()
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    return dir + QStringLiteral("/konos.db");
}

} // namespace

Database &Database::instance()
{
    static Database db;
    return db;
}

Database::Database() = default;

Database::~Database()
{
    close();
}

bool Database::ensureOpen()
{
    const QString want = defaultDbPath();
    if (m_db && m_path == want)
        return true;
    return openPath(want);
}

bool Database::openPath(const QString &path)
{
    if (m_db && m_path == path)
        return true;
    close();
    if (path.isEmpty())
        return false;
    QDir().mkpath(QFileInfo(path).absolutePath());
    const QByteArray encoded = QFile::encodeName(path);
    const int rc = sqlite3_open_v2(encoded.constData(), &m_db,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc != SQLITE_OK || !m_db) {
        qWarning("sqlite: failed to open %s: %s", encoded.constData(),
                 m_db ? sqlite3_errmsg(m_db) : "out of memory");
        close();
        return false;
    }
    m_path = path;
    if (!initSchema()) {
        close();
        return false;
    }
    return true;
}

void Database::close()
{
    if (!m_db)
        return;
    sqlite3_wal_checkpoint_v2(m_db, nullptr, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
    sqlite3_close_v2(m_db);
    m_db = nullptr;
    m_path.clear();
}

bool Database::exec(const char *sql)
{
    if (!m_db)
        return false;
    char *err = nullptr;
    const int rc = sqlite3_exec(m_db, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        qWarning("sqlite: %s", err ? err : sqlite3_errmsg(m_db));
        sqlite3_free(err);
        return false;
    }
    return true;
}

bool Database::initSchema()
{
    exec("PRAGMA busy_timeout = 5000;");
    exec("PRAGMA journal_mode = WAL;");
    exec("PRAGMA synchronous = NORMAL;");
    exec("PRAGMA foreign_keys = ON;");
    exec("PRAGMA temp_store = MEMORY;");
    exec("PRAGMA cache_size = -8192;");
    exec("PRAGMA mmap_size = 33554432;");
    exec("PRAGMA journal_size_limit = 16777216;");

    // Fast path: skip DDL statements + write transaction when schema is already current.
    int schemaVer = 0;
    {
        Statement ver(*this, "PRAGMA user_version;");
        if (!ver.ok())
            return false;
        if (ver.stepRow())
            schemaVer = ver.integer(0);
    }
    if (schemaVer >= 2)
        return true;

    if (schemaVer == 1) {
        Transaction tx(*this);
        if (!tx.active())
            return false;
        if (!exec("CREATE TABLE IF NOT EXISTS video_excluded (path TEXT PRIMARY KEY);") ||
            !exec("PRAGMA user_version = 2;"))
            return false;
        return tx.commit();
    }

    static constexpr const char *kSchema = R"sql(
        CREATE TABLE IF NOT EXISTS meta_flags (
            key TEXT PRIMARY KEY,
            value TEXT NOT NULL DEFAULT ''
        );

        CREATE TABLE IF NOT EXISTS music_tracks (
            path TEXT PRIMARY KEY,
            title TEXT NOT NULL DEFAULT '',
            artist TEXT NOT NULL DEFAULT '',
            album_artist TEXT NOT NULL DEFAULT '',
            album TEXT NOT NULL DEFAULT '',
            genre TEXT NOT NULL DEFAULT '',
            art TEXT NOT NULL DEFAULT '',
            track_number INTEGER NOT NULL DEFAULT 0,
            year INTEGER NOT NULL DEFAULT 0,
            duration INTEGER NOT NULL DEFAULT 0,
            mtime INTEGER NOT NULL DEFAULT 0
        );
        DROP INDEX IF EXISTS idx_music_artist;
        DROP INDEX IF EXISTS idx_music_album;
        DROP INDEX IF EXISTS idx_music_genre;

        CREATE TABLE IF NOT EXISTS music_excluded (
            path TEXT PRIMARY KEY
        );

        CREATE TABLE IF NOT EXISTS durations (
            path TEXT PRIMARY KEY,
            mtime INTEGER NOT NULL DEFAULT 0,
            duration INTEGER NOT NULL DEFAULT 0
        );

        CREATE TABLE IF NOT EXISTS positions (
            location TEXT PRIMARY KEY,
            time_ms INTEGER NOT NULL DEFAULT 0,
            length_ms INTEGER NOT NULL DEFAULT 0
        );

        CREATE TABLE IF NOT EXISTS recent (
            ord INTEGER PRIMARY KEY,
            location TEXT NOT NULL UNIQUE
        );

        CREATE TABLE IF NOT EXISTS media_meta (
            location TEXT PRIMARY KEY,
            title TEXT NOT NULL DEFAULT '',
            artist TEXT NOT NULL DEFAULT '',
            art TEXT NOT NULL DEFAULT ''
        );

        CREATE TABLE IF NOT EXISTS folder_visits (
            path TEXT PRIMARY KEY,
            count INTEGER NOT NULL DEFAULT 0
        );

        CREATE TABLE IF NOT EXISTS playlists (
            name TEXT PRIMARY KEY,
            ord INTEGER NOT NULL
        );

        CREATE TABLE IF NOT EXISTS playlist_items (
            playlist TEXT NOT NULL,
            ord INTEGER NOT NULL,
            location TEXT NOT NULL,
            PRIMARY KEY (playlist, ord),
            FOREIGN KEY (playlist) REFERENCES playlists(name) ON DELETE CASCADE
        );

        CREATE TABLE IF NOT EXISTS saved_urls (
            kind TEXT NOT NULL,
            ord INTEGER NOT NULL,
            url TEXT NOT NULL,
            PRIMARY KEY (kind, ord)
        );

        CREATE TABLE IF NOT EXISTS url_names (
            url TEXT PRIMARY KEY,
            title TEXT NOT NULL DEFAULT '',
            detail TEXT NOT NULL DEFAULT ''
        );

        CREATE TABLE IF NOT EXISTS pins (
            ord INTEGER PRIMARY KEY,
            kind TEXT NOT NULL,
            target TEXT NOT NULL,
            name TEXT NOT NULL,
            section INTEGER NOT NULL DEFAULT 0
        );

        CREATE TABLE IF NOT EXISTS favorites (
            ord INTEGER PRIMARY KEY,
            kind TEXT NOT NULL,
            target TEXT NOT NULL,
            name TEXT NOT NULL,
            detail TEXT NOT NULL DEFAULT '',
            art TEXT NOT NULL DEFAULT ''
        );

        CREATE TABLE IF NOT EXISTS video_excluded (
            path TEXT PRIMARY KEY
        );
    )sql";

    Transaction tx(*this);
    if (!tx.active())
        return false;
    if (!exec(kSchema) || !exec("PRAGMA user_version = 2;"))
        return false;
    return tx.commit();
}

QString Database::flag(const QString &key, bool *ok) const
{
    if (!m_db) {
        if (ok)
            *ok = false;
        return {};
    }
    Statement st(const_cast<Database &>(*this), "SELECT value FROM meta_flags WHERE key = ?1;");
    st.bindText(1, key);
    const QString val = st.stepRow() ? st.text(0) : QString();
    if (ok)
        *ok = st.ok();
    return val;
}

bool Database::setFlag(const QString &key, const QString &value)
{
    if (!m_db)
        return false;
    Statement st(*this, "INSERT OR REPLACE INTO meta_flags(key, value) VALUES(?1, ?2);");
    st.bindText(1, key);
    st.bindText(2, value);
    return st.stepDone();
}

// ---------------------------------------------------------------------------

Database::Transaction::Transaction(Database &db) : m_db(db)
{
    m_active = m_db.exec("BEGIN IMMEDIATE;");
}

Database::Transaction::~Transaction()
{
    if (m_active && m_db.raw() && sqlite3_get_autocommit(m_db.raw()) == 0)
        m_db.exec("ROLLBACK;");
}

bool Database::Transaction::commit()
{
    if (!m_active)
        return false;
    if (m_db.exec("COMMIT;")) {
        m_active = false;
        return true;
    }
    // If SQLite already rolled back (autocommit restored), don't issue a second ROLLBACK.
    // Otherwise keep m_active = true so ~Transaction() rolls back instead of poisoning the connection.
    if (m_db.raw() && sqlite3_get_autocommit(m_db.raw()) != 0)
        m_active = false;
    return false;
}

// ---------------------------------------------------------------------------

Database::Statement::Statement(Database &db, const char *sql)
{
    if (!db.raw()) {
        m_ok = false;
        return;
    }
    if (sqlite3_prepare_v2(db.raw(), sql, -1, &m_stmt, nullptr) != SQLITE_OK) {
        qWarning("sqlite prepare failed: %s (%s)", sqlite3_errmsg(db.raw()), sql);
        m_stmt = nullptr;
        m_ok = false;
    }
}

Database::Statement::~Statement()
{
    if (m_stmt)
        sqlite3_finalize(m_stmt);
}

void Database::Statement::reset()
{
    if (!m_stmt)
        return;
    m_ok = true;
    sqlite3_reset(m_stmt);
    sqlite3_clear_bindings(m_stmt);
}

void Database::Statement::bindText(int col, const QString &v)
{
    if (!m_stmt)
        return;
    const QByteArray utf8 = v.toUtf8();
    sqlite3_bind_text(m_stmt, col, utf8.constData(), int(utf8.size()), SQLITE_TRANSIENT);
}

void Database::Statement::bindInt(int col, int v)
{
    if (m_stmt)
        sqlite3_bind_int(m_stmt, col, v);
}

void Database::Statement::bindInt64(int col, qint64 v)
{
    if (m_stmt)
        sqlite3_bind_int64(m_stmt, col, sqlite3_int64(v));
}

bool Database::Statement::stepRow()
{
    if (!m_stmt) {
        m_ok = false;
        return false;
    }
    const int rc = sqlite3_step(m_stmt);
    if (rc == SQLITE_ROW)
        return true;
    if (rc == SQLITE_DONE)
        return false;
    m_ok = false;
    if (sqlite3 *db = sqlite3_db_handle(m_stmt))
        qWarning("sqlite stepRow failed (%d): %s", rc, sqlite3_errmsg(db));
    return false;
}

bool Database::Statement::stepDone()
{
    if (!m_stmt) {
        m_ok = false;
        return false;
    }
    const int rc = sqlite3_step(m_stmt);
    if (rc == SQLITE_DONE)
        return true;
    m_ok = false;
    if (sqlite3 *db = sqlite3_db_handle(m_stmt))
        qWarning("sqlite step failed (%d): %s", rc, sqlite3_errmsg(db));
    return false;
}

QString Database::Statement::text(int col) const
{
    if (!m_stmt)
        return {};
    const unsigned char *s = sqlite3_column_text(m_stmt, col);
    const int len = sqlite3_column_bytes(m_stmt, col);
    return s && len > 0 ? QString::fromUtf8(reinterpret_cast<const char *>(s), len) : QString();
}

int Database::Statement::integer(int col) const
{
    return m_stmt ? sqlite3_column_int(m_stmt, col) : 0;
}

qint64 Database::Statement::int64(int col) const
{
    return m_stmt ? qint64(sqlite3_column_int64(m_stmt, col)) : 0;
}
