// The right-click menus of the library: what a tile or a selection offers, the
// Edit submenu that writes into song files, pins and favorites.

#include "libraryview.h"
#include "disc.h"
#include "drives.h"
#include "libraryroles.h"
#include "albumpanel.h"
#include "musicindex.h"
#include "artistimages.h"
#include "musiceditors.h"
#include "librarydialogs.h"
#include "prefs.h"
#include "theme.h"

#include <QAction>
#include <QDesktopServices>
#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QQueue>
#include <QSortFilterProxyModel>
#include <QStandardItemModel>
#include <QUrl>
#include <random>


bool LibraryView::addEditMenu(QMenu &menu, const QModelIndexList &tiles)
{
    // The albums involved, each with the songs of it that are meant: an album
    // tile's songs; an artist's own songs on each of their albums. The same
    // album through several artists (A, A feat. B, …) counts once.
    const bool artists = m_loc.section == Section::Music && m_loc.music == "artists" && m_loc.group.isEmpty();
    struct Album {
        QString name;
        QStringList songs;
        QSet<QString> seen;
    };
    QList<Album> albums;
    QHash<QString, int> byKey;
    auto add = [&](const QString &key, const QString &name, int year, const QStringList &songs) {
        if (songs.isEmpty())
            return;
        if (!byKey.contains(key)) {
            byKey.insert(key, int(albums.size()));
            albums.append(Album{year ? QString("%1 (%2)").arg(name).arg(year) : name, {}, {}});
        }
        Album &album = albums[byKey.value(key)];
        for (const QString &s : songs) {
            if (!album.seen.contains(s)) {
                album.seen.insert(s);
                album.songs << s;
            }
        }
    };
    for (const QModelIndex &i : tiles) {
        const QString path = i.data(PathRole).toString();
        if (isAlbumTile(i)) {
            add(path.mid(2), i.data(Qt::DisplayRole).toString(), i.data(YearRole).toInt(), tracksFor(path));
        } else if (artists && EntryKind(i.data(KindRole).toInt()) == EntryKind::Group) {
            // Single O(N) pass over MusicIndex instead of O(albums * N).
            const QList<MusicIndex::Track> tracks = musicIndex().tracksIn(musicField(m_loc.music), path.mid(2));
            for (const MusicIndex::Track &t : tracks)
                add(MusicIndex::albumKey(t.album, t.displayAlbumArtist()), t.displayAlbum(), t.year, {t.path});
        } else {
            return false; // something else is selected too
        }
    }
    if (albums.isEmpty())
        return false;

    // An artist tile is edited as its artist, not only as the sum of its albums.
    QString artistKey;
    if (artists && tiles.size() == 1 && EntryKind(tiles.first().data(KindRole).toInt()) == EntryKind::Group)
        artistKey = tiles.first().data(PathRole).toString().mid(2);

    // Both editors write into the files, and say so before they do.
    const QColor accent = theme().accent();
    QMenu *edit = menu.addMenu(theme().icon("edit", accent), tr("Edit"));
    QStringList everything;
    for (const Album &a : albums)
        everything << a.songs;
    auto metadata = [this](const QStringList &songs) { (new AlbumEditorOverlay(songs, window()))->open(); };
    auto art = [this](const QStringList &songs) { (new AlbumArtOverlay(songs, window()))->open(); };
    auto picture = [this](const QString &artist) {
        (new ArtistPictureOverlay(artist, window()))->open();
    };
    if (albums.size() == 1) {
        edit->addAction(theme().icon("tune", accent), tr("Edit Metadata…"), this, [metadata, everything] { metadata(everything); });
        edit->addAction(theme().icon("save-down", accent), tr("Download Album Art…"), this, [art, everything] { art(everything); });
        if (!artistKey.isEmpty() && artistImages()) {
            edit->addSeparator();
            edit->addAction(theme().icon("artist", accent), tr("Choose Artist Image…"), this,
                            [picture, artistKey] { picture(artistKey); });
        }
        return true;
    }
    // Several albums: all at once (the fields they share), or one of them.
    QMenu *meta = edit->addMenu(theme().icon("tune", accent), tr("Edit Metadata"));
    meta->addAction(tr("All %1 Albums…").arg(albums.size()), this, [metadata, everything] { metadata(everything); });
    meta->addSeparator();
    QMenu *cover = edit->addMenu(theme().icon("save-down", accent), tr("Download Album Art"));
    for (const Album &a : albums) {
        const QString label = QFontMetrics(meta->font()).elidedText(a.name, Qt::ElideRight, 320) + "…";
        meta->addAction(label, this, [metadata, songs = a.songs] { metadata(songs); });
        cover->addAction(label, this, [art, songs = a.songs] { art(songs); });
    }
    if (!artistKey.isEmpty() && artistImages()) {
        edit->addSeparator();
        edit->addAction(theme().icon("artist", accent), tr("Choose Artist Image…"), this,
                        [picture, artistKey] { picture(artistKey); });
    }
    return true;
}

bool LibraryView::isAlbumTile(const QModelIndex &index) const
{
    if (EntryKind(index.data(KindRole).toInt()) != EntryKind::Group)
        return false;
    const QString path = index.data(PathRole).toString();
    return path.startsWith("a:") || (m_loc.section == Section::Music && m_loc.music == "albums" && m_loc.group.isEmpty());
}

