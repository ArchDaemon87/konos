#include "libraryview.h"
#include "collation.h"
#include "drives.h"
#include "librarydetails.h"
#include "libraryroles.h"
#include "homepage.h"
#include "albumpanel.h"
#include "musicindex.h"
#include "durations.h"
#include "artistimages.h"
#include "musiceditors.h"
#include "librarydialogs.h"
#include "filedialogs.h"
#include "netfeeds.h"
#include "showpresets.h"
#include "prefs.h"
#include "theme.h"
#include "widgets.h"

#include <QAbstractItemView>
#include <QAction>
#include <QActionGroup>
#include <QApplication>
#include <QCollator>
#include <QDesktopServices>
#include <QDir>
#include <QDropEvent>
#include <QMimeData>
#include <QFile>
#include <QFileInfo>
#include <QPointer>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QScrollBar>
#include <QSortFilterProxyModel>
#include <QStandardItemModel>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <random>

namespace {
class EntryProxy : public QSortFilterProxyModel {
public:
    using QSortFilterProxyModel::QSortFilterProxyModel;
    int key = 0;
    int hideBefore = -1; // rows ordered before this are hidden
    bool groupMedia = false; // Home/Recent: music above videos

    struct TextKey {
        bool empty = true;
        QCollatorSortKey key;
    };
    int sortKeysRole = -1;
    std::vector<TextKey> sortKeys;

    void clearSortKeys()
    {
        sortKeysRole = -1;
        sortKeys.clear();
    }

    void prepareSortKeys(const QStandardItemModel *model)
    {
        int role = -1;
        if (key == SortName || key == SortUnwatched || key == SortWatched)
            role = Qt::DisplayRole;
        else if (key == SortArtist)
            role = ArtistRole;
        else if (key == SortAlbum)
            role = AlbumRole;
        if (role < 0 || !model) {
            clearSortKeys();
            return;
        }
        const int n = model->rowCount();
        sortKeysRole = role;
        sortKeys.clear();
        sortKeys.reserve(size_t(n));
        const QCollator &coll = textCollator();
        for (int r = 0; r < n; ++r) {
            const QString t = model->item(r)->data(role).toString();
            sortKeys.push_back({t.isEmpty(), t.isEmpty() ? QCollatorSortKey(coll.sortKey(QString())) : coll.sortKey(t)});
        }
    }

protected:
    bool lessThan(const QModelIndex &a, const QModelIndex &b) const override
    {
        // An open album's songs sort as their row's last album, just after it.
        const bool pa = a.data(AnchorRole).isValid(), pb = b.data(AnchorRole).isValid();
        if (pa && pb)
            return false;
        if (pa || pb) {
            const QModelIndex A = pa ? sourceModel()->index(a.data(AnchorRole).toInt(), 0) : a;
            const QModelIndex B = pb ? sourceModel()->index(b.data(AnchorRole).toInt(), 0) : b;
            if (A == B)
                return sortOrder() == Qt::DescendingOrder ? pa : pb;
            return lessThan(A, B);
        }
        const auto ka = EntryKind(a.data(KindRole).toInt());
        const auto kb = EntryKind(b.data(KindRole).toInt());
        // Actions ("Create playlist") stay on top, then folders.
        const bool desc = sortOrder() == Qt::DescendingOrder;
        auto rank = [](EntryKind k) {
            return k == EntryKind::Action || k == EntryKind::Category ? 0 : (k == EntryKind::Folder ? 1 : 2);
        };
        if (rank(ka) != rank(kb))
            return desc ? rank(ka) > rank(kb) : rank(ka) < rank(kb);
        if (groupMedia) { // Home/Recent: the music above the videos, whatever the sort
            auto mediaRank = [](EntryKind k) {
                return k == EntryKind::Audio ? 0 : k == EntryKind::Video ? 1 : -1;
            };
            const int ma = mediaRank(ka), mb = mediaRank(kb);
            if (ma >= 0 && mb >= 0 && ma != mb)
                return desc ? ma > mb : ma < mb;
        }
        if (rank(ka) == 0) // the Music menu keeps its order
            return desc ? a.data(OrderRole).toInt() > b.data(OrderRole).toInt()
                        : a.data(OrderRole).toInt() < b.data(OrderRole).toInt();
        // Ties keep the natural order, whichever way the list is sorted.
        auto natural = [&] {
            const int oa = a.data(OrderRole).toInt(), ob = b.data(OrderRole).toInt();
            return desc ? oa > ob : oa < ob;
        };
        auto byText = [&](int role) {
            if (sortKeysRole == role && size_t(a.row()) < sortKeys.size() && size_t(b.row()) < sortKeys.size()) {
                const TextKey &ka = sortKeys[size_t(a.row())];
                const TextKey &kb = sortKeys[size_t(b.row())];
                if (ka.empty != kb.empty)
                    return desc ? ka.empty : kb.empty;
                if (ka.key < kb.key)
                    return true;
                if (kb.key < ka.key)
                    return false;
                return natural();
            }
            const QString ta = a.data(role).toString(), tb = b.data(role).toString();
            if (ta.isEmpty() != tb.isEmpty()) // untagged last
                return desc ? ta.isEmpty() : tb.isEmpty();
            const int c = textCollator().compare(ta, tb);
            return c ? c < 0 : natural();
        };
        auto byName = [&] {
            if (sortKeysRole == Qt::DisplayRole && size_t(a.row()) < sortKeys.size() &&
                size_t(b.row()) < sortKeys.size()) {
                const TextKey &ka = sortKeys[size_t(a.row())];
                const TextKey &kb = sortKeys[size_t(b.row())];
                if (ka.key < kb.key)
                    return !desc;
                if (kb.key < ka.key)
                    return desc;
                return natural();
            }
            const int c = textCollator().compare(a.data(Qt::DisplayRole).toString(), b.data(Qt::DisplayRole).toString());
            return c ? (desc ? c > 0 : c < 0) : natural();
        };
        switch (key) {
        case SortUnwatched:
        case SortWatched: { // a fixed order (the menu never reverses it), names within each
            static const int unwatchedFirst[] = {0, 1, 2}, watchedFirst[] = {2, 1, 0};
            const int *rank = key == SortUnwatched ? unwatchedFirst : watchedFirst;
            const int ra = rank[watchState(a)], rb = rank[watchState(b)];
            if (ra != rb)
                return desc ? ra > rb : ra < rb;
            return byName(); // A–Z either way
        }
        case SortDuration: {
            const qint64 la = lengthOf(a), lb = lengthOf(b);
            if ((la < 0) != (lb < 0)) // unknown last
                return desc ? la < 0 : lb < 0;
            return la != lb ? la < lb : natural();
        }
        case SortProgress: {
            const double pa = library().progress(a.data(PathRole).toString());
            const double pb = library().progress(b.data(PathRole).toString());
            return pa != pb ? pa < pb : natural();
        }
        case SortYear: {
            const int ya = a.data(YearRole).toInt(), yb = b.data(YearRole).toInt();
            if ((ya == 0) != (yb == 0)) // unknown year last
                return desc ? ya == 0 : yb == 0;
            return ya != yb ? ya < yb : natural();
        }
        case SortArtist:
            return byText(ArtistRole);
        case SortAlbum:
            return byText(AlbumRole);
        case SortName: {
            if (sortKeysRole == Qt::DisplayRole && size_t(a.row()) < sortKeys.size() &&
                size_t(b.row()) < sortKeys.size()) {
                const TextKey &ka = sortKeys[size_t(a.row())];
                const TextKey &kb = sortKeys[size_t(b.row())];
                if (ka.key < kb.key)
                    return true;
                if (kb.key < ka.key)
                    return false;
                return natural();
            }
            const int c = textCollator().compare(a.data(Qt::DisplayRole).toString(), b.data(Qt::DisplayRole).toString());
            return c ? c < 0 : natural();
        }
        case 2:
            return a.data(DateRole).toDateTime() < b.data(DateRole).toDateTime();
        case 3:
            return a.data(SizeRole).toLongLong() < b.data(SizeRole).toLongLong();
        default:
            return a.data(OrderRole).toInt() < b.data(OrderRole).toInt();
        }
    }
public:
    // Turns a dragged entry into the files behind it (folders, music groups, playlists).
    std::function<QStringList(const QModelIndex &)> resolve;

    QStringList mimeTypes() const override { return {"text/uri-list", kQueueRowsMime}; }
    QMimeData *mimeData(const QModelIndexList &indexes) const override
    {
        QList<QUrl> urls;
        QStringList rows;
        for (const QModelIndex &idx : indexes) {
            const auto kind = EntryKind(idx.data(KindRole).toInt());
            if (kind == EntryKind::Action || kind == EntryKind::Category)
                continue;
            const QString path = idx.data(PathRole).toString();
            const QStringList files = resolve ? resolve(idx) : QStringList{path};
            for (const QString &f : files)
                urls << (Library::isUrl(f) ? QUrl(f) : QUrl::fromLocalFile(f));
            rows << QString::number(idx.data(OrderRole).toInt());
        }
        if (urls.isEmpty())
            return nullptr;
        auto *mime = new QMimeData;
        mime->setUrls(urls);
        mime->setData(kQueueRowsMime, rows.join(',').toUtf8());
        return mime;
    }
    Qt::ItemFlags flags(const QModelIndex &index) const override
    {
        Qt::ItemFlags f = QSortFilterProxyModel::flags(index) & ~Qt::ItemIsDropEnabled;
        const auto kind = EntryKind(index.data(KindRole).toInt());
        if (kind == EntryKind::Action || kind == EntryKind::Category)
            f &= ~Qt::ItemIsDragEnabled;
        return f;
    }

protected:
    bool filterAcceptsRow(int row, const QModelIndex &parent) const override
    {
        const QModelIndex idx = sourceModel()->index(row, 0, parent);
        if (idx.data(OrderRole).toInt() < hideBefore) // the music queue's folded Recently Played
            return false;
        if (filterRegularExpression().pattern().isEmpty())
            return true;
        if (EntryKind(idx.data(KindRole).toInt()) == EntryKind::Action)
            return false;
        return QSortFilterProxyModel::filterAcceptsRow(row, parent);
    }
};
} // namespace

QList<QPair<QString, QString>> LibraryView::videoMenuEntries()
{
    return {{"videos", "videos"}, {"drives", "drive"}};
}

QString LibraryView::videoLabel(const QString &view)
{
    if (view == "drives")
        return tr("Mounted Drives");
    return tr("Local Library");
}

QList<QPair<QString, QString>> LibraryView::musicMenuEntries()
{
    return {{"artists", "artist"},
            {"albums", "album"},
            {"songs", "song"},
            {"genres", "genre"},
            {"folders", "folder"}};
}

QString LibraryView::musicLabel(const QString &view)
{
    return musicViewName(view);
}

// ---------------------------------------------------------------------------
// LibraryView

