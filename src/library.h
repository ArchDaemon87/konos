#pragma once

#include <QCache>
#include <QDateTime>
#include <QHash>
#include <QMutex>
#include <QObject>
#include <QPixmap>
#include <QQueue>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <atomic>
#include <functional>

#include "locations.h"

struct LibraryEntry {
    EntryKind kind = EntryKind::Video;
    QString path;     // file path, folder path, URL, playlist name or action id
    QString name;     // display name
    qint64 size = 0;
    QDateTime modified;
};

// Persistent library state: recents, resume positions, playlists, streams.
class Library : public QObject {
    Q_OBJECT
public:
    static Library &instance();

    static bool isVideoFile(const QString &path);
    static bool isAudioFile(const QString &path);
    static bool isPlaylistFile(const QString &path);
    static bool isSubtitleFile(const QString &path);
    static bool isMedia(const QString &path) { return isVideoFile(path) || isAudioFile(path); }
    static bool isUrl(const QString &location);
    static QString displayName(const QString &location);
    static EntryKind kindFor(const QString &location);

    // Lists sub-folders and media in dir. filter: 0 = video, 1 = audio, 2 = any.
    QList<LibraryEntry> listFolder(const QString &dir, int filter) const;
    // All playable files in a folder (non-recursive), sorted by name.
    QStringList mediaInFolder(const QString &dir, int filter = 2) const;
    // Expands folders and playlist files into playable items.
    QStringList expand(const QStringList &locations) const;

    QStringList recent() const { return m_recent; }
    void addRecent(const QString &location);
    void removeRecent(const QString &location);
    void removeRecents(const QStringList &locations);
    void clearRecent();
    // Drops removed or deleted media from recent history, positions, playlists,
    // pins, and favorites.
    void forgetLocations(const QStringList &locations);

    // Resume position (ms) and progress ratio for a location.
    qint64 resumeTime(const QString &location) const;
    double progress(const QString &location) const;
    void setPosition(const QString &location, qint64 timeMs, qint64 lengthMs);
    void setWatched(const QString &location, bool watched);
    void clearPositions();

    QStringList playlistNames() const;
    QStringList playlist(const QString &name) const { return m_playlists.value(name); }
    QString createPlaylist(const QString &name);
    void renamePlaylist(const QString &from, const QString &to);
    void deletePlaylist(const QString &name);
    void addToPlaylist(const QString &name, const QStringList &items);
    void removeFromPlaylist(const QString &name, int index);
    void removeFromPlaylist(const QString &name, const QList<int> &indices);

    // Title, artist and cover remembered from playback (for the home page).
    struct Meta {
        QString title, artist, art;
    };
    Meta meta(const QString &location) const { return m_meta.value(location); }
    void setMeta(const QString &location, const Meta &meta);

    // Folders ranked by how often media in them is played or they're opened.
    void visitFolder(const QString &dir);
    QStringList frequentFolders(int count) const;

    QStringList streams() const { return m_streams; }
    void addStream(const QString &url, const QString &name = QString());
    void removeStream(const QString &url);
    // A name for a URL (a radio station, a channel, a podcast); empty if none.
    QString streamName(const QString &url) const { return m_names.value(url).first; }
    QString streamImage(const QString &url) const { return m_names.value(url).second; }
    void setStreamInfo(const QString &url, const QString &name, const QString &image = QString());

    // Channel lists (M3U links that list streams) and podcast feeds, saved
    // under Network.
    QStringList channelLists() const { return m_channelLists; }
    void addChannelList(const QString &url, const QString &name = QString());
    void removeChannelList(const QString &url);
    QStringList podcasts() const { return m_podcasts; }
    void addPodcast(const QString &feedUrl, const QString &name = QString());
    void removePodcast(const QString &feedUrl);

    // Shortcuts in the sidebar, under the sections.
    struct Pin {
        QString kind;   // "folder", "playlist", "file", "music", "channels", "podcast"
        QString target; // path, playlist name, URL, or for music "view\ngroup\nalbum"
        QString name;
        int section = 0; // folders: Section (Videos or Music)
        bool operator==(const Pin &o) const { return kind == o.kind && target == o.target; }
    };
    // Parses a music Pin::target (handles both '\x1f' and legacy '\n' delimiters).
    static void parseMusicPinTarget(const QString &target, QString *view, QString *group, QString *album);
    QList<Pin> pins() const { return m_pins; }
    bool isPinned(const QString &kind, const QString &target) const;
    void pin(const Pin &pin);
    void unpin(const QString &kind, const QString &target);
    void movePin(int from, int to);

    // Home's Favorites rows: an artist, an album (by its music-index key), or a
    // video (by path), starred from the right-click menu.
    struct Favorite {
        QString kind;   // "artist", "album", or "video"
        QString target; // the artist key, album key, or the file path
        QString name;
        QString detail; // album artist, video's folder, or artist detail
        QString art;    // artist/album: cover track or image path
        bool operator==(const Favorite &o) const { return kind == o.kind && target == o.target; }
    };
    QList<Favorite> favorites() const { return m_favorites; }
    bool isFavorite(const QString &kind, const QString &target) const;
    void addFavorite(const Favorite &favorite);
    void removeFavorite(const QString &kind, const QString &target);

