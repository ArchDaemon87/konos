#pragma once

#include <QString>

struct sqlite3;
struct sqlite3_stmt;

// Shared SQLite database (<AppDataLocation>/konos.db) in WAL mode for scalable
// library, music index, and duration persistence. Reopens automatically if
// AppDataLocation changes (e.g. isolated unit tests).
class Database {
public:
    static Database &instance();

    // Ensures the database at the current AppDataLocation is open and migrated.
    bool ensureOpen();
    // Explicitly opens a specific database path (used by unit tests).
    bool openPath(const QString &path);
    void close();
    sqlite3 *raw() const { return m_db; }

    bool exec(const char *sql);
    QString flag(const QString &key, bool *ok = nullptr) const;
    bool setFlag(const QString &key, const QString &value);

    // RAII transaction: automatically rolls back if destroyed without commit().
    class Transaction {
    public:
        explicit Transaction(Database &db);
        ~Transaction();
        Transaction(const Transaction &) = delete;
        Transaction &operator=(const Transaction &) = delete;
        bool active() const { return m_active; }
        bool commit();

    private:
        Database &m_db;
        bool m_active = false;
    };

    // Thin RAII wrapper over sqlite3_stmt with UTF-8 QString binding.
    class Statement {
    public:
        Statement(Database &db, const char *sql);
        ~Statement();
        Statement(const Statement &) = delete;
        Statement &operator=(const Statement &) = delete;

        void reset();
        void bindText(int col, const QString &v);
        void bindInt(int col, int v);
        void bindInt64(int col, qint64 v);

        // Returns true while rows remain (SQLITE_ROW).
        bool stepRow();
        // Executes a non-query statement (expects SQLITE_DONE).
        bool stepDone();
        // False if prepare failed or the last step returned an error.
        bool ok() const { return m_ok; }

        QString text(int col) const;
        int integer(int col) const;
        qint64 int64(int col) const;

    private:
        sqlite3_stmt *m_stmt = nullptr;
        bool m_ok = true;
    };

private:
    Database();
    ~Database();
    bool initSchema();

    sqlite3 *m_db = nullptr;
    QString m_path;
};

inline Database &database() { return Database::instance(); }