LibraryView::LibraryView(Mode mode, QWidget *parent) : QWidget(parent), m_mode(mode)
{
    setObjectName(mode == Full ? "Library" : "SidePanel");
    setAttribute(Qt::WA_StyledBackground);
    m_viewForSection = {{int(Section::Home), 0},     {int(Section::Videos), 0},    {int(Section::Music), 0},
                        {int(Section::Network), 1},  {int(Section::Playlists), 1}, {int(Section::Recent), 0},
                        {int(Section::Queue), 1}};
    if (mode == Full) // "1:2,2:0": section → view, kept between runs
        for (const QString &pair : prefs().string("ui/viewModes").split(',', Qt::SkipEmptyParts))
            m_viewForSection[pair.section(':', 0, 0).toInt()] = qBound(0, pair.section(':', 1).toInt(), 2);
    else // the side panel starts as lists
        for (auto it = m_viewForSection.begin(); it != m_viewForSection.end(); ++it)
            it.value() = 1;

    auto *lay = new QVBoxLayout(this);
    lay->setSpacing(0);

    m_backBtn = new IconButton("arrow-left", this);
    m_fwdBtn = new IconButton("arrow-right", this);
    m_sortBtn = new IconButton("sort", this);
    m_viewBtn = new IconButton("grid", this);
    m_moreBtn = new IconButton("more", this);
    m_backBtn->setToolTip(tr("Back"));
    m_fwdBtn->setToolTip(tr("Forward"));
    m_sortBtn->setToolTip(tr("Sort"));
    m_viewBtn->setToolTip(mode == Full ? tr("Grid, list or details") : tr("Grid or list"));
    m_moreBtn->setToolTip(tr("More"));
    m_count = new QLabel(this);
    m_count->setProperty("role", "dim");
    m_search = new QLineEdit(this);
    m_search->setPlaceholderText(tr("Search"));
    m_search->setAccessibleName(tr("Search this view"));
    m_search->setProperty("role", "search");
    m_search->setClearButtonEnabled(true);
    m_search->setFocusPolicy(Qt::ClickFocus);
    auto *searchIcon = new QLabel(m_search);
    searchIcon->setAttribute(Qt::WA_TransparentForMouseEvents);
    auto updateSearchIcon = [searchIcon] {
        searchIcon->setPixmap(theme().pixmap("search", theme().pal().textDim, 18, 2.0));
    };
    updateSearchIcon();
    connect(&theme(), &Theme::changed, searchIcon, updateSearchIcon);
    searchIcon->move(12, 9);
    searchIcon->resize(18, 18);

    // Artist images or album covers, as one of two pictures rather than a
    // dropdown that says which: the silhouette is the artist, the record is
    // the cover.
    m_artistArt = new SegmentedToggle("artist-art", "album-art", this);
    m_artistArt->setButtonToolTip(0, tr("Artist images"));
    m_artistArt->setButtonToolTip(1, tr("Album covers"));
    m_artistArt->setToolTip(tr("Picture shown for each artist"));
    m_artistArt->setFixedSize(70, 32);
    m_artistArt->setCurrent(prefs().get("music/artistArt").toString() == "artist" ? 0 : 1);
    m_artistArt->hide();
    connect(m_artistArt, &SegmentedToggle::changed, this, [this](int i) {
        prefs().set("music/artistArt", i == 0 ? "artist" : "cover"); // reloads
    });

    m_header = new QWidget(this);
    m_crumbHost = new QWidget(m_header);
    QWidget *crumbHost = m_crumbHost;
    m_crumbs = new QHBoxLayout(crumbHost);
    m_crumbs->setContentsMargins(0, 0, 0, 0);
    m_crumbs->setSpacing(4);

    if (mode == Full) {
        lay->setContentsMargins(28, 14, 8, 0);
        auto *h = new QHBoxLayout(m_header);
        h->setContentsMargins(0, 0, 20, 12);
        h->setSpacing(4);
        h->addWidget(m_backBtn);
        h->addWidget(m_fwdBtn);
        h->addSpacing(10);
        h->addWidget(crumbHost, 1); // the crumbs get what the toolbar leaves
        h->addWidget(m_artistArt);
        h->addSpacing(12);
        h->addWidget(m_count);
        h->addSpacing(8);
        h->addWidget(m_sortBtn);
        h->addWidget(m_viewBtn);
        h->addSpacing(8);
        m_search->setMinimumWidth(160);
        m_search->setMaximumWidth(340);
        m_search->setFixedHeight(36);
        h->addWidget(m_search);
        h->addSpacing(8);
        h->addWidget(m_moreBtn);
        lay->addWidget(m_header);
        lay->addWidget(hline(this));
        lay->addSpacing(20);
    } else {
        lay->setContentsMargins(18, 14, 18, 0);
        m_popBtn = new IconButton("external", this);
        m_popBtn->setToolTip(tr("Open in library"));
        m_searchBtn = new IconButton("search", this);
        m_searchBtn->setToolTip(tr("Search"));
        m_title = new QLabel(this);
        m_title->setProperty("role", "title");
        auto *v = new QVBoxLayout(m_header);
        v->setContentsMargins(0, 0, 0, 10);
        v->setSpacing(10);
        auto *row1 = new QHBoxLayout;
        row1->setSpacing(4);
        row1->addWidget(m_backBtn);
        row1->addWidget(m_fwdBtn);
        row1->addSpacing(6);
        row1->addWidget(m_title, 1);
        row1->addWidget(m_moreBtn);
        row1->addWidget(m_popBtn);
        auto *row2 = new QHBoxLayout;
        row2->setContentsMargins(6, 0, 0, 0);
        row2->setSpacing(4);
        row2->addWidget(m_count);
        row2->addStretch();
        row2->addWidget(m_artistArt);
        row2->addWidget(m_sortBtn);
        row2->addWidget(m_viewBtn);
        row2->addWidget(m_searchBtn);
        if (mode == QueueTab) {
            // Only the queue, under the panel's tabs: no navigation or title.
            lay->setContentsMargins(18, 16, 18, 0);
            for (QWidget *w : std::initializer_list<QWidget *>{m_backBtn, m_fwdBtn, m_title, m_popBtn})
                w->hide();
            row1->removeWidget(m_moreBtn);
            m_viewBtn->hide();
            m_searchBtn->hide();
            // Like the video's queue: sort, repeat, shuffle, remove, add, more.
            m_repeatBtn = new IconButton("repeat", this);
            m_shuffleBtn = new IconButton("shuffle", this);
            m_removeBtn = new IconButton("minus", this);
            m_removeBtn->setToolTip(tr("Remove the selected item"));
            m_addBtn = new IconButton("plus", this);
            m_addBtn->setToolTip(tr("Add files to the queue"));
            for (IconButton *b : {m_repeatBtn, m_shuffleBtn, m_removeBtn, m_addBtn})
                row2->addWidget(b);
            row2->addWidget(m_moreBtn);
            delete row1;
            auto syncOrder = [this] {
                const int repeat = prefs().integer("playback/repeat");
                m_repeatBtn->setIconName(repeat == 1 ? "repeat-one" : "repeat");
                m_repeatBtn->setActive(repeat != 0);
                m_repeatBtn->setToolTip(repeat == 0 ? tr("Repeat: off") : repeat == 1 ? tr("Repeat: this item")
                                                                                        : tr("Repeat: whole queue"));
                m_shuffleBtn->setActive(prefs().flag("playback/shuffle"));
                m_shuffleBtn->setToolTip(prefs().flag("playback/shuffle") ? tr("Shuffle: on") : tr("Shuffle: off"));
            };
            syncOrder();
            connect(&prefs(), &Prefs::changed, this, [this, syncOrder](const QString &key) {
                if (key == "playback/repeat" || key == "playback/shuffle")
                    syncOrder();
                if (key == "playback/shuffle" && m_delegate->musicQueue.on)
                    m_view->viewport()->update(); // the section titles say what shuffle does
                if (key == "ui/queueRecentFolded" && m_delegate->musicQueue.on)
                    reload();
            });
            connect(m_repeatBtn, &IconButton::clicked, this, [] {
                static const int next[] = {2, 0, 1}; // off → all → one → off
                prefs().set("playback/repeat", next[qBound(0, prefs().integer("playback/repeat"), 2)]);
            });
            connect(m_shuffleBtn, &IconButton::clicked, this,
                    [] { prefs().set("playback/shuffle", !prefs().flag("playback/shuffle")); });
            connect(m_addBtn, &IconButton::clicked, this, &LibraryView::addFilesRequested);
            connect(m_removeBtn, &IconButton::clicked, this, [this] {
                QList<int> rows;
                for (const QModelIndex &idx : selectedRows())
                    rows << idx.data(OrderRole).toInt();
                if (!rows.isEmpty())
                    emit queueRemoveRowsRequested(rows);
            });
        } else {
            v->addLayout(row1);
        }
        v->addLayout(row2);
        v->addWidget(m_search);
        m_search->setVisible(false);
        crumbHost->hide();
        lay->addWidget(m_header);
        lay->addWidget(hline(this));
        lay->addSpacing(12);
        connect(m_searchBtn, &IconButton::clicked, this, [this] {
            m_search->setVisible(!m_search->isVisible());
            if (m_search->isVisible())
                m_search->setFocus();
            else
                m_search->clear();
        });
        connect(m_popBtn, &IconButton::clicked, this, &LibraryView::popOutRequested);
    }

    m_model = new QStandardItemModel(this);
    auto *proxy = new EntryProxy(this);
    m_proxy = proxy;
    // Disable live sorting so bulk appendRow() loops stay O(N) instead of O(N^2).
    m_proxy->setDynamicSortFilter(false);
    m_proxy->setSourceModel(m_model);
    m_proxy->setFilterCaseSensitivity(Qt::CaseInsensitive);
    m_proxy->setSortRole(Qt::DisplayRole);
    m_proxy->sort(0);

    m_view = new QListView(this);
    m_view->setObjectName("entries");
    m_view->setAccessibleName(tr("Library"));
    m_delegate = new EntryDelegate(m_view);
    m_view->setItemDelegate(m_delegate);
    m_view->setModel(m_proxy);
    m_view->setMouseTracking(true);
    m_view->viewport()->setAttribute(Qt::WA_Hover);
    m_view->setFrameShape(QFrame::NoFrame);
    m_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_view->setSelectionMode(QAbstractItemView::ExtendedSelection); // Ctrl/Shift-click, Ctrl+A
    m_view->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    m_view->verticalScrollBar()->setSingleStep(24);
    m_view->setUniformItemSizes(true);
    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    m_view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_view->viewport()->setCursor(Qt::PointingHandCursor);
    m_view->installEventFilter(this);
    m_view->viewport()->installEventFilter(this); // tile buttons; drops on the queue
    // Drag entries out (to the queue); the queue also takes drops and reorders.
    proxy->resolve = [this](const QModelIndex &idx) { return filesFor(idx); };
    m_view->setDragEnabled(true);
    m_view->setDragDropMode(QAbstractItemView::DragOnly);
    m_view->setDefaultDropAction(Qt::CopyAction);
    if (mode == QueueTab) {
        m_view->setAcceptDrops(true);
        m_view->viewport()->setAcceptDrops(true);
        m_view->setDragDropMode(QAbstractItemView::DragDrop);
        m_dropLine = new QWidget(m_view->viewport());
        m_dropLine->setAttribute(Qt::WA_TransparentForMouseEvents);
        m_dropLine->hide();
        connect(m_view->selectionModel(), &QItemSelectionModel::selectionChanged, this,
                [this] { m_removeBtn->setEnabled(m_view->selectionModel()->hasSelection()); });
        m_queueCountTimer = new QTimer(this);
        m_queueCountTimer->setSingleShot(true);
        m_queueCountTimer->setInterval(50);
        connect(m_queueCountTimer, &QTimer::timeout, this, &LibraryView::updateQueueCount);
        connect(&Durations::instance(), &Durations::ready, this, [this](const QString &path) {
            if (m_queueSet.contains(path) && !m_queueCountTimer->isActive())
                m_queueCountTimer->start();
        });
    }
    if (mode == Full) {
        m_detailsHeader = new DetailsHeader(m_delegate, m_view, this);
        m_detailsHeader->hide();
        m_detailsHeader->clicked = [this](Column col) {
            const bool music = m_loc.section == Section::Music && !m_loc.music.isEmpty() && m_loc.music != "folders";
            int key = SortName;
            switch (col) {
            case Column::Name: key = music && m_loc.music != "songs" && m_loc.group.isEmpty() ? SortDefault : SortName; break;
            case Column::Artist: key = SortArtist; break;
            case Column::Album: key = SortAlbum; break;
            case Column::Year: key = SortYear; break;
            case Column::Duration: key = SortDuration; break;
            case Column::Size: key = SortSize; break;
            case Column::Modified: key = SortDate; break;
            case Column::Progress: key = SortProgress; break;
            case Column::Songs:
            case Column::Detail: return;
            }
            // The same column again turns the order around.
            setSort(key, key == m_sortKey ? !m_sortDesc : (key == SortDate || key == SortProgress));
        };
        lay->addWidget(m_detailsHeader);
    }
    lay->addWidget(m_view, 1);
    if (mode == Full) {
        m_home = new HomePage(this);
        m_home->hide();
        lay->addWidget(m_home, 1);
        connect(m_home, &HomePage::playRequested, this, &LibraryView::playRequested);
        connect(m_home, &HomePage::enqueueRequested, this, &LibraryView::enqueueRequested);
        connect(m_home, &HomePage::sectionRequested, this, [this](Section s) { navigate({s, {}, {}}); });
        connect(m_home, &HomePage::artistRequested, this,
                [this](const QString &key) { navigate({Section::Music, {}, {}, "artists", "g:" + key}); });
        connect(m_home, &HomePage::albumRequested, this,
                [this](const QString &key) { navigate({Section::Music, {}, {}, "albums", "g:" + key}); });
        connect(m_home, &HomePage::folderRequested, this, [this](const QString &path) {
            // Open it under Music if it's inside a music folder, else Videos.
            Section section = Section::Videos;
            for (const QString &root : prefs().list("library/musicFolders"))
                if (!root.isEmpty() && (path == root || path.startsWith(QDir::cleanPath(root) + "/")))
                    section = Section::Music;
            navigate({section, path, {}});
        });
    }

    m_empty = new QLabel(m_view);
    m_empty->setAlignment(Qt::AlignCenter);
    m_empty->setProperty("role", "muted");
    m_empty->setWordWrap(true);
    m_empty->hide();

    // A click opens folders, albums and playlists but only selects media;
    // media plays on double-click or Enter. (Not QListView::activated: some
    // styles fire it on a single click.)
    connect(m_view, &QListView::clicked, this, [this](const QModelIndex &idx) {
        if (QApplication::keyboardModifiers() == Qt::NoModifier && !isMediaEntry(idx))
            activate(idx);
    });
    connect(m_view, &QListView::doubleClicked, this, [this](const QModelIndex &idx) {
        if (QApplication::keyboardModifiers() == Qt::NoModifier && isMediaEntry(idx))
            activate(idx);
    });
    connect(m_view, &QListView::customContextMenuRequested, this, &LibraryView::showContextMenu);
    connect(m_backBtn, &IconButton::clicked, this, [this] {
        if (m_back.isEmpty())
            return;
        m_forward.prepend(m_loc);
        navigate(m_back.takeLast(), false);
    });
    connect(m_fwdBtn, &IconButton::clicked, this, [this] {
        if (m_forward.isEmpty())
            return;
        m_back.append(m_loc);
        navigate(m_forward.takeFirst(), false);
    });
    connect(m_viewBtn, &IconButton::clicked, this, [this] {
        applyViewMode(m_mode == Full ? (viewMode() + 1) % 3 : (viewMode() == 0 ? 1 : 0));
    });
    connect(m_sortBtn, &IconButton::clicked, this, &LibraryView::showSortMenu);
    connect(m_moreBtn, &IconButton::clicked, this, &LibraryView::showMoreMenu);
    m_searchTimer = new QTimer(this);
    m_searchTimer->setSingleShot(true);
    m_searchTimer->setInterval(600);
    connect(m_searchTimer, &QTimer::timeout, this, [this] { reload(); });
    m_filterTimer = new QTimer(this);
    m_filterTimer->setSingleShot(true);
    m_filterTimer->setInterval(120);
    connect(m_filterTimer, &QTimer::timeout, this, [this] {
        if (m_albumSpacer)
            closeAlbumPanel();
        m_proxy->setFilterFixedString(m_search->text());
        m_count->setText(itemCount(m_proxy->rowCount()));
    });
    connect(m_search, &QLineEdit::textChanged, this, [this](const QString &t) {
        if (m_home && m_home->isVisible()) {
            m_home->setFilter(t);
            return;
        }
        // Radio and Podcasts search online (after a pause in typing).
        if (m_loc.section == Section::Network && (m_loc.path == "radio" || m_loc.path == "podcasts")) {
            const QString q = t.trimmed().length() >= 2 ? t.trimmed() : QString();
            if (q != m_remoteQuery) {
                m_remoteQuery = q;
                m_searchTimer->start();
            }
            return;
        }
        if (m_model->rowCount() > 500) {
            m_filterTimer->start();
        } else {
            m_filterTimer->stop();
            if (m_albumSpacer)
                closeAlbumPanel();
            m_proxy->setFilterFixedString(t);
            m_count->setText(itemCount(m_proxy->rowCount()));
        }
    });

    auto repaint = [this] {
        if (isVisible())
            m_view->viewport()->update();
    };
    auto repaintPath = [this](const QString &path) {
        if (!isVisible())
            return;
        auto repaintItems = [this](const QList<QStandardItem *> &list) {
            for (QStandardItem *it : list) {
                const QModelIndex pidx = m_proxy->mapFromSource(it->index());
                if (pidx.isValid())
                    m_view->viewport()->update(m_view->visualRect(pidx));
            }
        };
        const auto items = m_itemsByPath.value(path);
        const auto thumbItems = m_itemsByThumb.value(path);
        if (items.isEmpty() && thumbItems.isEmpty())
            return;
        repaintItems(items);
        repaintItems(thumbItems);
    };
    connect(&Thumbnailer::instance(), &Thumbnailer::ready, this, repaintPath);
    connect(&NetFeeds::instance(), &NetFeeds::imageReady, this, [this] {
        if (isVisible() && m_loc.section == Section::Network)
            m_view->viewport()->update();
    });
    connect(&NetFeeds::instance(), &NetFeeds::ready, this, [this](const QString &key) {
        if (m_loc.section == Section::Network && key == networkFeedKey()) {
            if (!isVisible()) {
                m_dirtyReload = true;
                return;
            }
            const int scroll = m_view->verticalScrollBar()->value();
            reload();
            m_view->verticalScrollBar()->setValue(scroll);
        }
    });
    connect(&Durations::instance(), &Durations::ready, this, [this, repaintPath](const QString &path) {
        if (!m_delegate->columns.isEmpty())
            repaintPath(path);
    });
    connect(&library(), &Library::positionsChanged, this, repaint);
    connect(&theme(), &Theme::changed, this, repaint);
    connect(&library(), &Library::recentChanged, this, [this] {
        if (m_loc.section == Section::Recent || m_loc.section == Section::Home)
            reloadOrDefer();
    });
    connect(&ArtistImages::instance(), &ArtistImages::ready, this, [this](const QString &name, const QString &file) {
        if (m_loc.music != "artists" || !m_loc.group.isEmpty() || !artistImages())
            return;
        if (file.isEmpty()) { // a chosen picture was dropped: back to the album cover
            reloadOrDefer();
            return;
        }
        for (int i = 0; i < m_model->rowCount(); ++i) {
            QStandardItem *it = m_model->item(i);
            if (EntryKind(it->data(KindRole).toInt()) == EntryKind::Group && it->data(ArtistRole).toString() == name) {
                const QString oldThumb = it->data(ThumbRole).toString();
                if (!oldThumb.isEmpty() && oldThumb != file)
                    m_itemsByThumb[oldThumb].removeAll(it);
                it->setData(file, ThumbRole);
                if (!file.isEmpty() && !m_itemsByThumb[file].contains(it))
                    m_itemsByThumb[file] << it;
            }
        }
        if (isVisible())
            m_view->viewport()->update(); // same file name when a picture is replaced
    });
    connect(&musicIndex(), &MusicIndex::changed, this, [this] {
        if (m_loc.section != Section::Music || m_loc.music.isEmpty() || m_loc.music == "folders")
            return;
        if (!isVisible()) {
            m_dirtyReload = true;
            return;
        }
        const int scroll = m_view->verticalScrollBar()->value();
        const QString filter = m_search->text();
        reload();
        if (!filter.isEmpty())
            m_proxy->setFilterFixedString(filter);
        m_view->verticalScrollBar()->setValue(scroll);
    });
    connect(&library(), &Library::playlistsChanged, this, [this] {
        if (m_loc.section == Section::Playlists)
            reloadOrDefer();
    });
    connect(&library(), &Library::streamsChanged, this, [this] {
        if (m_loc.section == Section::Network && !m_loc.path.startsWith("radio"))
            reloadOrDefer();
    });
    connect(&library(), &Library::excludedVideosChanged, this, [this] {
        if (m_loc.section == Section::Videos && m_loc.videos != "drives")
            reloadOrDefer();
    });
    m_prevVideoRoots = prefs().list("library/videoFolders");
    m_prevMusicRoots = prefs().list("library/musicFolders");
    connect(&prefs(), &Prefs::changed, this, [this](const QString &key) {
        if (key == "ui/thumbSize")
            updateGrid();
        if (key == "library/videoFolders" || key == "library/musicFolders") {
            const bool isVideoKey = (key == "library/videoFolders");
            QStringList &prev = isVideoKey ? m_prevVideoRoots : m_prevMusicRoots;
            const QStringList cur = prefs().list(key);
            if (!m_loc.path.isEmpty() &&
                ((isVideoKey && m_loc.section == Section::Videos && m_loc.videos != "drives") ||
                 (!isVideoKey && m_loc.section == Section::Music && m_loc.music == "folders"))) {
                const QString cleanCur = QDir::cleanPath(m_loc.path);
                auto inList = [&cleanCur](const QStringList &rootsList) {
                    for (const QString &r : rootsList) {
                        if (r.isEmpty())
                            continue;
                        const QString cr = QDir::cleanPath(r);
                        if (cleanCur == cr || cleanCur.startsWith(cr + QLatin1Char('/')))
                            return true;
                    }
                    return false;
                };
                if (inList(prev) && !inList(cur))
                    m_loc.path.clear();
            }
            prev = cur;
        }
        if (key.startsWith("library/") || (key == "network/directories" && m_loc.section == Section::Network) ||
            ((key == "music/artistMode" || key == "music/artistArt") && m_loc.music == "artists"))
            reloadOrDefer();
        if (key == "music/artistArt")
            m_artistArt->setCurrent(prefs().get(key).toString() == "artist" ? 0 : 1);
        if (key == "music/albumYearDesc" && m_loc.music == "artists" && !m_loc.group.isEmpty() && m_loc.album.isEmpty()) {
            loadSort();
            applySort();
        }
    });

    connect(&DriveMonitor::instance(), &DriveMonitor::changed, this, [this] {
        if (m_loc.section == Section::Videos && m_loc.videos == "drives" && m_loc.path.isEmpty())
            reloadOrDefer();
    });

    if (m_mode == QueueTab) {
        m_loc = {Section::Queue, {}, {}};
        loadSort();
        static_cast<EntryProxy *>(m_proxy)->key = m_sortKey;
        // QueueTab must start in List mode (square album art rows) rather than Grid mode (16:9 video cards).
        applyViewMode(1, false);
        m_dirtyReload = true;
    } else if (m_mode == Compact) {
        m_loc = {Section::Home, {}, {}};
        loadSort();
        static_cast<EntryProxy *>(m_proxy)->key = m_sortKey;
        applyViewMode(m_viewForSection.value(int(Section::Home), 0) == 0 ? 0 : 1, false);
        m_dirtyReload = true;
    } else {
        navigate({Section::Home, {}, {}}, false);
    }
}

