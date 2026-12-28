#pragma once

#include "librarylocation.h"

#include "library.h"

#include <QHash>
#include <QPointer>
#include <QStyledItemDelegate>
#include <QWidget>

class AlbumTracksPanel;
class QMenu;
class IconButton;
class QStandardItem;
class QHBoxLayout;
class QLabel;
class QLineEdit;
class QListView;
class QSortFilterProxyModel;
class QStandardItem;
class QStandardItemModel;
class QModelIndex;

// Columns of the details view.
enum class Column { Name, Artist, Album, Year, Duration, Size, Modified, Progress, Songs, Detail };

// Paints grid tiles (thumbnail, progress bar, name), list rows and details rows.
class EntryDelegate : public QStyledItemDelegate {
    Q_OBJECT
public:
    explicit EntryDelegate(QObject *parent = nullptr) : QStyledItemDelegate(parent) {}
    bool grid = true;
    QList<Column> columns; // non-empty: the details view (a list with columns)
    // Where each column sits in a row of this width (the header uses the same).
    QList<QPair<Column, QRectF>> columnRects(const QRectF &row) const;
    static QString columnTitle(Column c);
    QSize tileSize = {300, 214};
    bool square = false; // Music: tiles shaped like album art, with a detail line
    bool freeLayout = false; // tiles laid out by their size, not a fixed grid
    // Home and Recent: a "Music" / "Videos" title above the first row of each
    // kind, so recent music and recent videos don't run together.
    bool groupMedia = false;
    // The height of that title above this row (0 for rows that don't start one).
    int mediaGroupHeader(const QModelIndex &index) const;
    void paint(QPainter *p, const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    // Albums, artists, genres and playlists show a play and a ⋯ button on hover.
    enum TileButton { NoButton, PlayButton, MoreButton };
    static bool hasTileButtons(const QModelIndex &index);
    QRectF tileButtonRect(const QRect &itemRect, TileButton b) const;
    TileButton tileButtonAt(const QRect &itemRect, const QModelIndex &index, const QPoint &pos) const;
    QPoint mouse{-1, -1}; // in viewport coordinates, for the buttons' hover look
    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override;

    // A play queue of music is laid out like a music app's: Recently Played
    // (can be folded away), Now Playing and Playing Next, each with a title,
    // and two-line rows (title; artist – album). Set by the queue tab.
    struct MusicQueue {
        bool on = false;
        int current = -1;       // queue position playing (-1: none)
        int total = 0;
        bool recentFolded = false;
        QString nextAlbum;      // "From …" when everything next is one album
        QString nextCover;      // a track of that album, for its cover
    };
    MusicQueue musicQueue;
    // The section titles drawn above a queue row (0 if none).
    int queueHeaderHeight(const QModelIndex &index) const;
    // Whether pos (viewport) is on the Recently Played title above this row.
    bool onRecentTitle(const QRect &itemRect, const QModelIndex &index, const QPoint &pos) const;

private:
    void paintQueueRow(QPainter *p, const QStyleOptionViewItem &option, const QModelIndex &index) const;
    void paintDetails(QPainter *p, const QFont &baseFont, const QModelIndex &index,
                      const QList<QPair<Column, QRectF>> &cols, double progress) const;
    QPixmap thumbnail(const QModelIndex &index) const;

    mutable QList<Column> m_cachedCols;
    mutable double m_cachedRowLeft = 0.0;
    mutable double m_cachedRowWidth = -1.0;
    mutable QList<QPair<Column, QRectF>> m_cachedColRects;
};

// Media library browser: breadcrumbs, sort/view/search, grid or list.
// Used full-width (library mode) and as the compact side panel in player mode.
class LibraryView : public QWidget {
    Q_OBJECT
public:
    enum Mode { Full, Compact, QueueTab }; // QueueTab: the play queue inside the right-hand panel

    explicit LibraryView(Mode mode, QWidget *parent = nullptr);