void LibraryView::openAlbumPanel(const QString &albumPath)
{
    closeAlbumPanel(false);
    // The album's tile, and the last tile in its row: the songs go after that.
    int row = -1;
    for (int i = 0; i < m_proxy->rowCount(); ++i)
        if (m_proxy->index(i, 0).data(PathRole).toString() == albumPath) {
            row = i;
            break;
        }
    if (row < 0 || !m_delegate->grid) {
        m_openAlbum.clear();
        return;
    }
    m_openAlbum = albumPath;
    const QModelIndex tile = m_proxy->index(row, 0);
    // Tiles laid out by their own size from now on (the songs' row is
    // taller); then whatever shares the album's row is what the songs follow.
    m_delegate->freeLayout = true;
    m_view->setGridSize(QSize());
    m_view->setUniformItemSizes(false);
    m_view->doItemsLayout();
    auto topOf = [this](int r) { return m_view->visualRect(m_proxy->index(r, 0)).top(); };
    int last = row;
    while (last + 1 < m_proxy->rowCount() && topOf(last + 1) == topOf(row))
        ++last;
    // As wide as a full row, however few albums there are.
    int cols = 1;
    while (cols < m_proxy->rowCount() && topOf(cols) == topOf(0))
        ++cols;
    cols = qMax(cols, gridColumns() - (cols < m_proxy->rowCount() ? 0 : 1));
    const int anchor = m_proxy->mapToSource(m_proxy->index(last, 0)).row();
    const int width = cols * m_delegate->tileSize.width();

    auto *panel = new AlbumTracksPanel(tile.data(Qt::DisplayRole).toString(), tile.data(ArtistRole).toString(),
                                       tracksFor(albumPath));
    panel->setNowPlaying(m_nowPlaying);
    connect(panel, &AlbumTracksPanel::closeRequested, this, [this] { closeAlbumPanel(); });
    connect(panel, &AlbumTracksPanel::playAllRequested, this, [this](QStringList tracks, bool shuffle) {
        if (shuffle)
            std::shuffle(tracks.begin(), tracks.end(), std::mt19937(std::random_device{}()));
        emit playRequested(tracks, 0);
    });
    connect(panel, &AlbumTracksPanel::enqueueRequested, this, [this](const QString &p) { emit enqueueRequested({p}); });
    connect(panel, &AlbumTracksPanel::playNowRequested, this, [this](const QString &p) { emit enqueueAndPlayRequested({p}); });
    connect(panel, &AlbumTracksPanel::playAfterRequested, this, [this](const QString &p) { emit playNextRequested({p}); });
    connect(panel, &AlbumTracksPanel::removeFromLibraryRequested, this,
            [this](const QString &p, const QString &title) { removeFromLibrary({p}, title); });
    connect(panel, &AlbumTracksPanel::deletePermanentlyRequested, this,
            [this](const QString &p, const QString &title) { deletePermanently({p}, title); });
    // The same right-hand gap as the tiles, and some room below.
    auto *host = new QWidget;
    auto *lay = new QHBoxLayout(host);
    lay->setContentsMargins(0, 2, 20, 22);
    lay->addWidget(panel);

    auto *spacer = new QStandardItem;
    spacer->setFlags(Qt::ItemIsEnabled); // not selected, dragged or dropped on
    spacer->setData(int(EntryKind::Action), KindRole);
    spacer->setData(QStringLiteral("album-panel"), PathRole);
    spacer->setData(1 << 30, OrderRole);
    spacer->setData(anchor, AnchorRole);
    spacer->setData(QSize(width - 8, panel->heightForWidth(width - 28) + 24), Qt::SizeHintRole);
    m_model->appendRow(spacer);
    m_proxy->sort(0, m_sortDesc ? Qt::DescendingOrder : Qt::AscendingOrder);
    m_albumSpacer = spacer;
    m_albumHost = host;
    m_albumPanel = panel;
    m_albumWidth = gridColumns() * m_delegate->tileSize.width(); // what updateGrid() compares
    const QModelIndex at = m_proxy->mapFromSource(spacer->index());
    if (!at.isValid()) {
        // Search filter hid the spacer row: avoid leaking unparented host.
        closeAlbumPanel();
        return;
    }
    m_view->setIndexWidget(at, host);
    m_view->doItemsLayout();
    QMetaObject::invokeMethod(this, [this] {
        if (m_albumSpacer)
            m_view->scrollTo(m_proxy->mapFromSource(m_albumSpacer->index()));
    }, Qt::QueuedConnection);
}

void LibraryView::closeAlbumPanel(bool forget)
{
    if (forget)
        m_openAlbum.clear();
    if (!m_albumSpacer)
        return;
    QStandardItem *spacer = m_albumSpacer;
    m_albumSpacer = nullptr;
    if (m_albumHost)
        m_albumHost->deleteLater();
    m_model->removeRow(spacer->row());
    m_albumWidth = 0;
    m_delegate->freeLayout = false;
    m_view->setUniformItemSizes(!m_delegate->musicQueue.on);
    updateGrid(); // the fixed grid size again
}

QStringList LibraryView::currentPlayable(int *indexOfPath, const QString &path) const
{
    QStringList items;
    for (int i = 0; i < m_proxy->rowCount(); ++i) {
        const QModelIndex idx = m_proxy->index(i, 0);
        const auto kind = EntryKind(idx.data(KindRole).toInt());
        if (kind == EntryKind::Video || kind == EntryKind::Audio || kind == EntryKind::Stream) {
            const QString p = idx.data(PathRole).toString();
            if (indexOfPath && p == path)
                *indexOfPath = int(items.size());
            items << p;
        }
    }
    return items;
}

void LibraryView::activate(const QModelIndex &index)
{
    if (!index.isValid())
        return;
    const auto kind = EntryKind(index.data(KindRole).toInt());
    const QString path = index.data(PathRole).toString();
    switch (kind) {
    case EntryKind::Folder: {
        Section target = m_loc.section;
        if (m_loc.section == Section::Home)
            target = prefs().list("library/musicFolders").contains(path) ? Section::Music : Section::Videos;
        const QString videoView = target == Section::Videos ? m_loc.videos : QString();
        navigate({target, path, {}, {}, {}, {}, videoView});
        break;
    }
    case EntryKind::Playlist:
        navigate({Section::Playlists, {}, path});
        break;
    case EntryKind::Category:
        if (m_loc.section == Section::Network)
            navigate({Section::Network, path});
        else
            navigate({Section::Music, {}, {}, path});
        break;
    case EntryKind::Group:
        if (m_delegate->grid && isAlbumTile(index)) { // its songs open under it (a second click closes them)
            if (m_openAlbum == path)
                closeAlbumPanel();
            else
                openAlbumPanel(path);
            break;
        }
        if (path.startsWith("a:")) // an album on an artist's page
            navigate({Section::Music, {}, {}, m_loc.music, m_loc.group, path});
        else
            navigate({Section::Music, {}, {}, m_loc.music, path});
        break;
    case EntryKind::Action:
        if (path == "create-playlist") {
            (new NewPlaylistOverlay({}, {}, window()))->open();
        } else if (path == "open-network" || path == "add-podcast") {
            emit openNetworkRequested();
        } else if (path == "add-music-folder") {
            emit addFolderRequested();
        }
        break;
    case EntryKind::Video:
    case EntryKind::Audio:
    case EntryKind::Stream: {
        if (m_loc.section == Section::Queue) {
            emit queueJumpRequested(index.data(OrderRole).toInt());
            break;
        }
        int at = 0;
        if (m_loc.section == Section::Network && Library::isUrl(path)) {
            // Name the station or episode for the queue and the title bar.
            library().setStreamInfo(path, index.data(Qt::DisplayRole).toString(), index.data(ThumbRole).toString());
            if (m_loc.path.startsWith("m3u:")) { // channels: next and previous zap through the list
                const QStringList items = currentPlayable(&at, path);
                emit playRequested(items, at);
                break;
            }
        }
        // Videos, streams and anything on Home/Recent play on their own; music
        // tracks queue the rest of their album/folder/playlist so it plays on.
        if (kind != EntryKind::Audio || m_loc.section == Section::Home || m_loc.section == Section::Recent
            || m_loc.section == Section::Network) {
            emit playRequested({path}, 0);
        } else {
            const QStringList items = currentPlayable(&at, path);
            emit playRequested(items, at);
        }
        break;
    }
    }
}

void LibraryView::addPlaylistMenu(QMenu &menu, const QStringList &items, const QString &suggestedName)
{
    QMenu *addTo = menu.addMenu(theme().icon("playlist", theme().accent()), tr("Add to Playlist"));
    for (const QString &name : library().playlistNames())
        addTo->addAction(name, this, [items, name] { library().addToPlaylist(name, items); });
    if (!library().playlistNames().isEmpty())
        addTo->addSeparator();
    addTo->addAction(tr("New Playlist…"), this, [this, items, suggestedName] {
        (new NewPlaylistOverlay(items, suggestedName, window()))->open();
    });
}