void LibraryView::showVideos(const QString &view)
{
    if (view == "drives") {
        navigate({Section::Videos, {}, {}, {}, {}, {}, "drives"});
        return;
    }
    navigate({Section::Videos, {}, {}, {}, {}, {}, "videos"});
}

void LibraryView::showSection(Section section)
{
    if (m_loc == normalized({section})) {
        reload();
        return;
    }
    navigate({section, {}, {}});
}

void LibraryView::showFolder(Section section, const QString &path)
{
    navigate({section, path, {}});
}

void LibraryView::showMusic(const QString &view, const QString &groupKey, const QString &albumKey)
{
    navigate({Section::Music, {}, {}, view, groupKey.isNull() ? QString() : "g:" + groupKey,
              albumKey.isNull() ? QString() : "a:" + albumKey});
}

bool LibraryView::showAlbumOf(const QString &trackPath)
{
    const MusicIndex::Track *t = musicIndex().track(trackPath);
    if (!t || t->album.isEmpty())
        return false;
    // As MusicIndex groups albums: the album's name and album artist.
    showMusic("albums", MusicIndex::albumKey(t->album, t->albumArtist));
    return true;
}

bool LibraryView::showArtistOf(const QString &trackPath)
{
    const MusicIndex::Track *t = musicIndex().track(trackPath);
    if (!t || t->artist.isEmpty())
        return false;
    const QString key = musicField("artists") == MusicIndex::Artist || t->albumArtist.isEmpty()
                            ? t->artist
                            : t->albumArtist;
    showMusic("artists", key);
    return true;
}

void LibraryView::refresh()
{
    reload();
}

void LibraryView::refreshDeferred()
{
    reloadOrDefer();
}

// The queue tab shows music its own way, when music is what's playing (or,
// before anything plays, all that's queued) and the queue is in its own order.
bool LibraryView::isMusicQueue() const
{
    if (m_mode != QueueTab || m_loc.section != Section::Queue || m_queue.isEmpty() || m_sortKey != SortDefault || m_sortDesc)
        return false;
    if (m_queueCurrent >= 0 && m_queueCurrent < m_queue.size())
        return Library::kindFor(m_queue.at(m_queueCurrent)) == EntryKind::Audio;
    for (const QString &loc : m_queue)
        if (Library::kindFor(loc) != EntryKind::Audio)
            return false;
    return true;
}

void LibraryView::setQueue(const QStringList &items, int current)
{
    const bool sameItems = (items == m_queue);
    if (sameItems && current == m_queueCurrent)
        return;
    if (!sameItems) {
        m_queue = items;
        m_queueSet = QSet<QString>(items.cbegin(), items.cend());
    }
    m_queueCurrent = current;
    if (m_loc.section == Section::Queue) {
        if (!isVisible()) {
            m_dirtyReload = true;
            return;
        }
        // Fast path: when only the current index moved in a non-music queue,
        // update the highlighted row in place without rebuilding the model.
        if (sameItems && !m_delegate->musicQueue.on && !isMusicQueue()) {
            setNowPlaying(m_nowPlaying);
            m_view->viewport()->update();
            return;
        }
        reload();
    }
}

void LibraryView::setNowPlaying(const QString &location)
{
    m_nowPlaying = location;
    if (m_albumPanel)
        m_albumPanel->setNowPlaying(location);
    for (QStandardItem *old : std::as_const(m_nowPlayingItems))
        old->setData(false, Qt::UserRole + 50);
    m_nowPlayingItems.clear();
    if (m_loc.section == Section::Queue) {
        if (m_queueCurrent >= 0 && m_queueCurrent < m_model->rowCount()) {
            if (QStandardItem *it = m_model->item(m_queueCurrent)) {
                it->setData(true, Qt::UserRole + 50);
                m_nowPlayingItems << it;
            }
        }
    } else if (!location.isEmpty()) {
        for (QStandardItem *it : m_itemsByPath.value(location)) {
            it->setData(true, Qt::UserRole + 50);
            m_nowPlayingItems << it;
        }
    }
}