    Section section() const { return m_loc.section; }
    void showSection(Section section);
    void showFolder(Section section, const QString &path);
    // Videos → view ("videos", "drives").
    void showVideos(const QString &view);
    static QList<QPair<QString, QString>> videoMenuEntries();
    static QString videoLabel(const QString &view);
    QString videoView() const { return m_loc.videos; }
    // Music → view ("songs", "albums", "artists", "genres", "folders"), optionally one group in it.
    void showMusic(const QString &view, const QString &groupKey = QString(), const QString &albumKey = QString());
    // The Music section's views, in menu order: {view, icon name}. The root
    // page lists them and the sidebar's Music item drops them down.
    static QList<QPair<QString, QString>> musicMenuEntries();
    static QString musicLabel(const QString &view);
    QString musicView() const { return m_loc.music; } // "": the root page
    QString folder() const { return m_loc.path; }
    // The now-playing links: open a track's album or artist. False when the
    // track isn't in the music index (or has no tags to go by).
    bool showAlbumOf(const QString &trackPath);
    bool showArtistOf(const QString &trackPath);
    void setQueue(const QStringList &items, int current);
    void setNowPlaying(const QString &location);
    void refresh();
    void refreshDeferred();
    void openPin(const Library::Pin &pin);
    // Dev hooks and tests: the view mode (0 grid, 1 list, 2 details) and sort.
    void setViewMode(int mode);
    void setSort(int key, bool desc);
    void showNetwork(const QString &path); // "", "radio", "podcasts", "m3u:<url>", "rss:<url>"

signals:
    void playRequested(const QStringList &items, int index);
    void playFromRequested(const QString &path, qint64 startMs); // startMs 0: from the beginning
    void enqueueRequested(const QStringList &items);
    void enqueueAndPlayRequested(const QStringList &items); // added to the end of the queue, playing the first
    void playNextRequested(const QStringList &items);       // inserted after what's playing
    void queueJumpRequested(int index);
    void queueRemoveRequested(int index);
    void queueRemoveRowsRequested(QList<int> rows); // several at once (queue positions)
    void queueClearRequested();
    void openNetworkRequested();
    void infoRequested(const QString &location);
    void addFolderRequested();
    void popOutRequested();
    void addFilesRequested();                                // queue tab's +
    void queueMoveRequested(QList<int> rows, int at);       // dragged within the queue; at = position before the drag
    void queueInsertRequested(const QStringList &items, int at); // dropped on the queue (-1: at the end)
    void sectionShown(Section section);
    void filesRemoved(const QStringList &paths);
    void statusMessage(const QString &text);

protected:
    void resizeEvent(QResizeEvent *) override;
    void showEvent(QShowEvent *) override;
    bool eventFilter(QObject *obj, QEvent *event) override;

private:
    void navigate(const Location &target, bool record = true);
    void reload();
    void reloadOrDefer();
    void rebuildHeader();
    void updateGrid();
    void activate(const QModelIndex &index);
    void showContextMenu(const QPoint &pos);
    void addPlaylistMenu(class QMenu &menu, const QStringList &items, const QString &suggestedName = {});
    bool tileButtonEvent(class QEvent *event);
    void showMoreMenu();
    void showSortMenu();
    void applySort();
    void loadSort();
    void saveSort();
    void setGridView(bool grid, bool remember = true);
    void applyViewMode(int mode, bool remember = true); // 0 grid, 1 list, 2 details
    int viewMode() const;
    QList<Column> detailColumns() const;
    void addPinAction(class QMenu &menu, const QModelIndex &index);
    void addFavoriteAction(class QMenu &menu, const QModelIndex &index, const QString &favKind);
    Library::Pin pinFor(const QModelIndex &index) const;
    Library::Pin pinForHere() const;
    void reloadNetwork(int &order, QString &empty);
    QString networkFeedKey() const; // what the open Network view lists
    void addFilesHere();
    void resync();
    QStringList roots() const;
    QStringList currentPlayable(int *indexOfPath = nullptr, const QString &path = QString()) const;
    int filterForSection() const;
    QStandardItem *addEntry(const LibraryEntry &e, int order);
    void reloadMusic(int &order, QString &empty);
    QStringList tracksFor(const QString &entryPath) const; // songs behind a group entry ("g:…"/"a:…")
    QStringList filesFor(const QModelIndex &idx) const;     // the media an entry stands for (folder, album, playlist…)
    QModelIndexList selectedRows() const;                  // selected entries, in list order
    void playSelection(bool replace);                       // replace the queue with, or add, the selection
    bool artistImages() const;
    void updateQueueCount(); // "3 items · 48m"
    bool isMusicQueue() const;
    // Album grids: a click opens the album's songs under its row.
    bool isAlbumTile(const QModelIndex &index) const;
    // Edit → Edit Metadata / Download Album Art for album or artist tiles
    // (one or several): false if they aren't albums or artists.
    bool addEditMenu(QMenu &menu, const QModelIndexList &tiles);
    void addLibraryRemovalActions(QMenu &menu, const QStringList &files, const QString &label, bool isArtist = false,
                                  bool isAlbum = false);
    void removeFromLibrary(const QStringList &files, const QString &label = {});
    void deletePermanently(const QStringList &files, const QString &label, bool isArtist = false, bool isAlbum = false);
    void removeVideoFoldersFromLibrary(const QStringList &folders, const QString &label = {});
    void removeVideosFromLibrary(const QStringList &paths, const QString &label = {});
    void deleteVideosPermanently(const QStringList &files, const QString &label = {});
    void openAlbumPanel(const QString &albumPath);
    void closeAlbumPanel(bool forget = true);
    int gridColumns() const;
    bool queueDragEvent(QEvent *event);