Library::Pin LibraryView::pinFor(const QModelIndex &index) const
{
    const auto kind = EntryKind(index.data(KindRole).toInt());
    const QString path = index.data(PathRole).toString();
    const QString name = index.data(Qt::DisplayRole).toString();
    switch (kind) {
    case EntryKind::Folder: {
        if (path.startsWith("m3u:"))
            return {"channels", path.mid(4), name};
        if (path.startsWith("rss:"))
            return {"podcast", path.mid(4), name};
        Section s = m_loc.section;
        if (s != Section::Videos && s != Section::Music) {
            s = Section::Videos;
            for (const QString &root : prefs().list("library/musicFolders"))
                if (!root.isEmpty() && (path == root || path.startsWith(QDir::cleanPath(root) + "/")))
                    s = Section::Music;
        }
        return {"folder", path, name, int(s)};
    }
    case EntryKind::Playlist:
        return {"playlist", path, name};
    case EntryKind::Group:
        // Use ASCII Unit Separator (\x1f) because MusicIndex::albumKey() uses '\n'.
        if (path.startsWith("a:"))
            return {"music", m_loc.music + "\x1f" + m_loc.group.mid(2) + "\x1f" + path.mid(2), name};
        return {"music", m_loc.music + "\x1f" + path.mid(2) + "\x1f", name};
    case EntryKind::Video:
    case EntryKind::Audio:
    case EntryKind::Stream:
        return {"file", path, name};
    case EntryKind::Category:
        if (m_loc.section == Section::Network)
            return {"network", path, name};
        return {"music", path + "\x1f\x1f", name};
    default:
        return {};
    }
}

Library::Pin LibraryView::pinForHere() const
{
    const QString title = m_title ? m_title->text() : QString();
    QString name;
    for (int i = m_crumbs->count() - 1; i >= 0 && name.isEmpty(); --i) // the last breadcrumb
        if (auto *l = qobject_cast<QLabel *>(m_crumbs->itemAt(i)->widget()); l && !l->text().isEmpty())
            name = l->property("fullText").toString();
    if (name.isEmpty())
        name = title;
    switch (m_loc.section) {
    case Section::Videos:
    case Section::Music:
        if (m_loc.section == Section::Music && !m_loc.music.isEmpty() && m_loc.music != "folders")
            return {"music", m_loc.music + "\x1f" + m_loc.group.mid(2) + "\x1f" + m_loc.album.mid(2), name};
        if (!m_loc.path.isEmpty())
            return {"folder", m_loc.path, QFileInfo(m_loc.path).fileName(), int(m_loc.section)};
        return {};
    case Section::Playlists:
        return m_loc.playlist.isEmpty() ? Library::Pin{} : Library::Pin{"playlist", m_loc.playlist, m_loc.playlist};
    case Section::Network:
        if (m_loc.path.startsWith("m3u:"))
            return {"channels", m_loc.path.mid(4), name};
        if (m_loc.path.startsWith("rss:"))
            return {"podcast", m_loc.path.mid(4), name};
        if (!m_loc.path.isEmpty())
            return {"network", m_loc.path, name};
        return {};
    default:
        return {};
    }
}

void LibraryView::addPinAction(QMenu &menu, const QModelIndex &index)
{
    const Library::Pin pin = pinFor(index);
    if (pin.kind.isEmpty())
        return;
    if (library().isPinned(pin.kind, pin.target))
        menu.addAction(theme().icon("pin", theme().accent()), tr("Unpin from Sidebar"), this,
                       [pin] { library().unpin(pin.kind, pin.target); });
    else
        menu.addAction(theme().icon("pin", theme().accent()), tr("Pin to Sidebar"), this, [pin] { library().pin(pin); });
}

void LibraryView::openPin(const Library::Pin &pin)
{
    if (pin.kind == "folder") {
        QString videosView;
        if (Section(pin.section) == Section::Videos) {
            const QString cleanTarget = QDir::cleanPath(pin.target);
            bool underVideoRoot = false;
            for (const QString &r : prefs().list("library/videoFolders")) {
                if (r.isEmpty())
                    continue;
                const QString cr = QDir::cleanPath(r);
                if (cleanTarget == cr || cleanTarget.startsWith(cr + QLatin1Char('/'))) {
                    underVideoRoot = true;
                    break;
                }
            }
            bool underMountedDrive = false;
            if (!underVideoRoot) {
                for (const MountedDrive &d : Drives::mountedDrives()) {
                    const QString cd = QDir::cleanPath(d.path);
                    if (!cd.isEmpty() && (cleanTarget == cd || cleanTarget.startsWith(cd + QLatin1Char('/')))) {
                        underMountedDrive = true;
                        break;
                    }
                }
            }
            videosView = underMountedDrive ? QStringLiteral("drives") : QStringLiteral("videos");
        }
        navigate({Section(pin.section), pin.target, {}, {}, {}, {}, videosView});
    } else if (pin.kind == "playlist") {
        navigate({Section::Playlists, {}, pin.target});
    } else if (pin.kind == "music") {
        QString view, group, album;
        Library::parseMusicPinTarget(pin.target, &view, &group, &album);
        navigate({Section::Music, {}, {}, view, group.isEmpty() && album.isEmpty() ? QString() : "g:" + group,
                  album.isEmpty() ? QString() : "a:" + album});
    } else if (pin.kind == "channels") {
        navigate({Section::Network, "m3u:" + pin.target});
    } else if (pin.kind == "podcast") {
        navigate({Section::Network, "rss:" + pin.target});
    } else if (pin.kind == "network") {
        navigate({Section::Network, pin.target});
    } else if (pin.kind == "file") {
        emit playRequested({pin.target}, 0);
    }
}

void LibraryView::showNetwork(const QString &path)
{
    navigate({Section::Network, path});
}

// Where a video's series lives: the folder it is in, or the folder above a
// season folder ("Trigun/Season 1/episode.mkv" → "Trigun"). Empty when that is
// one of the video roots — the list already shows the series folders there.
static QString seriesFolderFor(const QString &file)
{
    if (Library::isUrl(file))
        return {};
    const QString here = QDir::cleanPath(QFileInfo(file).absolutePath());
    const QStringList roots = prefs().list("library/videoFolders");
    auto isRoot = [&roots](const QString &dir) {
        for (const QString &root : roots)
            if (!root.isEmpty() && QDir::cleanPath(root) == dir)
                return true;
        return false;
    };
    if (isRoot(here))
        return {};
    static const QRegularExpression season(
        QStringLiteral("^(season|series|s|disc)[ ._-]?\\d+$"), QRegularExpression::CaseInsensitiveOption);
    if (season.match(QFileInfo(here).fileName()).hasMatch()) {
        const QString above = QDir::cleanPath(QFileInfo(here).absolutePath());
        if (!isRoot(above))
            return above;
    }
    return here;
}