void LibraryView::navigate(const Location &target, bool record)
{
    closeAlbumPanel();
    Location loc = normalized(target); // Music means Artists, folders mean Folders
    // Resolve single-root folder upfront so Back history stores the real location.
    if (loc.path.isEmpty() &&
        ((loc.section == Section::Videos && loc.videos != QLatin1String("drives")) ||
         (loc.section == Section::Music && loc.music == QLatin1String("folders")))) {
        const QStringList folders = prefs().list(loc.section == Section::Music ? "library/musicFolders"
                                                                               : "library/videoFolders");
        QStringList valid;
        for (const QString &f : folders)
            if (QFileInfo(f).isDir())
                valid << f;
        if (valid.size() == 1)
            loc.path = valid.first();
    }
    if (record && !(loc == m_loc)) {
        m_back.append(m_loc);
        m_forward.clear();
    }
    m_loc = loc;
    if ((loc.section == Section::Videos || loc.section == Section::Music) && !loc.path.isEmpty())
        library().visitFolder(loc.path);
    m_remoteQuery.clear();
    m_search->clear();
    loadSort();
    static_cast<EntryProxy *>(m_proxy)->key = m_sortKey;
    const bool menu = loc.section == Section::Music && loc.music.isEmpty();
    applyViewMode(menu ? 1 : m_mode == Full ? m_viewForSection.value(int(loc.section), 0)
                                           : (m_viewForSection.value(int(loc.section), 0) == 0 ? 0 : 1), false);
    reload();
    emit sectionShown(loc.section);
}

QStringList LibraryView::roots() const
{
    QStringList r;
    const QStringList folders = prefs().list(m_loc.section == Section::Music ? "library/musicFolders"
                                                                             : "library/videoFolders");
    for (const QString &f : folders)
        if (QFileInfo(f).isDir())
            r << f;
    return r;
}

int LibraryView::filterForSection() const
{
    switch (m_loc.section) {
    case Section::Videos: return 0;
    case Section::Music: return 1;
    default: return 2;
    }
}

QStandardItem *LibraryView::addEntry(const LibraryEntry &e, int order)
{
    auto *item = new QStandardItem(e.name);
    item->setData(int(e.kind), KindRole);
    item->setData(e.path, PathRole);
    item->setData(order, OrderRole);
    item->setData(e.size, SizeRole);
    item->setData(e.modified, DateRole);
    const bool cur = m_loc.section == Section::Queue ? order == m_queueCurrent : e.path == m_nowPlaying;
    item->setData(cur, Qt::UserRole + 50);
    if (cur)
        m_nowPlayingItems << item;
    if (!e.path.isEmpty())
        m_itemsByPath[e.path] << item;
    if (e.kind != EntryKind::Category && e.kind != EntryKind::Group && e.kind != EntryKind::Action)
        item->setToolTip(e.path);
    m_model->appendRow(item);
    return item;
}

void LibraryView::reloadOrDefer()
{
    if (isVisible())
        reload();
    else
        m_dirtyReload = true;
}

void LibraryView::reload()
{
    m_dirtyReload = false;
    closeAlbumPanel(false); // opened again below, if the album is still here
    // Detach the proxy and silence per-row model signals during bulk population
    // so appendRow() + setData() doesn't fire 30k+ signals or sort twice.
    m_proxy->sort(-1);
    static_cast<EntryProxy *>(m_proxy)->clearSortKeys();
    m_proxy->setSourceModel(nullptr);
    m_nowPlayingItems.clear();
    m_itemsByPath.clear();
    m_itemsByThumb.clear();
    QSignalBlocker modelBlocker(m_model);
    m_model->clear();
    {
        EntryDelegate::MusicQueue mq;
        mq.on = isMusicQueue();
        if (mq.on) {
            mq.current = m_queueCurrent;
            mq.total = int(m_queue.size());
            mq.recentFolded = prefs().flag("ui/queueRecentFolded");
        }
        m_delegate->musicQueue = mq;
        auto *proxy = static_cast<EntryProxy *>(m_proxy);
        const int hide = mq.on && mq.recentFolded ? mq.current : -1;
        if (proxy->hideBefore != hide) {
            proxy->hideBefore = hide;
            proxy->invalidate();
        }
        m_view->setUniformItemSizes(!mq.on);
    }
    const bool home = m_home && m_loc.section == Section::Home;
    // The Music menu is a fixed list: no sorting or grid.
    const bool menu = m_loc.section == Section::Music && m_loc.music.isEmpty();
    if (m_home) {
        m_home->setVisible(home);
        m_view->setVisible(!home);
    }
    m_sortBtn->setVisible(!home && !menu);
    m_viewBtn->setVisible(!home && !menu && m_mode != QueueTab);
    m_wantArtistArt = m_loc.section == Section::Music && m_loc.music == "artists" && m_loc.group.isEmpty();
    m_artistArt->setVisible(m_wantArtistArt);
    if (home) {
        modelBlocker.unblock();
        m_proxy->setSourceModel(m_model);
        m_home->reload(); // Home is a page of rows, not a list: it has no count to give
        m_empty->hide();
        m_backBtn->setEnabled(!m_back.isEmpty());
        m_fwdBtn->setEnabled(!m_forward.isEmpty());
        rebuildHeader();
        return;
    }
    QString empty;
    int order = 0;
    auto entryFor = [](const QString &loc, bool statFile = true) {
        LibraryEntry e;
        e.kind = Library::kindFor(loc);
        e.path = loc;
        e.name = Library::displayName(loc);
        if (Library::isUrl(loc) && !library().streamName(loc).isEmpty())
            e.name = library().streamName(loc);
        if (const MusicIndex::Track *t = e.kind == EntryKind::Audio ? musicIndex().track(loc) : nullptr)
            e.name = t->label();
        if (statFile && !Library::isUrl(loc)) {
            const QFileInfo fi(loc);
            e.size = fi.size();
            e.modified = fi.lastModified();
        }
        return e;
    };

    switch (m_loc.section) {
    case Section::Home: {
        for (const QString &loc : library().recent()) {
            const double pr = library().progress(loc);
            if (pr > 0.01 && pr < 0.95 && order < 10)
                addEntry(entryFor(loc), order++);
        }
        for (const QString &f : prefs().list("library/videoFolders") + prefs().list("library/musicFolders")) {
            if (!QFileInfo(f).isDir())
                continue;
            LibraryEntry e;
            e.kind = EntryKind::Folder;
            e.path = f;
            e.name = QFileInfo(f).fileName();
            addEntry(e, order++);
        }
        empty = tr("Nothing here yet.\nOpen a file with Ctrl+O, drop media onto the window,\nor add folders in Settings → Library.");
        break;
    }
    case Section::Videos:
    case Section::Music: {
        if (m_loc.section == Section::Music && m_loc.music != "folders") {
            reloadMusic(order, empty);
            break;
        }
        if (m_loc.section == Section::Videos && m_loc.videos == "drives") {
            if (m_loc.path.isEmpty()) {
                for (const MountedDrive &d : Drives::mountedDrives()) {
                    LibraryEntry e;
                    e.kind = EntryKind::Folder;
                    e.path = d.path;
                    e.name = d.name;
                    addEntry(e, order++)->setData(QStringLiteral("drive"), IconRole);
                }
                empty = tr("No mounted drives found.\nPlug in a USB or external drive and it will appear here.");
            } else {
                for (const LibraryEntry &e : library().listFolder(m_loc.path, filterForSection()))
                    addEntry(e, order++);
                empty = tr("This folder has no %1.").arg(tr("videos"));
            }
            break;
        }
        const QStringList rs = roots();
        if (!m_loc.path.isEmpty()) {
            // If the open folder was deleted or excluded, walk up to the nearest valid
            // ancestor. Allow browsing arbitrary local folders outside configured roots
            // (e.g. Frequently Visited Folders, Go to series), only clamping to roots if
            // the folder originally lived under a configured root.
            auto underRoots = [&rs](const QString &p) {
                const QString cp = QDir::cleanPath(p);
                for (const QString &r : rs) {
                    const QString cr = QDir::cleanPath(r);
                    if (cp == cr || cp.startsWith(cr + QLatin1Char('/')))
                        return true;
                }
                return false;
            };
            QString cur = QDir::cleanPath(m_loc.path);
            const bool startedUnderRoot = underRoots(cur);
            while (!cur.isEmpty()) {
                const bool excluded = (m_loc.section == Section::Videos && library().isVideoExcluded(cur));
                const bool ok = QDir(cur).exists() && !excluded && (!startedUnderRoot || underRoots(cur));
                if (ok)
                    break;
                const qsizetype slash = cur.lastIndexOf(QLatin1Char('/'));
                if (slash <= 0) {
                    cur.clear();
                    break;
                }
                cur.truncate(slash);
            }
            m_loc.path = cur;
        }
        if (m_loc.path.isEmpty() && rs.size() == 1)
            m_loc.path = rs.first();
        if (m_loc.path.isEmpty()) {
            for (const QString &r : rs) {
                LibraryEntry e;
                e.kind = EntryKind::Folder;
                e.path = r;
                e.name = QFileInfo(r).fileName();
                addEntry(e, order++);
            }
        } else {
            for (const LibraryEntry &e : library().listFolder(m_loc.path, filterForSection()))
                addEntry(e, order++);
        }
        empty = rs.isEmpty() ? tr("No %1 folder configured.\nAdd one in Settings → Library.").arg(sectionName(m_loc.section).toLower())
                             : tr("This folder has no %1.").arg(m_loc.section == Section::Music ? tr("music") : tr("videos"));
        break;
    }
    case Section::Network:
        reloadNetwork(order, empty);
        break;
    case Section::Playlists: {
        if (m_loc.playlist.isEmpty()) {
            LibraryEntry create;
            create.kind = EntryKind::Action;
            create.path = "create-playlist";
            create.name = tr("Create playlist");
            addEntry(create, order++);
            for (const QString &name : library().playlistNames()) {
                LibraryEntry e;
                e.kind = EntryKind::Playlist;
                e.path = name;
                e.name = name;
                addEntry(e, order++);
            }
        } else {
            for (const QString &loc : library().playlist(m_loc.playlist))
                addEntry(entryFor(loc), order++);
            empty = tr("This playlist is empty.\nRight-click media and choose “Add to playlist”.");
        }
        break;
    }
    case Section::Recent:
        for (const QString &loc : library().recent())
            addEntry(entryFor(loc), order++);
        empty = tr("Media you play will show up here.");
        break;
    case Section::Queue: {
        // Music gets its own layout (EntryDelegate::MusicQueue): titles
        // with the artist and album under them, and no "Watched".
        EntryDelegate::MusicQueue &mq = m_delegate->musicQueue;
        QStringList nextAlbums;
        QString nextCover;
        for (const QString &loc : m_queue) {
            LibraryEntry e = entryFor(loc, false);
            const MusicIndex::Track *t = mq.on && e.kind == EntryKind::Audio ? musicIndex().track(loc) : nullptr;
            if (t)
                e.name = t->displayTitle();
            QStandardItem *item = addEntry(e, order);
            if (t) {
                item->setData(t->displayArtist(), ArtistRole);
                item->setData(t->album, AlbumRole);
            }
            if (order > m_queueCurrent) {
                nextAlbums << (t ? MusicIndex::albumKey(t->album, t->displayAlbumArtist()) : QString());
                if (nextCover.isEmpty() && t)
                    nextCover = loc;
            }
            ++order;
        }
        nextAlbums.removeDuplicates();
        if (mq.on && nextAlbums.size() == 1 && !nextAlbums.first().section('\n', 0, 0).isEmpty()) {
            mq.nextAlbum = nextAlbums.first().section('\n', 0, 0);
            mq.nextCover = nextCover;
        }
        empty = tr("The play queue is empty.");
        break;
    }
    }

    // Home and Recent mix songs and videos: title each run so they don't blur
    // into one long list, and keep music above videos whatever the sort.
    modelBlocker.unblock();
    const bool grouped = m_loc.section == Section::Home || m_loc.section == Section::Recent;
    m_delegate->groupMedia = grouped;
    auto *proxy = static_cast<EntryProxy *>(m_proxy);
    proxy->groupMedia = grouped;
    proxy->prepareSortKeys(m_model);
    m_proxy->setSourceModel(m_model);
    // The group titles make rows different heights, which uniform sizes can't do.
    m_view->setUniformItemSizes(!m_delegate->musicQueue.on && !(grouped && !m_delegate->grid));
    m_proxy->sort(0, m_sortDesc ? Qt::DescendingOrder : Qt::AscendingOrder);
    int realItems = 0;
    for (int i = 0; i < m_model->rowCount(); ++i)
        if (EntryKind(m_model->item(i)->data(KindRole).toInt()) != EntryKind::Action)
            ++realItems;
    m_count->setText(itemCount(realItems));
    if (m_loc.section == Section::Queue)
        updateQueueCount();
    if (m_removeBtn)
        m_removeBtn->setEnabled(false);
    m_empty->setText(empty);
    m_empty->setVisible(realItems == 0 && !empty.isEmpty());
    m_empty->setGeometry(m_view->rect().adjusted(20, 0, -20, -m_view->height() / 4));
    m_backBtn->setEnabled(!m_back.isEmpty());
    m_fwdBtn->setEnabled(!m_forward.isEmpty());
    rebuildHeader();
    updateGrid();
    if (!m_openAlbum.isEmpty())
        openAlbumPanel(m_openAlbum);
}

