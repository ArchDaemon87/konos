#pragma once

#include <QHash>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <atomic>
#include <memory>

class QThread;

// Tags (title, artist, album, genre, cover) of everything in the music folders,
// read directly with TagLib on a background thread and stored in SQLite (konos.db)
// with incremental delta updates so large libraries open and rescan instantly.
class MusicIndex : public QObject {
    Q_OBJECT
public:
    struct Track {
        QString path, title, artist, albumArtist, album, genre, art;
        // No album artist tag: who the album's other songs say it is, else
        // its main artist without "feat. …" (worked out, not saved).
        QString impliedAlbumArtist;
        int number = 0;
        int year = 0;        // release year, 0 if unknown
        qint64 duration = 0; // ms
        qint64 mtime = 0;    // file's modification time when read
        QString displayTitle() const;
        QString displayArtist() const;
        QString displayAlbum() const;
        QString displayGenre() const;
        QString displayAlbumArtist() const; // album artist, else the implied one, else the artist
        QString label() const; // "title - artist", as in the list
    };
    enum Field { Album, Artist, Genre, AlbumArtist };
    struct Group {
        QString key;  // identifies the group (albums: name + album artist)
        QString name;
        QString cover; // a track whose cover stands for the group
        QString artist; // albums: the album artist, or "Various Artists"
        int count = 0;
        int year = 0; // albums: earliest year among their tracks
    };

    static MusicIndex &instance();

    // An album's key: its name and album artist, ""\n"" between. Location::group
    // and Library::Favorite::target carry it with a "g:" prefix, and the artist
    // pages hold their own albums to it, so the format lives here and nowhere else.
    static QString albumKey(const QString &album, const QString &albumArtist);

    // Loads the saved index from SQLite without starting a filesystem scan.
    void ensureLoaded();
    // Loads the saved index and checks the music folders for changes (once).
    void ensureScanned();
    void rescan();
    bool isScanning() const { return m_scanning; }

    // Reads tags, duration, and optional cached embedded artwork via TagLib.
    static Track readTrackTags(const QString &path, qint64 mtime = 0, const QString &artCacheDir = {});

    QList<Track> tracks() const; // title order
    // Optionally only what's inside another group (e.g. one artist's albums).
    struct Within {
        Field field = Album;
        QString key;
        bool active = false; // false: everything
    };
    QList<Group> groups(Field field, const Within &within) const; // name order, "Unknown …" last
    QList<Group> groups(Field field) const { return groups(field, Within()); }
    QList<Track> tracksIn(Field field, const QString &key, const Within &within) const;
    QList<Track> tracksIn(Field field, const QString &key) const { return tracksIn(field, key, Within()); }
    bool hasTrackIn(Field field, const QString &key) const;
    QString firstTrackPathIn(Field field, const QString &key) const;
    QString groupName(Field field, const QString &key) const;
    // Up to n song paths per group, in one pass (for finding artist folders).
    QHash<QString, QStringList> samplePaths(Field field, int n) const;
    const Track *track(const QString &path) const;
    static QString fieldName(Field field);

    // Hide tracks from the library without touching the files on disk.
    void excludeTracks(const QStringList &paths);
    // Drop tracks that were deleted from disk.
    void removeTracks(const QStringList &paths);
    bool isExcluded(const QString &path) const;
    int excludedCount() const { return int(m_excluded.size()); }
    void clearExcluded();

    // Permanently deletes local files from disk and removes any now-empty
    // parent directories strictly inside protectedRoots.
    struct DeleteResult {
        QStringList deleted;
        QStringList failed;
    };
    static DeleteResult deleteFilesFromDrive(const QStringList &paths, const QStringList &protectedRoots);

    // Reloads the in-memory index from SQLite (migrating music.json once if present).
    void reloadFromStorage();

signals:
    void changed();
    void scanStateChanged();

private:
    MusicIndex();
    void load();
    bool save(const QString &markFlag = {}) const;
    bool persistDelta(const QStringList &removedPaths, const QList<Track> &upsertedTracks) const;
    void scanned(const QSet<QString> &existingFiles, const QList<Track> &updated, quint64 gen);
    static QString groupKey(const Track &t, Field field);
    void resolveAlbumArtists(); // fills in impliedAlbumArtist

    QHash<QString, Track> m_tracks;
    QSet<QString> m_excluded;
    QSet<QString> m_pendingDeletes; // paths deleted while a scan is in flight
    QString m_pendingMigrationFlag;
    bool m_loaded = false, m_scanned = false, m_scanning = false, m_rescanAgain = false;
    quint64 m_scanGen = 0;
    std::shared_ptr<std::atomic<bool>> m_cancel;
    QPointer<QThread> m_walker;
    QTimer m_notify, m_save;
};

inline MusicIndex &musicIndex() { return MusicIndex::instance(); }