void LibraryView::addFavoriteAction(QMenu &menu, const QModelIndex &index, const QString &favKind)
{
    const QString path = index.data(PathRole).toString();
    Library::Favorite fav;
    if (favKind == QLatin1String("artist")) {
        fav.kind = QStringLiteral("artist");
        fav.target = path.mid(2); // "g:" + the artist key
        fav.name = index.data(Qt::DisplayRole).toString();
        fav.art = index.data(ThumbRole).toString();
    } else if (favKind == QLatin1String("album")) {
        fav.kind = QStringLiteral("album");
        fav.target = path.mid(2); // "g:" / "a:" + the album key
        fav.name = index.data(Qt::DisplayRole).toString();
        fav.detail = index.data(ArtistRole).toString();
        fav.art = index.data(ThumbRole).toString();
    } else if (!path.isEmpty() && !Library::isUrl(path)) {
        fav.kind = QStringLiteral("video");
        fav.target = path;
        fav.name = index.data(Qt::DisplayRole).toString();
        fav.detail = QFileInfo(QFileInfo(path).absolutePath()).fileName();
    } else {
        return;
    }
    const QColor accent = theme().accent();
    const bool on = library().isFavorite(fav.kind, fav.target);
    menu.addAction(theme().icon(on ? "star-fill" : "star", accent),
                   on ? tr("Remove from Favorites") : tr("Add to Favorites"), this, [fav, on] {
                       if (on)
                           library().removeFavorite(fav.kind, fav.target);
                       else
                           library().addFavorite(fav);
                   });
}

static QStringList localAudioFiles(const QStringList &files)
{
    QStringList out;
    QSet<QString> seen;
    for (const QString &p : files) {
        if (p.isEmpty() || Library::isUrl(p) || Disc::isDiscLocation(p) || !Library::isAudioFile(p))
            continue;
        const QString clean = QDir::cleanPath(p);
        if (seen.contains(clean))
            continue;
        seen.insert(clean);
        out << p;
    }
    return out;
}

static QStringList audioFilesInFolderRecursive(const QString &rootDir)
{
    QStringList out;
    QSet<QString> visitedDirs;
    QQueue<QString> pending;
    const QString rootCanon = QFileInfo(rootDir).canonicalFilePath();
    if (rootCanon.isEmpty())
        return out;
    visitedDirs.insert(rootCanon);
    pending.enqueue(rootDir);
    while (!pending.isEmpty()) {
        QDir dir(pending.dequeue());
        const QFileInfoList entries =
            dir.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::Readable);
        for (const QFileInfo &fi : entries) {
            if (fi.isDir()) {
                const QString canon = fi.canonicalFilePath();
                if (!canon.isEmpty() && !visitedDirs.contains(canon)) {
                    visitedDirs.insert(canon);
                    pending.enqueue(fi.absoluteFilePath());
                }
            } else {
                const QString p = fi.absoluteFilePath();
                if (Library::isAudioFile(p) && !musicIndex().isExcluded(p))
                    out << p;
            }
        }
    }
    return out;
}

static QStringList localVideoFiles(const QStringList &files)
{
    QStringList out;
    QSet<QString> seen;
    for (const QString &p : files) {
        if (p.isEmpty() || Library::isUrl(p) || Disc::isDiscLocation(p) || !Library::isVideoFile(p))
            continue;
        const QString clean = QDir::cleanPath(p);
        if (seen.contains(clean))
            continue;
        seen.insert(clean);
        out << p;
    }
    return out;
}

static QStringList videoFilesInFolderRecursive(const QString &rootDir)
{
    QStringList out;
    QSet<QString> visitedDirs;
    QQueue<QString> pending;
    const QString rootCanon = QFileInfo(rootDir).canonicalFilePath();
    if (rootCanon.isEmpty())
        return out;
    visitedDirs.insert(rootCanon);
    pending.enqueue(rootDir);
    while (!pending.isEmpty()) {
        QDir dir(pending.dequeue());
        const QFileInfoList entries =
            dir.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::Readable);
        for (const QFileInfo &fi : entries) {
            if (fi.isDir()) {
                const QString canon = fi.canonicalFilePath();
                if (!canon.isEmpty() && !visitedDirs.contains(canon)) {
                    visitedDirs.insert(canon);
                    pending.enqueue(fi.absoluteFilePath());
                }
            } else {
                const QString p = fi.absoluteFilePath();
                if (Library::isVideoFile(p))
                    out << p;
            }
        }
    }
    return out;
}

void LibraryView::removeVideoFoldersFromLibrary(const QStringList &folders, const QString &label)
{
    QSet<QString> drop;
    for (const QString &f : folders) {
        if (!f.isEmpty())
            drop.insert(QDir::cleanPath(f));
    }
    if (drop.isEmpty())
        return;

    const QStringList existing = prefs().list("library/videoFolders");
    QStringList remaining;
    int removed = 0;
    for (const QString &f : existing) {
        if (drop.contains(QDir::cleanPath(f)))
            ++removed;
        else
            remaining << f;
    }
    if (removed == 0)
        return;

    if (!m_loc.path.isEmpty()) {
        const QString cleanCur = QDir::cleanPath(m_loc.path);
        for (const QString &d : drop) {
            if (cleanCur == d || cleanCur.startsWith(d + QLatin1Char('/'))) {
                m_loc.path.clear();
                break;
            }
        }
    }
    library().forgetLocations(drop.values());
    prefs().set("library/videoFolders", remaining);

    const QString msg = !label.isEmpty()
                            ? tr("Removed “%1” from library").arg(label)
                            : (removed == 1 ? tr("Removed 1 folder from library")
                                            : tr("Removed %1 folders from library").arg(removed));
    emit statusMessage(msg);
}

void LibraryView::removeVideosFromLibrary(const QStringList &paths, const QString &label)
{
    QStringList cleanPaths;
    QStringList mediaFiles;
    for (const QString &p : paths) {
        if (p.isEmpty() || Library::isUrl(p) || Disc::isDiscLocation(p))
            continue;
        cleanPaths << p;
        const QFileInfo fi(p);
        if (fi.isDir())
            mediaFiles << videoFilesInFolderRecursive(p);
        else if (Library::isVideoFile(p))
            mediaFiles << p;
    }
    if (cleanPaths.isEmpty())
        return;

    if (!mediaFiles.isEmpty())
        emit filesRemoved(mediaFiles);
    library().forgetLocations(mediaFiles + cleanPaths);
    library().excludeVideoPaths(cleanPaths);

    const QString msg = !label.isEmpty()
                            ? tr("Removed “%1” from library").arg(label)
                            : (cleanPaths.size() == 1 ? tr("Removed 1 item from library")
                                                      : tr("Removed %1 items from library").arg(cleanPaths.size()));
    emit statusMessage(msg);
}