QString LibraryView::networkFeedKey() const
{
    const QString &p = m_loc.path;
    if (p == "radio")
        return m_remoteQuery.isEmpty() ? QStringLiteral("radio:top") : QString("radio:search:" + m_remoteQuery);
    if (p == "podcasts")
        return m_remoteQuery.isEmpty() ? QString() : "podcasts:search:" + m_remoteQuery;
    if (p.startsWith("m3u:") || p.startsWith("rss:"))
        return p;
    return {};
}

// Network: saved streams and lists, Radio and Podcasts, or one of the online
// lists (stations, a podcast's episodes, a channel list).
void LibraryView::reloadNetwork(int &order, QString &empty)
{
    auto action = [&](const QString &id, const QString &name) {
        LibraryEntry e;
        e.kind = EntryKind::Action;
        e.path = id;
        e.name = name;
        addEntry(e, order++);
    };
    auto list = [&](const QString &path, const QString &name, const QString &icon, const QString &image = {},
                    const QString &detail = {}) {
        LibraryEntry e;
        e.kind = EntryKind::Folder;
        e.path = path;
        e.name = name;
        QStandardItem *item = addEntry(e, order++);
        item->setData(icon, IconRole);
        item->setData(image, ThumbRole);
        item->setData(detail, DetailRole);
        item->setToolTip(path.mid(4));
        return item;
    };
    auto hostName = [](const QString &url) {
        const QUrl u(url);
        return u.host().isEmpty() ? url : u.host() + (u.fileName().isEmpty() ? QString() : " · " + u.fileName());
    };
    const QString &path = m_loc.path;
    if (path.isEmpty()) {
        action("open-network", tr("Open network stream…"));
        for (const auto &[id, name, icon] : {std::tuple{QString("radio"), tr("Radio"), QString("radio")},
                                             std::tuple{QString("podcasts"), tr("Podcasts"), QString("podcast")}}) {
            LibraryEntry e;
            e.kind = EntryKind::Category;
            e.path = id;
            e.name = name;
            addEntry(e, order++)->setData(icon, IconRole);
        }
        for (const QString &url : library().channelLists()) {
            const QString name = library().streamName(url);
            list("m3u:" + url, name.isEmpty() ? hostName(url) : name, "stream", {}, tr("Channel list"));
        }
        for (const QString &url : library().streams()) {
            LibraryEntry e;
            e.kind = EntryKind::Stream;
            e.path = url;
            e.name = library().streamName(url).isEmpty() ? url : library().streamName(url);
            QStandardItem *item = addEntry(e, order++);
            item->setData(library().streamImage(url), ThumbRole);
        }
        return;
    }
    if (path == "podcasts") {
        action("add-podcast", tr("Add a podcast by its feed link…"));
        if (m_remoteQuery.isEmpty()) {
            for (const QString &url : library().podcasts()) {
                const QString name = library().streamName(url);
                list("rss:" + url, name.isEmpty() ? hostName(url) : name, "podcast", library().streamImage(url));
            }
            empty = tr("No podcasts yet.\nSearch for one above, or add one by its feed link.");
            return;
        }
    }
    const QString key = networkFeedKey();
    if (key.isEmpty())
        return;
    const NetFeeds::Feed feed = NetFeeds::instance().feed(key);
    if (key.startsWith("podcasts:")) {
        for (const NetFeeds::Item &it : feed.items)
            list("rss:" + it.url, it.title, "podcast", it.image, it.detail);
    } else {
        // Remember a podcast's title and artwork for the list of podcasts.
        if (key.startsWith("rss:") && !feed.title.isEmpty() && library().podcasts().contains(key.mid(4)))
            library().setStreamInfo(key.mid(4), feed.title, feed.image);
        for (const NetFeeds::Item &it : feed.items) {
            LibraryEntry e;
            e.kind = key.startsWith("rss:") ? EntryKind::Audio : EntryKind::Stream;
            e.path = it.url;
            e.name = it.title;
            e.modified = it.date;
            QStandardItem *item = addEntry(e, order++);
            item->setData(it.image, ThumbRole);
            item->setData(it.detail, DetailRole);
            item->setToolTip(it.detail.isEmpty() ? it.url : it.detail);
        }
    }
    empty = feed.loading && feed.items.isEmpty() ? tr("Loading…") : feed.error;
}

// Music: the menu (Add, Songs, Albums, Artists, Genres, Folders), or a view
// built from the tags in the music index.
void LibraryView::reloadMusic(int &order, QString &empty)
{
    MusicIndex &index = musicIndex();
    index.ensureScanned();
    if (m_loc.music.isEmpty()) {
        LibraryEntry add;
        add.kind = EntryKind::Action;
        add.path = "add-music-folder";
        add.name = tr("Add");
        addEntry(add, order++);
        for (const auto &v : musicMenuEntries()) {
            LibraryEntry e;
            e.kind = EntryKind::Category;
            e.path = v.first;
            e.name = musicViewName(v.first);
            addEntry(e, order++)->setData(v.second, IconRole);
        }
        return;
    }

    auto addTrack = [this, &order](const MusicIndex::Track &t) {
        LibraryEntry e;
        e.kind = EntryKind::Audio;
        e.path = t.path;
        e.name = t.label();
        e.modified = t.mtime > 0 ? QDateTime::fromSecsSinceEpoch(t.mtime) : QDateTime();
        QStandardItem *item = addEntry(e, order++);
        item->setData(t.year, YearRole);
        item->setData(t.artist, ArtistRole);
        item->setData(t.album, AlbumRole);
    };
    const MusicIndex::Field field = musicField(m_loc.music);
    auto addGroup = [this, &order](const MusicIndex::Group &g, const QString &path, const QString &icon,
                                   bool showArtist) {
        LibraryEntry e;
        e.kind = EntryKind::Group;
        e.path = path;
        e.name = g.name;
        QStandardItem *item = addEntry(e, order++);
        item->setData(icon, IconRole);
        item->setData(g.cover, ThumbRole);
        if (!g.cover.isEmpty())
            m_itemsByThumb[g.cover] << item;
        item->setData(g.year, YearRole);
        QStringList detail;
        if (icon == "album") {
            item->setData(g.artist, ArtistRole);
            if (showArtist && !g.artist.isEmpty())
                detail << g.artist;
            if (g.year)
                detail << QString::number(g.year);
        }
        detail << songCount(g.count);
        item->setData(detail.join(" · "), DetailRole);
        return item;
    };
    const bool artists = m_loc.music == "artists";
    if (m_loc.music == "songs") {
        for (const MusicIndex::Track &t : index.tracks())
            addTrack(t);
    } else if (artists && !m_loc.album.isEmpty()) {
        // Artist → album: its songs (only this artist's, on a compilation).
        for (const MusicIndex::Track &t : index.tracksIn(MusicIndex::Album, m_loc.album.mid(2),
                                                         within(field, m_loc.group.mid(2))))
            addTrack(t);
    } else if (artists && !m_loc.group.isEmpty()) {
        // Artist: their albums.
        for (const MusicIndex::Group &g : index.groups(MusicIndex::Album, within(field, m_loc.group.mid(2))))
            addGroup(g, "a:" + g.key, "album", false);
    } else if (!m_loc.group.isEmpty()) {
        for (const MusicIndex::Track &t : index.tracksIn(field, m_loc.group.mid(2)))
            addTrack(t);
    } else {
        const QString icon = artists ? "artist" : field == MusicIndex::Genre ? "genre" : "album";
        const bool pictures = artists && artistImages();
        const QHash<QString, QStringList> samples = pictures ? index.samplePaths(field, 6) : QHash<QString, QStringList>();
        for (const MusicIndex::Group &g : index.groups(field)) {
            QStandardItem *item = addGroup(g, "g:" + g.key, icon, true);
            if (pictures) {
                // The artist's picture, or the album cover until (unless) there is one.
                const QString picture = ArtistImages::instance().image(g.key, samples.value(g.key));
                if (!picture.isEmpty()) {
                    item->setData(picture, ThumbRole);
                    m_itemsByThumb[picture] << item;
                }
                item->setData(g.key, ArtistRole);
            }
        }
    }
    if (prefs().list("library/musicFolders").isEmpty())
        empty = tr("No music folder configured.\nGo back to Music and choose “Add”.");
    else if (index.isScanning())
        empty = tr("Looking for music…");
    else
        empty = tr("No music found in your music folders.");
}

QStringList LibraryView::tracksFor(const QString &entryPath) const
{
    QStringList out;
    const MusicIndex::Field field = musicField(m_loc.music);
    const QList<MusicIndex::Track> tracks =
        entryPath.startsWith("a:")
            ? musicIndex().tracksIn(MusicIndex::Album, entryPath.mid(2), within(field, m_loc.group.mid(2)))
            : musicIndex().tracksIn(field, entryPath.mid(2));
    for (const MusicIndex::Track &t : tracks)
        out << t.path;
    return out;
}

QStringList LibraryView::filesFor(const QModelIndex &idx) const
{
    const QString path = idx.data(PathRole).toString();
    switch (EntryKind(idx.data(KindRole).toInt())) {
    case EntryKind::Group:
        return tracksFor(path);
    case EntryKind::Folder:
        if (path.startsWith("m3u:") || path.startsWith("rss:")) { // what's loaded of an online list
            QStringList urls;
            for (const NetFeeds::Item &it : NetFeeds::instance().feed(path).items)
                urls << it.url;
            return urls;
        }
        return library().mediaInFolder(path, filterForSection());
    case EntryKind::Playlist:
        return library().expand(library().playlist(path));
    case EntryKind::Video:
    case EntryKind::Audio:
    case EntryKind::Stream:
        return {path};
    default:
        return {};
    }
}

QModelIndexList LibraryView::selectedRows() const
{
    QModelIndexList sel = m_view->selectionModel()->selectedIndexes();
    std::sort(sel.begin(), sel.end(), [](const QModelIndex &a, const QModelIndex &b) { return a.row() < b.row(); });
    return sel;
}

void LibraryView::playSelection(bool replace)
{
    QStringList files;
    for (const QModelIndex &idx : selectedRows())
        files << filesFor(idx);
    if (files.isEmpty())
        return;
    if (replace)
        emit playRequested(files, 0);
    else
        emit enqueueRequested(files);
}

bool LibraryView::artistImages() const
{
    return prefs().get("music/artistArt").toString() == "artist";
}

void LibraryView::rebuildHeader()
{
    // Title (compact) or breadcrumbs (full).
    QStringList parts;
    QList<Location> targets;
    parts << sectionName(m_loc.section);
    targets << Location{m_loc.section, {}, {}};
    if (m_loc.section == Section::Videos && m_loc.videos == "drives") {
        parts << videoLabel("drives");
        targets << Location{Section::Videos, {}, {}, {}, {}, {}, "drives"};
    }
    if (m_loc.section == Section::Music && !m_loc.music.isEmpty()) {
        parts << musicViewName(m_loc.music);
        targets << Location{Section::Music, {}, {}, m_loc.music};
        if (!m_loc.group.isEmpty()) {
            parts << musicIndex().groupName(musicField(m_loc.music), m_loc.group.mid(2));
            targets << Location{Section::Music, {}, {}, m_loc.music, m_loc.group};
        }
        if (!m_loc.album.isEmpty()) {
            parts << musicIndex().groupName(MusicIndex::Album, m_loc.album.mid(2));
            targets << m_loc;
        }
    }
    if (m_loc.section == Section::Network && !m_loc.path.isEmpty()) {
        const QString &p = m_loc.path;
        if (p.startsWith("rss:") && library().podcasts().contains(p.mid(4))) {
            parts << tr("Podcasts");
            targets << Location{Section::Network, "podcasts"};
        }
        QString name = p == "radio" ? tr("Radio") : p == "podcasts" ? tr("Podcasts") : library().streamName(p.mid(4));
        if (name.isEmpty())
            name = NetFeeds::instance().feed(p).title;
        if (name.isEmpty())
            name = QUrl(p.mid(4)).host();
        parts << name;
        targets << m_loc;
    } else if (!m_loc.playlist.isEmpty()) {
        parts << m_loc.playlist;
        targets << m_loc;
    } else if (!m_loc.path.isEmpty()) {
        QString root;
        QString rootName;
        if (m_loc.section == Section::Videos && m_loc.videos == "drives") {
            for (const MountedDrive &d : Drives::mountedDrives()) {
                if (m_loc.path == d.path || m_loc.path.startsWith(d.path + "/")) {
                    root = d.path;
                    rootName = d.name;
                    break;
                }
            }
        } else {
            for (const QString &r : roots())
                if (m_loc.path == r || m_loc.path.startsWith(r + "/"))
                    root = r;
        }
        if (root.isEmpty()) {
            parts << QFileInfo(m_loc.path).fileName();
            targets << m_loc;
        } else {
            QString acc = root;
            if (m_loc.section == Section::Videos && m_loc.videos == "drives") {
                parts << (rootName.isEmpty() ? QFileInfo(root).fileName() : rootName);
                targets << Location{Section::Videos, root, {}, {}, {}, {}, "drives"};
            } else if (roots().size() > 1) {
                parts << QFileInfo(root).fileName();
                targets << Location{m_loc.section, root, {}, m_loc.music, {}, {}, m_loc.videos};
            }
            const QString rel = m_loc.path.mid(root.size());
            for (const QString &seg : rel.split('/', Qt::SkipEmptyParts)) {
                acc += "/" + seg;
                parts << seg;
                targets << Location{m_loc.section, acc, {}, m_loc.music, {}, {}, m_loc.videos};
            }
        }
    }

    if (m_title)
        m_title->setText(parts.last());

    m_crumbTargets.clear();
    while (QLayoutItem *item = m_crumbs->takeAt(0)) {
        delete item->widget();
        delete item;
    }
    if (m_mode != Full)
        return;
    for (int i = 0; i < parts.size(); ++i) {
        const bool last = i == parts.size() - 1;
        auto *crumb = new QLabel(parts[i]);
        crumb->setProperty("fullText", parts[i]); // fitCrumbs() elides from this
        crumb->setProperty("role", last ? "crumbCurrent" : "crumb");
        if (!last) {
            crumb->setCursor(Qt::PointingHandCursor);
            crumb->setProperty("crumbIndex", i);
            crumb->installEventFilter(this);
            m_crumbTargets.insert(crumb, targets[i]);
        }
        m_crumbs->addWidget(crumb);
        if (!last) {
            auto *caret = new QLabel;
            caret->setPixmap(theme().pixmap("caret-right", theme().pal().textMuted, 16, devicePixelRatioF()));
            m_crumbs->addWidget(caret);
        }
    }
    m_crumbs->addStretch(); // crumbs pack left
    QTimer::singleShot(0, this, &LibraryView::fitCrumbs); // after the styles give the labels their fonts
}

