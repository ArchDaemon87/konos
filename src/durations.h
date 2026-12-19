#pragma once

#include <QHash>
#include <QObject>
#include <QQueue>
#include <QSet>
#include <QTimer>

// How long media files are (for "3 items · 48m" in the queue). Known lengths
// come from the music index or playback; others are probed with TagLib (audio)
// or libavformat (video) in the background and kept in AppData/konos.db.
class Durations : public QObject {
    Q_OBJECT
public:
    static Durations &instance();
    // Length in ms, or -1 while unknown (ready() follows once it's read).
    qint64 duration(const QString &location);

    // Synchronous container/tag duration probe in ms, or -1 if unreadable.
    static qint64 probeDurationMs(const QString &path);

    void flush();
    void reloadFromStorage();

signals:
    void ready(const QString &location);

private:
    Durations();
    void load();
    void pump();
    bool save(bool retryOnFail = true);

    struct Entry {
        qint64 mtime = 0;
        qint64 ms = 0;
    };
    QHash<QString, Entry> m_byPath; // path -> (mtime, ms); zero stat() calls on hot lookups
    QSet<QString> m_dirtyPaths;
    QSet<QString> m_failedPaths;
    QString m_pendingMigrationFlag;
    QQueue<QString> m_queue;
    QSet<QString> m_queued;
    int m_inFlight = 0;
    quint64 m_epoch = 0;
    QTimer m_saveTimer;
};