void LibraryView::deleteVideosPermanently(const QStringList &files, const QString &label)
{
    const QStringList local = localVideoFiles(files);
    if (local.isEmpty())
        return;

    QString question;
    if (local.size() == 1) {
        const QString name = label.isEmpty() ? QFileInfo(local.first()).fileName() : label;
        question = tr("Permanently delete “%1” from your drive?").arg(name);
    } else if (!label.isEmpty()) {
        question = tr("Permanently delete “%1” (%2 videos) from your drive?").arg(label).arg(local.size());
    } else {
        question = tr("Permanently delete %1 videos from your drive?").arg(local.size());
    }

    QMessageBox box(window());
    box.setWindowTitle(tr("Delete Permanently"));
    box.setIcon(QMessageBox::Warning);
    box.setText(question);
    box.setInformativeText(
        local.size() == 1
            ? tr("This permanently deletes the file from your drive and cannot be undone. Use “Remove from Library” "
                 "to hide it without deleting the file.")
            : tr("This permanently deletes the files from your drive and cannot be undone. Use “Remove from Library” "
                 "to hide them without deleting the files."));
    QPushButton *cancelBtn = box.addButton(QMessageBox::Cancel);
    QPushButton *deleteBtn = box.addButton(tr("Delete Permanently"), QMessageBox::DestructiveRole);
    deleteBtn->setProperty("role", "danger");
    deleteBtn->setCursor(Qt::PointingHandCursor);
    cancelBtn->setCursor(Qt::PointingHandCursor);
    box.setDefaultButton(cancelBtn);
    box.setEscapeButton(cancelBtn);
    box.exec();
    if (box.clickedButton() != deleteBtn)
        return;

    emit filesRemoved(local);

    const QStringList protectedRoots = prefs().list("library/musicFolders") + prefs().list("library/videoFolders");
    const MusicIndex::DeleteResult result = MusicIndex::deleteFilesFromDrive(local, protectedRoots);
    if (!result.deleted.isEmpty()) {
        for (const QString &p : result.deleted)
            Thumbnailer::instance().forget(p);
        library().forgetLocations(result.deleted);
    }
    reload();

    if (!result.failed.isEmpty()) {
        if (result.failed.size() == 1) {
            QMessageBox::warning(window(), tr("Could Not Delete Files"),
                                 tr("Could not delete “%1”. Check file permissions and try again.")
                                     .arg(QFileInfo(result.failed.first()).fileName()));
        } else {
            QStringList names;
            for (int i = 0; i < qMin<qsizetype>(result.failed.size(), 5); ++i)
                names << QFileInfo(result.failed.at(i)).fileName();
            if (result.failed.size() > 5)
                names << QStringLiteral("…");
            QMessageBox::warning(window(), tr("Could Not Delete Files"),
                                 tr("Could not delete %1 files:\n%2").arg(result.failed.size()).arg(names.join('\n')));
        }
    }
    if (!result.deleted.isEmpty()) {
        const QString msg = !result.failed.isEmpty()
                                ? tr("Deleted %1 of %2 videos permanently").arg(result.deleted.size()).arg(local.size())
                                : (!label.isEmpty()
                                       ? tr("Deleted “%1” permanently").arg(label)
                                       : (result.deleted.size() == 1
                                              ? tr("Deleted 1 video permanently")
                                              : tr("Deleted %1 videos permanently").arg(result.deleted.size())));
        emit statusMessage(msg);
    }
}

void LibraryView::addLibraryRemovalActions(QMenu &menu, const QStringList &files, const QString &label, bool isArtist,
                                           bool isAlbum)
{
    const QStringList local = localAudioFiles(files);
    if (local.isEmpty())
        return;
    const auto actions = menu.actions();
    if (!actions.isEmpty() && !actions.last()->isSeparator())
        menu.addSeparator();
    menu.addAction(theme().icon("eye-off", theme().accent()), tr("Remove from Library"), this,
                   [this, local, label] { removeFromLibrary(local, label); });
    QAction *del = menu.addAction(theme().icon("trash", theme().dangerColor()), tr("Delete Permanently"), this,
                                  [this, local, label, isArtist, isAlbum] {
                                      deletePermanently(local, label, isArtist, isAlbum);
                                  });
    del->setProperty("destructive", true);
}

void LibraryView::removeFromLibrary(const QStringList &files, const QString &label)
{
    const QStringList local = localAudioFiles(files);
    if (local.isEmpty())
        return;
    emit filesRemoved(local);
    musicIndex().excludeTracks(local);
    library().forgetLocations(local);
    if (!m_openAlbum.isEmpty() && tracksFor(m_openAlbum).isEmpty())
        closeAlbumPanel();
    reload();
    const QString msg = !label.isEmpty()
                            ? tr("Removed “%1” from library").arg(label)
                            : (local.size() == 1 ? tr("Removed 1 song from library")
                                                 : tr("Removed %1 songs from library").arg(local.size()));
    emit statusMessage(msg);
}

void LibraryView::deletePermanently(const QStringList &files, const QString &label, bool isArtist, bool isAlbum)
{
    const QStringList local = localAudioFiles(files);
    if (local.isEmpty())
        return;

    QString question;
    if (isArtist) {
        question = local.size() == 1
                       ? tr("Permanently delete artist “%1” (1 song) from your drive?").arg(label)
                       : tr("Permanently delete artist “%1” (%2 songs) from your drive?").arg(label).arg(local.size());
    } else if (isAlbum) {
        question = local.size() == 1
                       ? tr("Permanently delete album “%1” (1 song) from your drive?").arg(label)
                       : tr("Permanently delete album “%1” (%2 songs) from your drive?").arg(label).arg(local.size());
    } else if (local.size() == 1) {
        const QString name = label.isEmpty() ? QFileInfo(local.first()).fileName() : label;
        question = tr("Permanently delete “%1” from your drive?").arg(name);
    } else {
        question = tr("Permanently delete %1 songs from your drive?").arg(local.size());
    }

    QMessageBox box(window());
    box.setWindowTitle(tr("Delete Permanently"));
    box.setIcon(QMessageBox::Warning);
    box.setText(question);
    box.setInformativeText(
        local.size() == 1
            ? tr("This permanently deletes the file from your drive and cannot be undone. Use “Remove from Library” "
                 "to hide it without deleting the file.")
            : tr("This permanently deletes the files from your drive and cannot be undone. Use “Remove from Library” "
                 "to hide them without deleting the files."));
    QPushButton *cancelBtn = box.addButton(QMessageBox::Cancel);
    QPushButton *deleteBtn = box.addButton(tr("Delete Permanently"), QMessageBox::DestructiveRole);
    deleteBtn->setProperty("role", "danger");
    deleteBtn->setCursor(Qt::PointingHandCursor);
    cancelBtn->setCursor(Qt::PointingHandCursor);
    box.setDefaultButton(cancelBtn);
    box.setEscapeButton(cancelBtn);
    box.exec();
    if (box.clickedButton() != deleteBtn)
        return;

    // Release any active playback handles and purge from the play queue before unlinking.
    emit filesRemoved(local);

    const QStringList protectedRoots = prefs().list("library/musicFolders") + prefs().list("library/videoFolders");
    const MusicIndex::DeleteResult result = MusicIndex::deleteFilesFromDrive(local, protectedRoots);
    if (!result.deleted.isEmpty()) {
        for (const QString &p : result.deleted)
            Thumbnailer::instance().forget(p);
        musicIndex().removeTracks(result.deleted);
        library().forgetLocations(result.deleted);
    }
    if (!m_openAlbum.isEmpty() && tracksFor(m_openAlbum).isEmpty())
        closeAlbumPanel();
    reload();

    if (!result.failed.isEmpty()) {
        if (result.failed.size() == 1) {
            QMessageBox::warning(window(), tr("Could Not Delete Files"),
                                 tr("Could not delete “%1”. Check file permissions and try again.")
                                     .arg(QFileInfo(result.failed.first()).fileName()));
        } else {
            QStringList names;
            for (int i = 0; i < qMin<qsizetype>(result.failed.size(), 5); ++i)
                names << QFileInfo(result.failed.at(i)).fileName();
            if (result.failed.size() > 5)
                names << QStringLiteral("…");
            QMessageBox::warning(window(), tr("Could Not Delete Files"),
                                 tr("Could not delete %1 files:\n%2").arg(result.failed.size()).arg(names.join('\n')));
        }
    }
    if (!result.deleted.isEmpty()) {
        const QString msg = !result.failed.isEmpty()
                                ? tr("Deleted %1 of %2 songs permanently").arg(result.deleted.size()).arg(local.size())
                                : (!label.isEmpty()
                                       ? tr("Deleted “%1” permanently").arg(label)
                                       : (result.deleted.size() == 1
                                              ? tr("Deleted 1 song permanently")
                                              : tr("Deleted %1 songs permanently").arg(result.deleted.size())));
        emit statusMessage(msg);
    }
}