    // Hide videos or subfolders from the Videos library without deleting files.
    void excludeVideoPaths(const QStringList &paths);
    bool isVideoExcluded(const QString &path) const;
    int excludedVideoCount() const { return int(m_excludedVideos.size()); }
    void clearExcludedVideos();

    void flush();
    void reloadFromStorage();

signals:
    void recentChanged();
    void positionsChanged();
    void playlistsChanged();
    void streamsChanged();
    void pinsChanged();
    void favoritesChanged();
    void excludedVideosChanged();

private:
    enum DirtyFlag : unsigned {
        DirtyNone           = 0,
        DirtyRecent         = 1u << 0,
        DirtyPositions      = 1u << 1,
        DirtyPlaylists      = 1u << 2,
        DirtyStreams        = 1u << 3,
        DirtyPins           = 1u << 4,
        DirtyFavorites      = 1u << 5,
        DirtyMeta           = 1u << 6,
        DirtyFolders        = 1u << 7,
        DirtyExcludedVideos = 1u << 8,
        DirtyAll            = 0x1FFu
    };

    Library();
    void load();
    bool loadLegacyJson(const QString &path);
    void pruneMissing(); // positions of deleted files
    void markDirty(unsigned flags, int delayMs = 800);
    bool save(bool retryOnFail = true);

    QStringList m_recent;
    QHash<QString, QPair<qint64, qint64>> m_positions; // location -> (time, length)
    QHash<QString, QStringList> m_playlists;
    QStringList m_playlistOrder;
    QStringList m_streams;
    QStringList m_channelLists;
    QHash<QString, QPair<QString, QString>> m_names; // saved URL → (name, picture)
    QStringList m_podcasts;
    QList<Pin> m_pins;
    QList<Favorite> m_favorites;
    QSet<QString> m_excludedVideos;
    QHash<QString, Meta> m_meta;
    QHash<QString, int> m_folderVisits;

    unsigned m_dirty = DirtyNone;
    QSet<QString> m_dirtyPositions;
    QSet<QString> m_dirtyMeta;
    QSet<QString> m_dirtyFolders;
    QString m_pendingMigrationFlag;
    bool m_positionsReset = false;
    bool m_metaReset = false;
    bool m_foldersReset = false;
    quint64 m_pruneGen = 0;
    QTimer m_saveTimer;
};

inline Library &library() { return Library::instance(); }

// Generates and caches thumbnails in the background. Pictures are read and
// decoded on worker threads, never while the library is painting.
class Thumbnailer : public QObject {
    Q_OBJECT
public:
    static Thumbnailer &instance();

    // Returns a cached thumbnail, or a null pixmap and loads (or makes) it;
    // ready() follows.
    QPixmap get(const QString &path);
    // A copy of pm at the size it's shown, made once and kept: drawing a
    // 480-pixel thumbnail into a small tile on every repaint is slow.
    // KeepAspectRatioByExpanding crops to the middle (covers); KeepAspectRatio fits.
    static QPixmap scaled(const QPixmap &pm, const QSize &size, qreal dpr, Qt::AspectRatioMode mode);
    // Decodes a single representative video frame (or embedded cover art) directly
    // via libav without spawning external processes.
    static QImage extractVideoFrame(const QString &path, int maxWidth = 480);
    // Look again next time (e.g. a cover turned up for this file).
    void forget(const QString &path);
    void clearCache();
    static void trimScaledCache();

    // User-chosen box art for folders (stored in <CacheLocation>/folderart/).
    static QString folderArtCacheFile(const QString &folderPath);
    static bool hasCustomFolderArt(const QString &folderPath);
    void setFolderArt(const QString &folderPath, const QByteArray &imageData, bool saveLocalPoster,
                      std::function<void(const QString &error)> done);
    void clearFolderArt(const QString &folderPath);

signals:
    void ready(const QString &path);

private:
    Thumbnailer();
    void pumpLoads();
    void pump();
    void loaded(const QString &path, const QString &source, const QImage &image, int result, bool forceRefresh);
    void insert(const QString &path, const QPixmap &pm);

    QString m_cacheDir;
    QCache<QString, QPixmap> m_memory;
    QHash<QString, QString> m_alias; // track/folder path -> canonical art source key in m_memory
    QSet<QString> m_skipDiskCache;   // paths forgotten since last read: delete stale disk thumb on worker
    QQueue<QString> m_loadQueue;
    int m_loadRunning = 0;
    QQueue<QString> m_queue;
    QSet<QString> m_pending;
    QSet<QString> m_failed;
    QSet<QString> m_loading; // queued or being read on a worker thread
    std::atomic<quint64> m_epoch{0}; // bumped by clearCache(): older loads are dropped
    QMutex m_pathEpochMutex;
    QHash<QString, quint64> m_pathEpoch; // per-path epoch bumped by forget(path)
    QMutex m_folderArtMutex;
    QHash<QString, quint64> m_folderArtGen; // per-folder generation guarding setFolderArt/clearFolderArt
    int m_running = 0;
};