void LibraryView::fitCrumbs()
{
    if (!m_crumbHost || !m_crumbs || m_mode != Full)
        return;
    // The header gives way in this order, so the breadcrumb always has room:
    // the item count, the artist-image choice, then a narrower search field.
    const int w = width();
    const bool home = m_home && m_loc.section == Section::Home;
    if (m_count)
        m_count->setVisible(w >= 860 && !home);
    if (m_artistArt)
        m_artistArt->setVisible(m_wantArtistArt && w >= 860);
    if (m_search) {
        m_search->setMinimumWidth(160);
        m_search->setVisible(w >= 680);
    }
    const int avail = m_crumbHost->width();
    if (avail <= 0)
        return;

    QList<QLabel *> texts;
    int carets = 0;
    for (int i = 0; i < m_crumbs->count(); ++i) {
        auto *l = qobject_cast<QLabel *>(m_crumbs->itemAt(i)->widget());
        if (!l)
            continue;
        if (l->pixmap().isNull() && !l->property("fullText").toString().isEmpty())
            texts << l;
        else if (!l->pixmap().isNull())
            ++carets;
    }
    if (texts.isEmpty())
        return;

    auto full = [](QLabel *l) { return l->property("fullText").toString(); };
    auto widthOf = [&](QLabel *l) { return l->fontMetrics().horizontalAdvance(full(l)); };
    auto elide = [&](QLabel *l, int room) {
        l->setText(l->fontMetrics().elidedText(full(l), Qt::ElideRight, qMax(1, room)));
    };

    // The crumb you are on keeps its words; the ones to its left give way first.
    const int budget = avail - (carets * (17 + m_crumbs->spacing()) + int(texts.size()) * m_crumbs->spacing());
    if (budget <= 0) {
        for (QLabel *l : texts)
            elide(l, 12);
        return;
    }
    QLabel *current = texts.last();
    for (QLabel *l : texts)
        l->setText(full(l));
    if (texts.size() == 1) {
        if (widthOf(current) > budget)
            elide(current, budget);
        return;
    }
    // Prefer squeezing only the crumb you are on: "Music › Artists" is worth
    // keeping whole even when the artist's name is long.
    int others = 0;
    for (int i = 0; i < texts.size() - 1; ++i)
        others += widthOf(texts.at(i));
    int room = budget - others;
    if (room < 60) {
        // Deep in a folder: the older crumbs give way as well.
        for (int i = 0; i < texts.size() - 1; ++i) {
            QLabel *l = texts.at(i);
            const int share = qMax(20, budget / (int(texts.size()) * 2));
            if (widthOf(l) <= share)
                continue;
            elide(l, share);
        }
        room = budget;
        for (int i = 0; i < texts.size() - 1; ++i)
            room -= texts.at(i)->fontMetrics().horizontalAdvance(texts.at(i)->text());
    }
    if (widthOf(current) > room)
        elide(current, qMax(40, room));
}

void LibraryView::updateQueueCount()
{
    const int n = int(m_queue.size());
    QString text = itemCount(n);
    qint64 total = 0;
    bool known = n > 0;
    for (const QString &loc : m_queue) {
        const qint64 ms = Durations::instance().duration(loc);
        if (ms < 0)
            known = false; // still being read; ready() updates this
        else
            total += ms;
    }
    if (known && total > 0) {
        const qint64 mins = (total + 30000) / 60000;
        const QString len = total < 60000 ? tr("%1s").arg(total / 1000)
                            : mins < 60   ? tr("%1m").arg(mins)
                                          : tr("%1h %2m").arg(mins / 60).arg(mins % 60);
        text += QString(" · ") + len;
    }
    m_count->setText(text);
}

// Drops on the queue: files from the library or a file manager go in where
// they're dropped; queue rows dragged within it move.
bool LibraryView::queueDragEvent(QEvent *event)
{
    auto rowAt = [this](const QPoint &pos, int *lineY) {
        const QModelIndex idx = m_view->indexAt(pos);
        int row = m_proxy->rowCount();
        int y = 0;
        if (idx.isValid()) {
            QRect r = m_view->visualRect(idx);
            r.setTop(r.top() + m_delegate->queueHeaderHeight(idx)); // past any section titles
            const bool below = pos.y() > r.center().y();
            row = idx.row() + (below ? 1 : 0);
            y = below ? r.bottom() + 1 : r.top();
        } else if (row > 0) {
            y = m_view->visualRect(m_proxy->index(row - 1, 0)).bottom() + 1;
        }
        if (lineY)
            *lineY = y;
        // Position in the queue: the order of the row the drop lands before.
        return row < m_proxy->rowCount() ? m_proxy->index(row, 0).data(OrderRole).toInt() : int(m_queue.size());
    };
    switch (event->type()) {
    case QEvent::DragEnter:
    case QEvent::DragMove: {
        auto *e = static_cast<QDragMoveEvent *>(event);
        if (!e->mimeData()->hasUrls()) {
            e->ignore();
            return true;
        }
        int y = 0;
        rowAt(e->position().toPoint(), &y);
        m_dropLine->setStyleSheet(QString("background: %1; border-radius: 1px;").arg(theme().accent().name()));
        m_dropLine->setGeometry(6, qMax(0, y - 1), m_view->viewport()->width() - 12, 2);
        m_dropLine->show();
        m_dropLine->raise();
        e->setDropAction(Qt::CopyAction); // never Move: the view would delete the dragged rows itself
        e->accept();
        return true;
    }
    case QEvent::DragLeave:
        m_dropLine->hide();
        return true;
    case QEvent::Drop: {
        auto *e = static_cast<QDropEvent *>(event);
        m_dropLine->hide();
        const int at = rowAt(e->position().toPoint(), nullptr);
        if (e->source() == m_view && e->mimeData()->hasFormat(kQueueRowsMime)) {
            QList<int> rows;
            for (const QString &r : QString::fromUtf8(e->mimeData()->data(kQueueRowsMime)).split(',', Qt::SkipEmptyParts))
                rows << r.toInt();
            if (!rows.isEmpty())
                emit queueMoveRequested(rows, at);
        } else {
            QStringList items;
            for (const QUrl &u : e->mimeData()->urls())
                items << (u.isLocalFile() ? u.toLocalFile() : u.toString());
            if (!items.isEmpty())
                emit queueInsertRequested(items, at);
        }
        e->setDropAction(Qt::CopyAction); // never Move: the view would delete the dragged rows itself
        e->accept();
        return true;
    }
    default:
        return false;
    }
}

// The play and ⋯ buttons on album/artist/genre/playlist tiles. Presses on them
// are kept from the list, so they don't select, open or start a drag.
bool LibraryView::tileButtonEvent(QEvent *event)
{
    switch (event->type()) {
    case QEvent::MouseMove: {
        const QPoint pos = static_cast<QMouseEvent *>(event)->position().toPoint();
        const QModelIndex idx = m_view->indexAt(pos);
        const auto before = m_delegate->tileButtonAt(m_view->visualRect(idx), idx, m_delegate->mouse);
        m_delegate->mouse = pos;
        if (m_delegate->tileButtonAt(m_view->visualRect(idx), idx, pos) != before && idx.isValid())
            m_view->viewport()->update(m_view->visualRect(idx));
        return false;
    }
    case QEvent::Leave:
        m_delegate->mouse = {-1, -1};
        return false;
    case QEvent::MouseButtonPress:
    case QEvent::MouseButtonDblClick: {
        auto *me = static_cast<QMouseEvent *>(event);
        if (me->button() != Qt::LeftButton)
            return false;
        const QPoint pos = me->position().toPoint();
        const QModelIndex idx = m_view->indexAt(pos);
        const QRect rect = m_view->visualRect(idx);
        const auto b = idx.isValid() ? m_delegate->tileButtonAt(rect, idx, pos) : EntryDelegate::NoButton;
        if (b == EntryDelegate::NoButton)
            return false;
        m_eatRelease = true;
        if (event->type() == QEvent::MouseButtonDblClick)
            return true; // the first press already acted
        const QPersistentModelIndex target(idx);
        if (b == EntryDelegate::PlayButton) {
            const QStringList files = filesFor(idx);
            if (!files.isEmpty())
                emit enqueueAndPlayRequested(files);
        } else {
            // The menu opens under the button, after this press is done.
            const QRectF r = m_delegate->tileButtonRect(rect, EntryDelegate::MoreButton);
            m_menuAt = m_view->viewport()->mapToGlobal(QPoint(int(r.left()), int(r.bottom()) + 4));
            QMetaObject::invokeMethod(this, [this, target, pos] {
                if (target.isValid())
                    showContextMenu(pos);
                m_menuAt = {};
            }, Qt::QueuedConnection);
        }
        return true;
    }
    case QEvent::MouseButtonRelease:
        if (m_eatRelease) {
            m_eatRelease = false;
            return true;
        }
        return false;
    default:
        return false;
    }
}

bool LibraryView::eventFilter(QObject *obj, QEvent *event)
{
    if (m_dropLine && obj == m_view->viewport() &&
        (event->type() == QEvent::DragEnter || event->type() == QEvent::DragMove ||
         event->type() == QEvent::DragLeave || event->type() == QEvent::Drop))
        return queueDragEvent(event);
    if (obj == m_view->viewport() && m_delegate->musicQueue.on &&
        (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::MouseButtonDblClick ||
         event->type() == QEvent::MouseButtonRelease)) {
        // The section titles above queue rows aren't part of the rows: a
        // click on Recently Played folds it, the others do nothing.
        const QPoint pos = static_cast<QMouseEvent *>(event)->position().toPoint();
        const QModelIndex idx = m_view->indexAt(pos);
        if (idx.isValid() && pos.y() < m_view->visualRect(idx).top() + m_delegate->queueHeaderHeight(idx)) {
            if (event->type() == QEvent::MouseButtonPress && static_cast<QMouseEvent *>(event)->button() == Qt::LeftButton &&
                m_delegate->onRecentTitle(m_view->visualRect(idx), idx, pos)) {
                prefs().set("ui/queueRecentFolded", !prefs().flag("ui/queueRecentFolded")); // reloads
            }
            return true;
        }
    }
    if (obj == m_view->viewport() && tileButtonEvent(event))
        return true;
    if (event->type() == QEvent::MouseButtonRelease) {
        if (auto *label = qobject_cast<QLabel *>(obj); label && m_crumbTargets.contains(label)) {
            const Location target = m_crumbTargets.value(label);
            QMetaObject::invokeMethod(this, [this, target] { navigate(target); }, Qt::QueuedConnection);
            return true;
        }
    }
    if (obj == m_view && event->type() == QEvent::ShortcutOverride) {
        auto *ke = static_cast<QKeyEvent *>(event);
        if (ke->key() == Qt::Key_Escape && m_albumSpacer) {
            ke->accept();
            return true;
        }
    }
    if (obj == m_view && event->type() == QEvent::KeyPress) {
        auto *ke = static_cast<QKeyEvent *>(event);
        if (ke->key() == Qt::Key_Escape && m_albumSpacer) {
            closeAlbumPanel();
            return true;
        }
        if (ke->key() == Qt::Key_Backspace) {
            m_backBtn->click();
            return true;
        }
        if (ke->key() == Qt::Key_Delete && ke->modifiers() == Qt::NoModifier &&
            m_loc.section == Section::Videos && m_loc.videos != "drives") {
            const QModelIndexList sel = selectedRows();
            if (!sel.isEmpty()) {
                QStringList paths;
                for (const QModelIndex &i : sel) {
                    const auto k = EntryKind(i.data(KindRole).toInt());
                    if (k == EntryKind::Folder || k == EntryKind::Video)
                        paths << i.data(PathRole).toString();
                }
                if (!paths.isEmpty()) {
                    const QString label = paths.size() == 1 ? sel.first().data(Qt::DisplayRole).toString() : QString();
                    if (m_loc.path.isEmpty())
                        removeVideoFoldersFromLibrary(paths, label);
                    else
                        removeVideosFromLibrary(paths, label);
                    return true;
                }
            }
        }
        if ((ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) && ke->modifiers() == Qt::NoModifier) {
            const QModelIndexList sel = selectedRows();
            if (sel.size() > 1 && m_loc.section != Section::Queue)
                playSelection(true);
            else if (m_view->currentIndex().isValid())
                activate(m_view->currentIndex());
            return true;
        }
    }
    if (obj == m_view && event->type() == QEvent::Resize && !m_gridUpdatePending) {
        m_gridUpdatePending = true;
        QMetaObject::invokeMethod(this, [this] {
            m_gridUpdatePending = false;
            updateGrid();
        }, Qt::QueuedConnection);
    }
    return QWidget::eventFilter(obj, event);
}