void LibraryView::showContextMenu(const QPoint &pos)
{
    // At the pointer, or under a tile's ⋯ button when that opened it.
    const QPoint menuAt = m_menuAt.isNull() ? m_view->viewport()->mapToGlobal(pos) : m_menuAt;
    const QModelIndex index = m_view->indexAt(pos);
    if (!index.isValid() || index.data(AnchorRole).isValid())
        return;
    const auto kind = EntryKind(index.data(KindRole).toInt());
    const QString path = index.data(PathRole).toString();
    const QColor accent = theme().accent();
    QMenu menu(this);

    if (kind == EntryKind::Action || kind == EntryKind::Category)
        return;

    // Right-clicking outside the selection selects just that entry; a tile's
    // ⋯ button acts on its tile alone and leaves the selection as it is.
    const bool fromButton = !m_menuAt.isNull();
    const bool inSelection = m_view->selectionModel()->isSelected(index);
    if (!inSelection && !fromButton)
        m_view->selectionModel()->setCurrentIndex(index, QItemSelectionModel::ClearAndSelect);
    const QModelIndexList sel = selectedRows();
    const bool many = sel.size() > 1 && (inSelection || !fromButton);
    const bool inQueue = m_loc.section == Section::Queue;

    // One song or one video: the things you'd do with just that item, before
    // the queue actions.
    if (!many && kind == EntryKind::Audio) {
        menu.addAction(theme().icon("play", accent), tr("Play song"), this,
                       [this, path] { emit playRequested({path}, 0); });
        const MusicIndex::Track *t = musicIndex().track(path);
        if (t && !t->album.isEmpty()) {
            // Albums are grouped as MusicIndex groups them: name + album artist.
            const QString key = MusicIndex::albumKey(t->album, t->albumArtist);
            menu.addAction(theme().icon("album", accent), tr("Go to album"), this,
                           [this, key] { navigate({Section::Music, {}, {}, "albums", "g:" + key}); });
        }
        if (t && !t->artist.isEmpty()) {
            // The artist's key in the Artists view (as MusicIndex groups them).
            const QString key = musicField("artists") == MusicIndex::Artist || t->albumArtist.isEmpty()
                                    ? t->artist
                                    : t->albumArtist;
            menu.addAction(theme().icon("artist", accent), tr("Go to artist"), this,
                           [this, key] { navigate({Section::Music, {}, {}, "artists", "g:" + key}); });
        }
        if (t && !t->album.isEmpty()) {
            const QString key = MusicIndex::albumKey(t->album, t->albumArtist);
            menu.addAction(theme().icon("play", accent), tr("Play album"), this, [this, path, key] {
                QStringList items;
                int at = 0;
                for (const MusicIndex::Track &track : musicIndex().tracksIn(MusicIndex::Album, key)) {
                    if (track.path == path)
                        at = int(items.size());
                    items << track.path;
                }
                if (!items.isEmpty())
                    emit playRequested(items, at);
            });
        }
        menu.addSeparator();
    } else if (!many && kind == EntryKind::Video) {
        menu.addAction(theme().icon("play", accent), tr("Play video"), this,
                       [this, path] { emit playRequested({path}, 0); });
        const QString series = seriesFolderFor(path);
        if (!series.isEmpty())
            menu.addAction(theme().icon("videos", accent), tr("Go to series"), this,
                           [this, series] { navigate({Section::Videos, series, {}}); });
        const qint64 resume = library().resumeTime(path);
        if (resume > 5000 && library().progress(path) < 0.95)
            menu.addAction(theme().icon("recent", accent), tr("Resume episode"), this,
                           [this, path, resume] { emit playFromRequested(path, resume); });
        menu.addAction(theme().icon("play-fill", accent), tr("Play from beginning"), this,
                       [this, path] { emit playFromRequested(path, 0); });
        menu.addSeparator();
        addFavoriteAction(menu, index, QStringLiteral("video"));
        menu.addSeparator();
    }

    // Several entries, or a single media file: queue actions for the selection.
    if ((many || isMediaEntry(index)) && !inQueue) {
        menu.addAction(theme().icon("play", accent), tr("Replace Queue"), this, [this] { playSelection(true); });
        menu.addAction(theme().icon("plus", accent), tr("Add to Queue"), this, [this] { playSelection(false); });
    }
    if (many) {
        QStringList files;
        for (const QModelIndex &i : sel)
            files << filesFor(i);
        addPlaylistMenu(menu, files);
        QList<int> orders; // descending, so earlier removals don't shift later ones
        QStringList paths;
        for (const QModelIndex &i : sel) {
            orders << i.data(OrderRole).toInt();
            paths << i.data(PathRole).toString();
        }
        std::sort(orders.begin(), orders.end(), std::greater<int>());
        menu.addSeparator();
        if (inQueue)
            menu.addAction(theme().icon("trash", accent), tr("Remove %1 from queue").arg(sel.size()), this,
                           [this, orders] { emit queueRemoveRowsRequested(orders); });
        if (m_loc.section == Section::Recent || m_loc.section == Section::Home)
            menu.addAction(theme().icon("trash", accent), tr("Remove %1 from recent").arg(sel.size()), this,
                           [paths] { library().removeRecents(paths); });
        if (m_loc.section == Section::Playlists && !m_loc.playlist.isEmpty())
            menu.addAction(theme().icon("trash", accent), tr("Remove %1 from playlist").arg(sel.size()), this,
                           [pl = m_loc.playlist, orders] { library().removeFromPlaylist(pl, orders); });
        addEditMenu(menu, sel); // albums or artists: edit them all at once
        QStringList folderPaths;
        if (m_loc.section == Section::Music) {
            for (const QModelIndex &i : sel)
                if (EntryKind(i.data(KindRole).toInt()) == EntryKind::Folder)
                    folderPaths << i.data(PathRole).toString();
        }
        const QStringList directAudio = localAudioFiles(files);
        if (!directAudio.isEmpty() || !folderPaths.isEmpty()) {
            menu.addSeparator();
            menu.addAction(theme().icon("eye-off", accent), tr("Remove from Library"), this,
                           [this, directAudio, folderPaths] {
                               QStringList all = directAudio;
                               for (const QString &fp : folderPaths)
                                   all << audioFilesInFolderRecursive(fp);
                               removeFromLibrary(all, QString());
                           });
            QAction *del = menu.addAction(theme().icon("trash", theme().dangerColor()), tr("Delete Permanently"), this,
                                          [this, directAudio, folderPaths] {
                                              QStringList all = directAudio;
                                              for (const QString &fp : folderPaths)
                                                  all << audioFilesInFolderRecursive(fp);
                                              deletePermanently(all, QString(), false, false);
                                          });
            del->setProperty("destructive", true);
        }
        if (m_loc.section == Section::Videos && m_loc.videos != "drives") {
            QStringList videoItems;
            QStringList videoFolders;
            for (const QModelIndex &i : sel) {
                const auto k = EntryKind(i.data(KindRole).toInt());
                const QString p = i.data(PathRole).toString();
                if (k == EntryKind::Folder) {
                    videoFolders << p;
                    videoItems << p;
                } else if (k == EntryKind::Video && !Library::isUrl(p)) {
                    videoItems << p;
                }
            }
            if (!videoItems.isEmpty()) {
                menu.addSeparator();
                if (m_loc.path.isEmpty()) {
                    menu.addAction(theme().icon("eye-off", accent), tr("Remove from Library"), this,
                                   [this, videoFolders] { removeVideoFoldersFromLibrary(videoFolders); });
                } else {
                    menu.addAction(theme().icon("eye-off", accent), tr("Remove from Library"), this,
                                   [this, videoItems] { removeVideosFromLibrary(videoItems); });
                    QAction *del = menu.addAction(
                        theme().icon("trash", theme().dangerColor()), tr("Delete Permanently"), this,
                        [this, videoItems] {
                            QStringList all;
                            for (const QString &p : videoItems) {
                                if (QFileInfo(p).isDir())
                                    all << videoFilesInFolderRecursive(p);
                                else
                                    all << p;
                            }
                            deleteVideosPermanently(all);
                        });
                    del->setProperty("destructive", true);
                }
            }
        }
        menu.exec(menuAt);
        return;
    }

    if (kind == EntryKind::Group) {
        const QStringList items = tracksFor(path);
        const QString name = index.data(Qt::DisplayRole).toString();
        const bool album = path.startsWith("a:") || m_loc.music == "albums";
        const bool artist = m_loc.music == "artists" && m_loc.group.isEmpty();
        addPinAction(menu, index);
        if (album)
            addFavoriteAction(menu, index, QStringLiteral("album"));
        else if (artist)
            addFavoriteAction(menu, index, QStringLiteral("artist"));
        addPlaylistMenu(menu, items, name);
        menu.addSeparator();
        const QString quoted = QFontMetrics(menu.font()).elidedText(name, Qt::ElideRight, 260);
        menu.addAction(theme().icon("play", accent), tr("Play “%1”").arg(quoted), this,
                       [this, items] { emit playRequested(items, 0); });
        menu.addAction(theme().icon("shuffle", accent), tr("Shuffle “%1”").arg(quoted), this, [this, items] {
            QStringList shuffled = items;
            std::shuffle(shuffled.begin(), shuffled.end(), std::mt19937(std::random_device{}()));
            emit playRequested(shuffled, 0);
        });
        menu.addAction(theme().icon("play-next", accent), tr("Play Next"), this,
                       [this, items] { emit playNextRequested(items); });
        menu.addAction(theme().icon("play-later", accent), tr("Play Later"), this,
                       [this, items] { emit enqueueRequested(items); });
        if (album || artist)
            menu.addSeparator();
        addEditMenu(menu, {index}); // an artist's picture is chosen in there too
        const MusicIndex::Track *first = items.isEmpty() ? nullptr : musicIndex().track(items.first());
        const bool goArtist = album && first && m_loc.music != "artists";
        if (goArtist || first)
            menu.addSeparator();
        if (goArtist) {
            // The artist's key in the Artists view (as MusicIndex groups them).
            const QString key = musicField("artists") == MusicIndex::Artist || first->albumArtist.isEmpty()
                                    ? first->artist
                                    : first->albumArtist;
            menu.addAction(theme().icon("artist", accent), tr("Go to Artist"), this,
                           [this, key] { navigate({Section::Music, {}, {}, "artists", "g:" + key}); });
        }
        if (album && first)
            menu.addAction(theme().icon("folder", accent), tr("Show in Folder"), this, [dir = QFileInfo(first->path).absolutePath()] {
                QDesktopServices::openUrl(QUrl::fromLocalFile(dir));
            });
        if (album || artist)
            addLibraryRemovalActions(menu, items, name, artist, album);
        menu.exec(menuAt);
        return;
    }

    if (kind == EntryKind::Playlist) {
        addPinAction(menu, index);
        menu.addSeparator();
        menu.addAction(theme().icon("play", accent), tr("Play"), this, [this, path] {
            const QStringList items = library().expand(library().playlist(path));
            if (!items.isEmpty())
                emit playRequested(items, 0);
        });
        menu.addAction(theme().icon("play-next", accent), tr("Play Next"), this,
                       [this, path] { emit playNextRequested(library().expand(library().playlist(path))); });
        menu.addAction(theme().icon("play-later", accent), tr("Play Later"), this,
                       [this, path] { emit enqueueRequested(library().expand(library().playlist(path))); });
        menu.addAction(theme().icon("settings", accent), tr("Rename…"), this, [this, path] {
            bool ok = false;
            const QString name = QInputDialog::getText(this, tr("Rename playlist"), tr("Name:"), QLineEdit::Normal, path, &ok);
            if (ok)
                library().renamePlaylist(path, name);
        });
        menu.addAction(theme().icon("trash", accent), tr("Delete playlist"), this,
                       [path] { library().deletePlaylist(path); });
        menu.exec(menuAt);
        return;
    }

    if (kind == EntryKind::Folder && (path.startsWith("m3u:") || path.startsWith("rss:"))) {
        const QString url = path.mid(4);
        const bool podcast = path.startsWith("rss:");
        const QString displayName = index.data(Qt::DisplayRole).toString();
        const QString thumb = index.data(ThumbRole).toString();
        const QPersistentModelIndex pIndex(index);
        menu.addAction(theme().icon("play", accent), podcast ? tr("Play Episodes") : tr("Play Channels"), this,
                       [this, pIndex, path] {
                           const QStringList items = pIndex.isValid() ? filesFor(pIndex) : QStringList();
                           if (items.isEmpty())
                               navigate({Section::Network, path}); // load it first
                           else
                               emit playRequested(items, 0);
                       });
        addPinAction(menu, index);
        menu.addSeparator();
        if (podcast && !library().podcasts().contains(url))
            menu.addAction(theme().icon("plus", accent), tr("Subscribe"), this, [url, displayName, thumb] {
                library().addPodcast(url, displayName);
                library().setStreamInfo(url, displayName, thumb);
            });
        else if (podcast)
            menu.addAction(theme().icon("trash", accent), tr("Unsubscribe"), this, [url] {
                library().removePodcast(url);
                library().unpin("podcast", url);
            });
        else
            menu.addAction(theme().icon("trash", accent), tr("Forget Channel List"), this, [url] {
                library().removeChannelList(url);
                library().unpin("channels", url);
            });
        menu.exec(menuAt);
        return;
    }

    if (kind == EntryKind::Folder) {
        addPinAction(menu, index);
        menu.addSeparator();
        menu.addAction(theme().icon("play", accent), tr("Play folder"), this, [this, path] {
            const QStringList items = library().mediaInFolder(path, filterForSection());
            if (!items.isEmpty())
                emit playRequested(items, 0);
        });
        menu.addAction(theme().icon("plus", accent), tr("Add folder to queue"), this,
                       [this, path] { emit enqueueRequested(library().mediaInFolder(path, filterForSection())); });
        menu.addSeparator();
        if (m_loc.section != Section::Music) {
            if (m_loc.section == Section::Videos)
                menu.addAction(theme().icon("save-down", accent), tr("Choose Box Art…"), this,
                               [this, path] { (new FolderArtOverlay(path, window()))->open(); });
            menu.addAction(theme().icon("subtitles", accent), tr("Edit Subtitle Tracks…"), this,
                           [this, path] { (new FolderTracksOverlay(path, true, window()))->open(); });
            menu.addAction(theme().icon("audio", accent), tr("Edit Audio Tracks…"), this,
                           [this, path] { (new FolderTracksOverlay(path, false, window()))->open(); });
        }
        menu.addAction(theme().icon("info", accent), tr("Info…"), this, [this, path] { emit infoRequested(path); });
        menu.addAction(theme().icon("external", accent), tr("Open in file manager"), this,
                       [path] { QDesktopServices::openUrl(QUrl::fromLocalFile(path)); });
        if (m_loc.section == Section::Music) {
            const QString folderLabel = index.data(Qt::DisplayRole).toString();
            menu.addSeparator();
            menu.addAction(theme().icon("eye-off", accent), tr("Remove from Library"), this,
                           [this, path, folderLabel] {
                               removeFromLibrary(audioFilesInFolderRecursive(path), folderLabel);
                           });
            QAction *del = menu.addAction(theme().icon("trash", theme().dangerColor()), tr("Delete Permanently"), this,
                                          [this, path, folderLabel] {
                                              deletePermanently(audioFilesInFolderRecursive(path), folderLabel, false, false);
                                          });
            del->setProperty("destructive", true);
        } else if (m_loc.section == Section::Videos && m_loc.videos != "drives") {
            const QString folderLabel = index.data(Qt::DisplayRole).toString();
            menu.addSeparator();
            if (m_loc.path.isEmpty()) {
                menu.addAction(theme().icon("eye-off", accent), tr("Remove from Library"), this,
                               [this, path, folderLabel] { removeVideoFoldersFromLibrary({path}, folderLabel); });
            } else {
                menu.addAction(theme().icon("eye-off", accent), tr("Remove from Library"), this,
                               [this, path, folderLabel] { removeVideosFromLibrary({path}, folderLabel); });
                QAction *del = menu.addAction(theme().icon("trash", theme().dangerColor()), tr("Delete Permanently"),
                                              this, [this, path, folderLabel] {
                                                  deleteVideosPermanently(videoFilesInFolderRecursive(path), folderLabel);
                                              });
                del->setProperty("destructive", true);
            }
        }
        menu.exec(menuAt);
        return;
    }

    if (inQueue) {
        const QPersistentModelIndex pIndex(index);
        menu.addAction(theme().icon("play", accent), tr("Play"), this, [this, pIndex] {
            if (pIndex.isValid())
                activate(pIndex);
        });
    }

    if (!inQueue) {
        menu.addAction(theme().icon("play-next", accent), tr("Play Next"), this,
                       [this, path] { emit playNextRequested({path}); });
        menu.addSeparator();
    }
    addPlaylistMenu(menu, {path});
    addPinAction(menu, index);
    if (Library::isUrl(path) && !library().streams().contains(path) && m_loc.section == Section::Network) {
        const QString displayName = index.data(Qt::DisplayRole).toString();
        const QString thumb = index.data(ThumbRole).toString();
        menu.addAction(theme().icon("plus", accent), tr("Save to Network"), this, [path, displayName, thumb] {
            library().setStreamInfo(path, displayName, thumb);
            library().addStream(path, displayName);
        });
    }

    if (kind == EntryKind::Video) {
        const bool watched = library().progress(path) >= 0.95;
        menu.addAction(theme().icon(watched ? "eye-off" : "eye", accent),
                       watched ? tr("Mark as unwatched") : tr("Mark as watched"), this,
                       [path, watched] { library().setWatched(path, !watched); });
    }
    if (!Library::isUrl(path))
        menu.addAction(theme().icon("folder", accent), tr("Show in folder"), this, [path] {
            QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
        });
    menu.addAction(theme().icon("info", accent), tr("Info…"), this, [this, path] { emit infoRequested(path); });

    menu.addSeparator();
    if (m_loc.section == Section::Recent || m_loc.section == Section::Home)
        menu.addAction(theme().icon("trash", accent), tr("Remove from recent"), this,
                       [path] { library().removeRecent(path); });
    if (m_loc.section == Section::Playlists && !m_loc.playlist.isEmpty()) {
        const int order = index.data(OrderRole).toInt();
        const QString pl = m_loc.playlist;
        menu.addAction(theme().icon("trash", accent), tr("Remove from playlist"), this,
                       [pl, order] { library().removeFromPlaylist(pl, order); });
    }
    if (m_loc.section == Section::Queue) {
        const int order = index.data(OrderRole).toInt();
        menu.addAction(theme().icon("trash", accent), tr("Remove from queue"), this,
                       [this, order] { emit queueRemoveRequested(order); });
    }
    if (m_loc.section == Section::Network)
        menu.addAction(theme().icon("trash", accent), tr("Forget stream"), this,
                       [path] { library().removeStream(path); });
    if (kind == EntryKind::Audio)
        addLibraryRemovalActions(menu, {path}, index.data(Qt::DisplayRole).toString());
    else if (kind == EntryKind::Video && m_loc.section == Section::Videos && m_loc.videos != "drives" &&
             !Library::isUrl(path)) {
        const QString videoLabel = index.data(Qt::DisplayRole).toString();
        const auto actions = menu.actions();
        if (!actions.isEmpty() && !actions.last()->isSeparator())
            menu.addSeparator();
        menu.addAction(theme().icon("eye-off", accent), tr("Remove from Library"), this,
                       [this, path, videoLabel] { removeVideosFromLibrary({path}, videoLabel); });
        QAction *del = menu.addAction(theme().icon("trash", theme().dangerColor()), tr("Delete Permanently"), this,
                                      [this, path, videoLabel] { deleteVideosPermanently({path}, videoLabel); });
        del->setProperty("destructive", true);
    }
    menu.exec(menuAt);
}