    Mode m_mode;
    Location m_loc;
    QList<Location> m_back, m_forward;
    QHash<QObject *, Location> m_crumbTargets;
    QHash<int, int> m_viewForSection; // 0 grid, 1 list, 2 details
    int m_sortKey = 0; // SortKey in libraryview.cpp
    bool m_sortDesc = false;
    bool m_eatRelease = false; // a press on a tile button was handled; keep its release from the list
    QPoint m_menuAt;           // global position for the next context menu (a tile's ⋯ button)

    QStringList m_queue;
    QSet<QString> m_queueSet;
    int m_queueCurrent = -1;
    QString m_nowPlaying;
    QList<QStandardItem *> m_nowPlayingItems;
    QHash<QString, QList<QStandardItem *>> m_itemsByPath;
    QHash<QString, QList<QStandardItem *>> m_itemsByThumb;
    QStringList m_prevVideoRoots;
    QStringList m_prevMusicRoots;
    bool m_dirtyReload = false;
    bool m_gridUpdatePending = false;

    QStandardItemModel *m_model;
    QSortFilterProxyModel *m_proxy;
    QListView *m_view;
    EntryDelegate *m_delegate;
    QLabel *m_empty;
    class DetailsHeader *m_detailsHeader = nullptr;
    QString m_remoteQuery;    // Radio / Podcasts: searching online for this
    class QTimer *m_searchTimer = nullptr;
    class QTimer *m_filterTimer = nullptr;
    class QTimer *m_queueCountTimer = nullptr;
    class HomePage *m_home = nullptr; // full mode's Home

    QWidget *m_header;
    QHBoxLayout *m_crumbs;
    QWidget *m_crumbHost = nullptr;
    // Fit the header to the width: the breadcrumb keeps its room, the count and
    // the artist-image choice give way, and the crumbs elide from the left.
    void fitCrumbs();
    bool m_wantArtistArt = false;
    IconButton *m_backBtn, *m_fwdBtn, *m_sortBtn, *m_viewBtn, *m_moreBtn;
    IconButton *m_searchBtn = nullptr, *m_popBtn = nullptr;
    IconButton *m_repeatBtn = nullptr, *m_shuffleBtn = nullptr, *m_removeBtn = nullptr, *m_addBtn = nullptr;
    QWidget *m_dropLine = nullptr; // where a drop on the queue would land
    QString m_openAlbum;                    // the album whose songs are open in the grid
    QStandardItem *m_albumSpacer = nullptr; // the full-width row they sit on
    QPointer<QWidget> m_albumHost;
    QPointer<AlbumTracksPanel> m_albumPanel;
    int m_albumWidth = 0; // how wide it was laid out
    QLabel *m_count;
    class SegmentedToggle *m_artistArt = nullptr; // Artists: artist images or album covers
    QLabel *m_title = nullptr;
    QLineEdit *m_search;
};