void LibraryView::showEvent(QShowEvent *e)
{
    QWidget::showEvent(e);
    if (m_dirtyReload) {
        const QString filter = m_search->text();
        reload();
        if (!filter.isEmpty())
            m_proxy->setFilterFixedString(filter);
    }
}

void LibraryView::resizeEvent(QResizeEvent *e)
{
    QWidget::resizeEvent(e);
    fitCrumbs();
}

int LibraryView::viewMode() const
{
    return m_delegate->grid ? 0 : m_delegate->columns.isEmpty() ? 1 : 2;
}

void LibraryView::setViewMode(int mode)
{
    applyViewMode(mode);
}

void LibraryView::applyViewMode(int mode, bool remember)
{
    if (m_mode != Full)
        mode = qMin(mode, 1);
    if (remember) {
        m_viewForSection[int(m_loc.section)] = mode;
        if (m_mode == Full) {
            QStringList pairs;
            for (auto it = m_viewForSection.begin(); it != m_viewForSection.end(); ++it)
                pairs << QString("%1:%2").arg(it.key()).arg(it.value());
            pairs.sort();
            prefs().set("ui/viewModes", pairs.join(','));
        }
    }
    m_delegate->columns = mode == 2 ? detailColumns() : QList<Column>();
    if (m_detailsHeader)
        m_detailsHeader->setVisible(mode == 2);
    setGridView(mode == 0, false);
    // The button shows what a click switches to.
    const int nextMode = m_mode == Full ? (mode + 1) % 3 : (mode == 0 ? 1 : 0);
    m_viewBtn->setIconName(nextMode == 0 ? "grid" : nextMode == 1 ? "listview" : "details");
    m_viewBtn->setToolTip(nextMode == 0 ? tr("Show as grid") : nextMode == 1 ? tr("Show as list") : tr("Show details"));
}

// Which columns the details view shows for what's listed here.
QList<Column> LibraryView::detailColumns() const
{
    if (m_loc.section == Section::Music && !m_loc.music.isEmpty() && m_loc.music != "folders") {
        const bool tracks = m_loc.music == "songs" || !m_loc.album.isEmpty() ||
                            (!m_loc.group.isEmpty() && m_loc.music != "artists");
        if (tracks)
            return {Column::Name, Column::Artist, Column::Album, Column::Year, Column::Duration};
        if (m_loc.music == "albums" || (m_loc.music == "artists" && !m_loc.group.isEmpty()))
            return {Column::Name, Column::Artist, Column::Year, Column::Songs};
        return {Column::Name, Column::Songs};
    }
    if (m_loc.section == Section::Network)
        return {Column::Name, Column::Detail, Column::Duration, Column::Progress};
    if (m_loc.section == Section::Playlists && m_loc.playlist.isEmpty())
        return {Column::Name};
    return {Column::Name, Column::Duration, Column::Size, Column::Modified, Column::Progress};
}

void LibraryView::setSort(int key, bool desc)
{
    m_sortKey = key;
    m_sortDesc = desc;
    saveSort();
    applySort();
    if (m_mode == QueueTab && isMusicQueue() != m_delegate->musicQueue.on)
        reload(); // sorted, the queue loses its sections (and gets them back)
}

void LibraryView::setGridView(bool grid, bool remember)
{
    if (!grid)
        closeAlbumPanel();
    m_delegate->grid = grid;
    if (remember)
        m_viewForSection[int(m_loc.section)] = grid ? 0 : 1;
    if (grid) {
        m_view->setViewMode(QListView::IconMode);
        m_view->setFlow(QListView::LeftToRight);
        m_view->setWrapping(true);
        m_view->setResizeMode(QListView::Adjust);
        m_view->setMovement(QListView::Static);
        m_view->setSpacing(0);
    } else {
        m_view->setViewMode(QListView::ListMode);
        m_view->setFlow(QListView::TopToBottom);
        m_view->setWrapping(false);
        m_view->setGridSize(QSize());
        m_view->setSpacing(0);
    }
    updateGrid();
}

void LibraryView::updateGrid()
{
    if (!m_view->isVisible())
        return;
    m_empty->setGeometry(m_view->rect().adjusted(20, 0, -20, -m_view->height() / 4));
    if (!m_delegate->grid) {
        m_view->doItemsLayout();
        return;
    }
    // Music shows album art, which is square: smaller, square tiles.
    const bool square = m_loc.section == Section::Music;
    static const int minWidths[] = {200, 280, 380};
    static const int squareWidths[] = {150, 190, 250};
    const int size = qBound(0, prefs().integer("ui/thumbSize"), 2);
    const int minW = square ? squareWidths[size] : minWidths[size];
    const int gap = 20;
    // Before m_view's first layout pass (e.g. transitioning from Home), its viewport
    // still reports Qt's default ~100 px width; fall back to LibraryView's width to
    // avoid flashing tiny tiles until the queued Resize event refines it.
    const int vpW = m_view->viewport()->width();
    const QMargins m = layout() ? layout()->contentsMargins() : QMargins();
    const int fallbackW = width() - m.left() - m.right();
    const int viewW = (vpW <= 120 && fallbackW > vpW) ? fallbackW : vpW;
    // Each cell includes a gap on its right; the last column's gap is the right margin.
    const int avail = viewW - m_view->verticalScrollBar()->sizeHint().width() - 4;
    const int cols = qMax(1, avail / (minW + gap));
    const int tileW = avail / cols;
    const int thumbH = square ? tileW - gap : int((tileW - gap) * 9.0 / 16.0);
    const QSize tile(tileW, thumbH + (square ? 64 : 50));
    m_delegate->square = square;
    if (m_albumSpacer) {
        m_delegate->tileSize = tile;
        m_view->setGridSize(QSize());
        if (gridColumns() * tile.width() != m_albumWidth) // the window changed: lay the songs out again
            QMetaObject::invokeMethod(this, [this] {
                if (!m_openAlbum.isEmpty())
                    openAlbumPanel(m_openAlbum);
            }, Qt::QueuedConnection);
    } else if (m_delegate->tileSize != tile || m_view->gridSize() != tile) {
        m_delegate->tileSize = tile;
        m_view->setGridSize(tile);
    }
    m_view->doItemsLayout();
}

int LibraryView::gridColumns() const
{
    const int avail = m_view->viewport()->width() - m_view->verticalScrollBar()->sizeHint().width() - 4;
    return qMax(1, avail / qMax(1, m_delegate->tileSize.width()));
}

void LibraryView::applySort()
{
    if (m_albumSpacer)
        closeAlbumPanel();
    auto *proxy = static_cast<EntryProxy *>(m_proxy);
    proxy->key = m_sortKey;
    proxy->prepareSortKeys(m_model);
    m_proxy->sort(-1);
    m_proxy->sort(0, m_sortDesc ? Qt::DescendingOrder : Qt::AscendingOrder);
    if (m_detailsHeader) {
        static const QHash<int, Column> columnFor = {
            {SortName, Column::Name},         {SortArtist, Column::Artist},  {SortAlbum, Column::Album},
            {SortYear, Column::Year},         {SortDuration, Column::Duration}, {SortSize, Column::Size},
            {SortDate, Column::Modified},     {SortProgress, Column::Progress}};
        const bool music = m_loc.section == Section::Music && !m_loc.music.isEmpty() && m_loc.music != "folders";
        m_detailsHeader->hasSort = columnFor.contains(m_sortKey) || (music && m_sortKey == SortDefault);
        m_detailsHeader->sorted = columnFor.value(m_sortKey, Column::Name);
        m_detailsHeader->sortedDesc = m_sortDesc;
        m_detailsHeader->update();
    }
}

void LibraryView::loadSort()
{
    const QString ctx = sortContext(m_loc.section, m_loc.music, !m_loc.group.isEmpty(), !m_loc.album.isEmpty());
    if (ctx == "music/artists/group") {
        // An artist's albums go by year; the Sort menu picks the direction.
        m_sortKey = SortYear;
        m_sortDesc = prefs().get("music/albumYearDesc").toBool();
        return;
    }
    const QVariant saved = prefs().get("sort/" + ctx);
    const QStringList parts = saved.toString().split(',');
    m_sortKey = parts.value(0).toInt();
    m_sortDesc = parts.value(1) == "1";
}

void LibraryView::saveSort()
{
    const QString ctx = sortContext(m_loc.section, m_loc.music, !m_loc.group.isEmpty(), !m_loc.album.isEmpty());
    const QString value = QString("%1,%2").arg(m_sortKey).arg(m_sortDesc ? 1 : 0);
    prefs().set("sort/" + ctx, value); // every list keeps its order between runs
}

void LibraryView::showSortMenu()
{
    QMenu menu(this);
    const QPoint at = m_sortBtn->mapToGlobal(QPoint(0, m_sortBtn->height() + 4));
    const bool music = m_loc.section == Section::Music && !m_loc.music.isEmpty() && m_loc.music != "folders";
    const bool inGroup = !m_loc.group.isEmpty();

    // Artists, and an artist's albums: two segments, who counts as the artist
    // and which way album years run.
    if (music && m_loc.music == "artists" && m_loc.album.isEmpty()) {
        menu.addSection(tr("Group by"));
        const bool albumArtist = prefs().get("music/artistMode").toString() == "albumartist";
        auto *mode = new QActionGroup(&menu);
        for (bool aa : {false, true}) {
            QAction *a = menu.addAction(aa ? tr("Album Artist") : tr("Artist"), this, [this, aa] {
                if (!m_loc.group.isEmpty()) // that artist may not exist the other way
                    navigate({Section::Music, {}, {}, "artists"});
                prefs().set("music/artistMode", aa ? "albumartist" : "artist"); // reloads
            });
            a->setCheckable(true);
            a->setChecked(aa == albumArtist);
            mode->addAction(a);
        }
        menu.addSection(tr("Album Year"));
        const bool desc = prefs().get("music/albumYearDesc").toBool();
        auto *order = new QActionGroup(&menu);
        for (bool d : {false, true}) {
            QAction *a = menu.addAction(d ? tr("Descending") : tr("Ascending"), this, [this, d] {
                prefs().set("music/albumYearDesc", d);
                if (!m_loc.group.isEmpty()) {
                    loadSort();
                    applySort();
                }
            });
            a->setCheckable(true);
            a->setChecked(d == desc);
            order->addAction(a);
        }
        menu.exec(at);
        return;
    }

    if (!music) {
        // Videos and other lists: one choice, order included (as in the video).
        struct Choice {
            QString label;
            int key;
            bool desc;
        };
        QList<Choice> choices = {{tr("Default Order"), SortDefault, false}};
        const bool media = m_loc.section != Section::Playlists || !m_loc.playlist.isEmpty();
        if (media && m_loc.section != Section::Network)
            choices << Choice{tr("Unwatched First"), SortUnwatched, false} << Choice{tr("Watched First"), SortWatched, false};
        if (media)
            choices << Choice{tr("Newest First"), SortDate, true} << Choice{tr("Oldest First"), SortDate, false};
        choices << Choice{tr("Title A–Z"), SortName, false} << Choice{tr("Title Z–A"), SortName, true};
        if (media && m_loc.section != Section::Network)
            choices << Choice{tr("Largest First"), SortSize, true} << Choice{tr("Longest First"), SortDuration, true};
        auto *group = new QActionGroup(&menu);
        for (const Choice &c : choices) {
            QAction *a = menu.addAction(c.label, this, [this, c] { setSort(c.key, c.desc); });
            a->setCheckable(true);
            a->setChecked(c.key == m_sortKey && (c.key == SortDefault || c.key == SortUnwatched ||
                                                 c.key == SortWatched || c.desc == m_sortDesc));
            group->addAction(a);
        }
        menu.exec(at);
        return;
    }

    QList<QPair<QString, int>> keys;
    if (m_loc.music == "songs") {
        keys = {{tr("Title"), SortDefault}, {tr("Artist"), SortArtist}, {tr("Album"), SortAlbum},
                {tr("Year"), SortYear}, {tr("Length"), SortDuration}, {tr("Date modified"), SortDate}};
    } else if (inGroup) {
        keys = {{m_loc.music == "genres" ? tr("Album order") : tr("Track order"), SortDefault}, {tr("Title"), SortName}};
        if (m_loc.music == "genres")
            keys << qMakePair(tr("Album"), int(SortAlbum)) << qMakePair(tr("Artist"), int(SortArtist))
                 << qMakePair(tr("Year"), int(SortYear));
    } else if (m_loc.music == "albums") {
        keys = {{tr("Name"), SortDefault}, {tr("Album artist"), SortArtist}, {tr("Year"), SortYear}};
    } else {
        keys = {{tr("Name"), SortDefault}};
    }

    auto *group = new QActionGroup(&menu);
    for (const auto &k : keys) {
        QAction *a = menu.addAction(k.first, this, [this, key = k.second] {
            m_sortKey = key;
            saveSort();
            applySort();
        });
        a->setCheckable(true);
        a->setChecked(k.second == m_sortKey);
        group->addAction(a);
    }
    menu.addSeparator();
    auto *order = new QActionGroup(&menu);
    for (bool d : {false, true}) {
        const QString label = m_sortKey == SortYear ? (d ? tr("Newest first") : tr("Oldest first"))
                                                    : (d ? tr("Descending") : tr("Ascending"));
        QAction *a = menu.addAction(label, this, [this, d] {
            m_sortDesc = d;
            saveSort();
            applySort();
        });
        a->setCheckable(true);
        a->setChecked(m_sortDesc == d);
        order->addAction(a);
    }
    menu.exec(at);
}

// ⋯ → Add Files: into the open playlist, or copied into the open folder.
void LibraryView::addFilesHere()
{
    if (m_loc.section == Section::Playlists && !m_loc.playlist.isEmpty()) {
        const QStringList files = FileDialogs::openFiles(this, tr("Add to playlist"), QDir::homePath(),
                                                         tr("Media files (*.mp4 *.mkv *.avi *.mov *.webm *.mp3 *.flac *.ogg *.opus *.m4a *.wav);;All files (*)"));
        if (!files.isEmpty())
            library().addToPlaylist(m_loc.playlist, files);
        return;
    }
    const QString dir = m_loc.path;
    if (dir.isEmpty())
        return;
    const QStringList files = FileDialogs::openFiles(this, tr("Copy into “%1”").arg(QFileInfo(dir).fileName()),
                                                     QDir::homePath(), tr("All files (*)"));
    if (files.isEmpty())
        return;
    // Copies in the background (videos can be big); names already there are kept.
    m_count->setText(tr("Copying %1…").arg(files.size() == 1 ? QFileInfo(files.first()).fileName()
                                                             : tr("%1 files").arg(files.size())));
    QPointer<LibraryView> self(this);
    QThreadPool::globalInstance()->start([files, dir, self] {
        int copied = 0, skipped = 0;
        for (const QString &f : files) {
            const QString target = dir + "/" + QFileInfo(f).fileName();
            if (QFileInfo::exists(target) || !QFile::copy(f, target))
                ++skipped;
            else
                ++copied;
        }
        QMetaObject::invokeMethod(qApp, [self, copied, skipped] {
            if (!self)
                return;
            self->reload();
            QString text = copied == 1 ? tr("Copied 1 file") : tr("Copied %1 files").arg(copied);
            if (skipped)
                text += tr(" · %1 skipped (already there or unreadable)").arg(skipped);
            self->m_count->setText(text);
        }, Qt::QueuedConnection);
    });
}

// ⋯ → Resync: thumbnails, tags and online lists fetched again.
void LibraryView::resync()
{
    if (m_loc.section == Section::Music)
        musicIndex().rescan();
    if (m_loc.section == Section::Network && !networkFeedKey().isEmpty())
        NetFeeds::instance().refresh(networkFeedKey());
    for (int i = 0; i < m_model->rowCount(); ++i) {
        const QString path = m_model->item(i)->data(PathRole).toString();
        if (path.startsWith('/'))
            Thumbnailer::instance().forget(path);
    }
    reload();
}

void LibraryView::showMoreMenu()
{
    const QColor accent = theme().accent();
    QMenu menu(this);
    const QStringList items = currentPlayable();
    QAction *play = menu.addAction(theme().icon("play", accent), tr("Play all"), this,
                                   [this, items] { emit playRequested(items, 0); });
    play->setEnabled(!items.isEmpty() && m_loc.section != Section::Queue);
    QAction *shuffle = menu.addAction(theme().icon("shuffle", accent), tr("Shuffle all"), this, [this, items] {
        QStringList shuffled = items;
        std::shuffle(shuffled.begin(), shuffled.end(), std::mt19937(std::random_device{}()));
        emit playRequested(shuffled, 0);
    });
    shuffle->setEnabled(!items.isEmpty() && m_loc.section != Section::Queue);
    QAction *enqueue = menu.addAction(theme().icon("plus", accent), tr("Add all to queue"), this,
                                      [this, items] { emit enqueueRequested(items); });
    enqueue->setEnabled(!items.isEmpty() && m_loc.section != Section::Queue);
    menu.addSeparator();
    if (m_loc.section == Section::Queue) {
        menu.addAction(theme().icon("playlist", accent), tr("Save queue as playlist…"), this, [this] {
            bool ok = false;
            const QString name = QInputDialog::getText(this, tr("Save queue"), tr("Playlist name:"),
                                                       QLineEdit::Normal, tr("Queue"), &ok);
            if (ok)
                library().addToPlaylist(library().createPlaylist(name), m_queue);
        });
        menu.addAction(theme().icon("trash", accent), tr("Clear queue"), this, &LibraryView::queueClearRequested);
    }
    if (m_loc.section == Section::Recent)
        menu.addAction(theme().icon("trash", accent), tr("Clear history"), this, [] { library().clearRecent(); });

    const bool folder = (m_loc.section == Section::Videos || m_loc.section == Section::Music) && !m_loc.path.isEmpty();
    const bool playlist = m_loc.section == Section::Playlists && !m_loc.playlist.isEmpty();
    const bool music = m_loc.section == Section::Music && !m_loc.music.isEmpty() && m_loc.music != "folders";
    // Adding: files into this folder or playlist, a folder to the library.
    if (folder || playlist)
        menu.addAction(theme().icon("open-media", accent), folder ? tr("Add Files to This Folder…") : tr("Add Files…"),
                       this, &LibraryView::addFilesHere);
    if (playlist)
        menu.addAction(theme().icon("folder-plus", accent), tr("Add Folder…"), this, [this] {
            const QString dir = FileDialogs::existingDirectory(this, tr("Add folder to playlist"));
            if (!dir.isEmpty())
                library().addToPlaylist(m_loc.playlist, library().mediaInFolder(dir));
        });
    else if (m_loc.section == Section::Videos || m_loc.section == Section::Music || m_loc.section == Section::Home)
        menu.addAction(theme().icon("folder-plus", accent), tr("Add Library Folder…"), this, &LibraryView::addFolderRequested);
    if (m_loc.section == Section::Network)
        menu.addAction(theme().icon("globe", accent), tr("Open Network Stream…"), this, &LibraryView::openNetworkRequested);
    if (m_loc.section == Section::Network && m_loc.path.startsWith("rss:")) {
        const QString url = m_loc.path.mid(4);
        if (library().podcasts().contains(url))
            menu.addAction(theme().icon("trash", accent), tr("Unsubscribe"), this, [this, url] {
                library().removePodcast(url);
                library().unpin("podcast", url);
                navigate({Section::Network, "podcasts"});
            });
        else
            menu.addAction(theme().icon("plus", accent), tr("Subscribe"), this, [url] {
                const NetFeeds::Feed f = NetFeeds::instance().feed("rss:" + url);
                library().addPodcast(url, f.title);
                library().setStreamInfo(url, f.title, f.image);
            });
    }

    // The folder's own box art, subtitle and audio settings (shows, mostly).
    if (folder && m_loc.section == Section::Videos) {
        menu.addSeparator();
        const QString dir = m_loc.path;
        menu.addAction(theme().icon("save-down", accent), tr("Choose Box Art…"), this,
                       [this, dir] { (new FolderArtOverlay(dir, window()))->open(); });
        menu.addAction(theme().icon("subtitles", accent), tr("Edit Subtitle Tracks…"), this,
                       [this, dir] { (new FolderTracksOverlay(dir, true, window()))->open(); });
        menu.addAction(theme().icon("audio", accent), tr("Edit Audio Tracks…"), this,
                       [this, dir] { (new FolderTracksOverlay(dir, false, window()))->open(); });
    }

    menu.addSeparator();
    // Favorite toggle for the current artist or album page.
    if (m_loc.section == Section::Music && m_loc.music == "artists" && !m_loc.group.isEmpty() && m_loc.album.isEmpty()) {
        const QString key = m_loc.group.mid(2);
        const QString name = musicIndex().groupName(musicField("artists"), key);
        const bool on = library().isFavorite(QStringLiteral("artist"), key);
        QString art = musicIndex().firstTrackPathIn(musicField("artists"), key);
        menu.addAction(theme().icon(on ? "star-fill" : "star", accent),
                       on ? tr("Remove from Favorites") : tr("Add to Favorites"), this, [key, name, art, on] {
                           if (on)
                               library().removeFavorite(QStringLiteral("artist"), key);
                           else
                               library().addFavorite({QStringLiteral("artist"), key, name, {}, art});
                       });
    } else if (m_loc.section == Section::Music &&
               ((m_loc.music == "albums" && !m_loc.group.isEmpty()) ||
                (m_loc.music == "artists" && !m_loc.album.isEmpty()))) {
        const QString key = !m_loc.album.isEmpty() ? m_loc.album.mid(2) : m_loc.group.mid(2);
        const QString name = musicIndex().groupName(MusicIndex::Album, key);
        const QString artist = key.section('\n', 1);
        const QString art = musicIndex().firstTrackPathIn(MusicIndex::Album, key);
        const bool on = library().isFavorite(QStringLiteral("album"), key);
        menu.addAction(theme().icon(on ? "star-fill" : "star", accent),
                       on ? tr("Remove from Favorites") : tr("Add to Favorites"), this, [key, name, artist, art, on] {
                           if (on)
                               library().removeFavorite(QStringLiteral("album"), key);
                           else
                               library().addFavorite({QStringLiteral("album"), key, name, artist, art});
                       });
    }
    const Library::Pin here = pinForHere();
    if (!here.kind.isEmpty()) {
        if (library().isPinned(here.kind, here.target))
            menu.addAction(theme().icon("pin", accent), tr("Unpin from Sidebar"), this,
                           [here] { library().unpin(here.kind, here.target); });
        else
            menu.addAction(theme().icon("pin", accent), tr("Pin to Sidebar"), this, [here] { library().pin(here); });
    }
    if (folder && m_loc.section == Section::Videos && m_loc.videos != "drives") {
        const QString cleanHere = QDir::cleanPath(m_loc.path);
        bool isRoot = false;
        for (const QString &r : prefs().list("library/videoFolders")) {
            if (!r.isEmpty() && QDir::cleanPath(r) == cleanHere) {
                isRoot = true;
                break;
            }
        }
        if (isRoot) {
            const QString dir = m_loc.path;
            const QString label = QFileInfo(dir).fileName();
            menu.addAction(theme().icon("eye-off", accent), tr("Remove from Library"), this,
                           [this, dir, label] { removeVideoFoldersFromLibrary({dir}, label); });
        }
    }
    menu.addAction(theme().icon("refresh", accent), tr("Resync"), this, &LibraryView::resync)
        ->setToolTip(tr("Look at the files again: new and removed media, thumbnails, tags"));
    if (folder && !music)
        menu.addAction(theme().icon("info", accent), tr("Info…"), this,
                       [this, dir = m_loc.path] { emit infoRequested(dir); });
    if (folder) {
        const QString dir = m_loc.path;
        menu.addAction(theme().icon("external", accent), tr("Open in File Manager"), this,
                       [dir] { QDesktopServices::openUrl(QUrl::fromLocalFile(dir)); });
    }
    menu.exec(m_moreBtn->mapToGlobal(QPoint(0, m_moreBtn->height() + 4)));
}
