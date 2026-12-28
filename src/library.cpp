#include "collation.h"
#include "database.h"
#include "datafile.h"
#include "library.h"
#include "disc.h"
#include "musicindex.h"
#include "prefs.h"

#include <QBuffer>
#include <QCollator>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QImageReader>
#include <QSaveFile>
#include <QScopeGuard>
#include <QThreadPool>
#include <QStandardPaths>
#include <QTextStream>
#include <QUrl>
#include <QXmlStreamReader>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

bool Library::isVideoFile(const QString &path) { return locations::isVideo(path); }
bool Library::isAudioFile(const QString &path) { return locations::isAudio(path); }
bool Library::isPlaylistFile(const QString &path) { return locations::isPlaylist(path); }
bool Library::isSubtitleFile(const QString &path) { return locations::isSubtitle(path); }

bool Library::isUrl(const QString &location) { return locations::isUrl(location); }

QString Library::displayName(const QString &location)
{
    if (Disc::isDiscLocation(location))
        return Disc::displayName(location);
    if (isUrl(location)) {
        const QUrl url(location);
        const QString file = url.fileName();
        return file.isEmpty() ? url.host() + url.path() : file;
    }
    const QString path = location.startsWith("file://") ? QUrl(location).toLocalFile() : location;
    return QFileInfo(path).fileName();
}

EntryKind Library::kindFor(const QString &location)
{
    return locations::kindFor(location);
}

Library &Library::instance()
{
    // Heap-allocated so QThreadPool workers (pruneMissing) never outlive a static destructor.
    static Library *lib = new Library;
    return *lib;
}

Library::Library()
{
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(800);
    connect(&m_saveTimer, &QTimer::timeout, this, [this] { save(true); });
    if (QCoreApplication::instance()) {
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &Library::flush);
    }
    load();
    // Once Konos is up: forget positions of files that were deleted.
    QTimer::singleShot(10000, this, &Library::pruneMissing);
}

void Library::flush()
{
    if (m_saveTimer.isActive())
        m_saveTimer.stop();
    if (m_dirty != DirtyNone || !m_pendingMigrationFlag.isEmpty())
        save(false);
}

void Library::reloadFromStorage()
{
    ++m_pruneGen;
    m_saveTimer.stop();
    load();
}

void Library::pruneMissing()
{
    QStringList candidates;
    candidates.reserve(m_positions.size());
    for (auto it = m_positions.constBegin(); it != m_positions.constEnd(); ++it) {
        const QString &loc = it.key();
        if (!isUrl(loc) && !Disc::isDiscLocation(loc) && loc.startsWith('/'))
            candidates << loc;
    }
    if (candidates.isEmpty())
        return;
    const quint64 gen = m_pruneGen;
    QThreadPool::globalInstance()->start([this, candidates, gen] {
        QStringList gone;
        for (const QString &loc : candidates) {
            // Only local files whose folder is still there and non-empty (an empty
            // folder is often an unmounted mountpoint root like /mnt/usb).
            const QFileInfo fi(loc);
            if (!fi.exists()) {
                const QDir parent(fi.absolutePath());
                if (parent.exists() && !parent.isEmpty())
                    gone << loc;
            }
        }
        if (gone.isEmpty())
            return;
        QMetaObject::invokeMethod(this, [this, gone, gen] {
            if (gen != m_pruneGen)
                return;
            int removed = 0;
            for (const QString &loc : gone) {
                if (m_positions.remove(loc) > 0) {
                    m_dirtyPositions.insert(loc);
                    ++removed;
                }
            }
            if (removed)
                markDirty(DirtyPositions);
        }, Qt::QueuedConnection);
    });
}

static QString legacyDataFile()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/library.json");
}

bool Library::loadLegacyJson(const QString &path)
{
    bool readOk = true;
    const QJsonObject root = DataFile::readJson(path, &readOk);
    if (!readOk)
        return false;
    QSet<QString> seenRecent;
    for (const auto &v : root.value("recent").toArray()) {
        const QString s = v.toString();
        if (!s.isEmpty() && !seenRecent.contains(s)) {
            seenRecent.insert(s);
            m_recent << s;
        }
    }
    const QJsonObject pos = root.value("positions").toObject();
    for (auto it = pos.begin(); it != pos.end(); ++it) {
        const QJsonArray a = it.value().toArray();
        m_positions.insert(it.key(), {qint64(a.at(0).toDouble()), qint64(a.at(1).toDouble())});
    }
    for (const auto &v : root.value("playlists").toArray()) {
        const QJsonObject o = v.toObject();
        const QString name = o.value("name").toString();
        QStringList items;
        for (const auto &i : o.value("items").toArray())
            items << i.toString();
        if (!m_playlists.contains(name))
            m_playlistOrder << name;
        m_playlists.insert(name, items);
    }
    for (const auto &v : root.value("streams").toArray())
        m_streams << v.toString();
    const QJsonObject names = root.value("names").toObject();
    for (auto it = names.begin(); it != names.end(); ++it) {
        const QJsonArray a = it.value().toArray();
        m_names.insert(it.key(), {a.at(0).toString(), a.at(1).toString()});
    }
    for (const auto &v : root.value("channelLists").toArray())
        m_channelLists << v.toString();
    for (const auto &v : root.value("podcasts").toArray())
        m_podcasts << v.toString();
    for (const auto &v : root.value("pins").toArray()) {
        const QJsonObject o = v.toObject();
        m_pins << Pin{o.value("kind").toString(), o.value("target").toString(), o.value("name").toString(),
                      o.value("section").toInt()};
    }
    for (const auto &v : root.value("favorites").toArray()) {
        const QJsonObject o = v.toObject();
        m_favorites << Favorite{o.value("kind").toString(), o.value("target").toString(),
                                o.value("name").toString(), o.value("detail").toString(),
                                o.value("art").toString()};
    }
    const QJsonObject meta = root.value("meta").toObject();
    for (auto it = meta.begin(); it != meta.end(); ++it) {
        const QJsonObject o = it.value().toObject();
        m_meta.insert(it.key(), {o.value("title").toString(), o.value("artist").toString(), o.value("art").toString()});
    }
    const QJsonObject visits = root.value("folderVisits").toObject();
    for (auto it = visits.begin(); it != visits.end(); ++it)
        m_folderVisits.insert(it.key(), it.value().toInt());
    return true;
}

void Library::load()
{
    m_recent.clear();
    m_positions.clear();
    m_playlists.clear();
    m_playlistOrder.clear();
    m_streams.clear();
    m_channelLists.clear();
    m_names.clear();
    m_podcasts.clear();
    m_pins.clear();
    m_favorites.clear();
    m_excludedVideos.clear();
    m_meta.clear();
    m_folderVisits.clear();
    m_dirty = DirtyNone;
    m_dirtyPositions.clear();
    m_dirtyMeta.clear();
    m_dirtyFolders.clear();
    m_pendingMigrationFlag.clear();
    m_positionsReset = false;
    m_metaReset = false;
    m_foldersReset = false;

    Database &db = database();
    if (!db.ensureOpen())
        return;

    bool flagOk = false;
    const QString migrated = db.flag(QStringLiteral("migrated_library"), &flagOk);
    if (!flagOk)
        return;
    if (migrated != QLatin1String("1")) {
        const QString legacy = legacyDataFile();
        if (QFile::exists(legacy)) {
            if (!loadLegacyJson(legacy))
                return;
            m_dirty = DirtyAll;
            m_positionsReset = true;
            m_metaReset = true;
            m_foldersReset = true;
            m_pendingMigrationFlag = QStringLiteral("migrated_library");
            save(true);
            return;
        }
        db.setFlag(QStringLiteral("migrated_library"), QStringLiteral("1"));
    }

    {
        Database::Statement st(db, "SELECT location FROM recent ORDER BY ord;");
        while (st.stepRow())
            m_recent << st.text(0);
    }
    {
        Database::Statement st(db, "SELECT location, time_ms, length_ms FROM positions;");
        while (st.stepRow())
            m_positions.insert(st.text(0), {st.int64(1), st.int64(2)});
    }
    {
        Database::Statement st(db, "SELECT name FROM playlists ORDER BY ord;");
        while (st.stepRow()) {
            const QString name = st.text(0);
            m_playlistOrder << name;
            m_playlists.insert(name, {});
        }
    }
    {
        Database::Statement st(db, "SELECT playlist, location FROM playlist_items ORDER BY playlist, ord;");
        while (st.stepRow()) {
            const QString pl = st.text(0);
            if (m_playlists.contains(pl))
                m_playlists[pl] << st.text(1);
        }
    }
    {
        Database::Statement st(db, "SELECT kind, url FROM saved_urls ORDER BY kind, ord;");
        while (st.stepRow()) {
            const QString kind = st.text(0);
            const QString url = st.text(1);
            if (kind == QLatin1String("stream"))
                m_streams << url;
            else if (kind == QLatin1String("channelList"))
                m_channelLists << url;
            else if (kind == QLatin1String("podcast"))
                m_podcasts << url;
        }
    }
    {
        Database::Statement st(db, "SELECT url, title, detail FROM url_names;");
        while (st.stepRow())
            m_names.insert(st.text(0), {st.text(1), st.text(2)});
    }
    {
        Database::Statement st(db, "SELECT kind, target, name, section FROM pins ORDER BY ord;");
        while (st.stepRow())
            m_pins << Pin{st.text(0), st.text(1), st.text(2), st.integer(3)};
    }
    {
        Database::Statement st(db, "SELECT kind, target, name, detail, art FROM favorites ORDER BY ord;");
        while (st.stepRow())
            m_favorites << Favorite{st.text(0), st.text(1), st.text(2), st.text(3), st.text(4)};
    }
    {
        Database::Statement st(db, "SELECT path FROM video_excluded;");
        while (st.stepRow()) {
            const QString p = QDir::cleanPath(st.text(0));
            if (!p.isEmpty())
                m_excludedVideos.insert(p);
        }
    }
    {
        Database::Statement st(db, "SELECT location, title, artist, art FROM media_meta;");
        while (st.stepRow())
            m_meta.insert(st.text(0), {st.text(1), st.text(2), st.text(3)});
    }
    {
        Database::Statement st(db, "SELECT path, count FROM folder_visits;");
        while (st.stepRow())
            m_folderVisits.insert(st.text(0), st.integer(1));
    }
}

void Library::markDirty(unsigned flags, int delayMs)
{
    m_dirty |= flags;
    // If an earlier shorter save is already pending, keep it; otherwise arm delayMs.
    if (m_saveTimer.isActive() && m_saveTimer.remainingTime() <= delayMs)
        return;
    m_saveTimer.start(delayMs);
}

bool Library::save(bool retryOnFail)
{
    if (m_dirty == DirtyNone && m_pendingMigrationFlag.isEmpty())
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

    if (ok && (m_dirty & DirtyRecent)) {
        ok = db.exec("DELETE FROM recent;");
        Database::Statement ins(db, "INSERT OR REPLACE INTO recent(ord, location) VALUES(?1, ?2);");
        for (int i = 0; ok && i < m_recent.size(); ++i) {
            ins.reset();
            ins.bindInt(1, i);
            ins.bindText(2, m_recent.at(i));
            ok = ins.stepDone();
        }
    }

    if (ok && (m_dirty & DirtyPositions)) {
        if (m_positionsReset) {
            ok = db.exec("DELETE FROM positions;");
            Database::Statement ins(
                db, "INSERT OR REPLACE INTO positions(location, time_ms, length_ms) VALUES(?1, ?2, ?3);");
            for (auto it = m_positions.constBegin(); ok && it != m_positions.constEnd(); ++it) {
                ins.reset();
                ins.bindText(1, it.key());
                ins.bindInt64(2, it->first);
                ins.bindInt64(3, it->second);
                ok = ins.stepDone();
            }
        } else {
            Database::Statement ins(
                db, "INSERT OR REPLACE INTO positions(location, time_ms, length_ms) VALUES(?1, ?2, ?3);");
            Database::Statement del(db, "DELETE FROM positions WHERE location = ?1;");
            for (const QString &loc : m_dirtyPositions) {
                if (!ok)
                    break;
                const auto it = m_positions.constFind(loc);
                if (it != m_positions.constEnd()) {
                    ins.reset();
                    ins.bindText(1, loc);
                    ins.bindInt64(2, it->first);
                    ins.bindInt64(3, it->second);
                    ok = ins.stepDone();
                } else {
                    del.reset();
                    del.bindText(1, loc);
                    ok = del.stepDone();
                }
            }
        }
    }

    if (ok && (m_dirty & DirtyPlaylists)) {
        ok = db.exec("DELETE FROM playlist_items;") && db.exec("DELETE FROM playlists;");
        Database::Statement insPl(db, "INSERT INTO playlists(name, ord) VALUES(?1, ?2);");
        Database::Statement insItem(
            db, "INSERT INTO playlist_items(playlist, ord, location) VALUES(?1, ?2, ?3);");
        for (int i = 0; ok && i < m_playlistOrder.size(); ++i) {
            const QString &name = m_playlistOrder.at(i);
            insPl.reset();
            insPl.bindText(1, name);
            insPl.bindInt(2, i);
            ok = insPl.stepDone();
            const QStringList items = m_playlists.value(name);
            for (int j = 0; ok && j < items.size(); ++j) {
                insItem.reset();
                insItem.bindText(1, name);
                insItem.bindInt(2, j);
                insItem.bindText(3, items.at(j));
                ok = insItem.stepDone();
            }
        }
    }

    if (ok && (m_dirty & DirtyStreams)) {
        ok = db.exec("DELETE FROM saved_urls;") && db.exec("DELETE FROM url_names;");
        Database::Statement insUrl(db, "INSERT INTO saved_urls(kind, ord, url) VALUES(?1, ?2, ?3);");
        QSet<QString> activeUrls;
        activeUrls.reserve(m_streams.size() + m_channelLists.size() + m_podcasts.size());
        auto writeUrls = [&insUrl, &activeUrls, &ok](const QString &kind, const QStringList &urls) {
            for (int i = 0; ok && i < urls.size(); ++i) {
                const QString &u = urls.at(i);
                activeUrls.insert(u);
                insUrl.reset();
                insUrl.bindText(1, kind);
                insUrl.bindInt(2, i);
                insUrl.bindText(3, u);
                ok = insUrl.stepDone();
            }
        };
        writeUrls(QStringLiteral("stream"), m_streams);
        writeUrls(QStringLiteral("channelList"), m_channelLists);
        writeUrls(QStringLiteral("podcast"), m_podcasts);

        Database::Statement insName(db, "INSERT OR REPLACE INTO url_names(url, title, detail) VALUES(?1, ?2, ?3);");
        for (auto it = m_names.constBegin(); ok && it != m_names.constEnd(); ++it) {
            if (activeUrls.contains(it.key())) {
                insName.reset();
                insName.bindText(1, it.key());
                insName.bindText(2, it->first);
                insName.bindText(3, it->second);
                ok = insName.stepDone();
            }
        }
    }

    if (ok && (m_dirty & DirtyPins)) {
        ok = db.exec("DELETE FROM pins;");
        Database::Statement ins(db, "INSERT INTO pins(ord, kind, target, name, section) VALUES(?1, ?2, ?3, ?4, ?5);");
        for (int i = 0; ok && i < m_pins.size(); ++i) {
            const Pin &p = m_pins.at(i);
            ins.reset();
            ins.bindInt(1, i);
            ins.bindText(2, p.kind);
            ins.bindText(3, p.target);
            ins.bindText(4, p.name);
            ins.bindInt(5, p.section);
            ok = ins.stepDone();
        }
    }

    if (ok && (m_dirty & DirtyFavorites)) {
        ok = db.exec("DELETE FROM favorites;");
        Database::Statement ins(
            db, "INSERT INTO favorites(ord, kind, target, name, detail, art) VALUES(?1, ?2, ?3, ?4, ?5, ?6);");
        for (int i = 0; ok && i < m_favorites.size(); ++i) {
            const Favorite &f = m_favorites.at(i);
            ins.reset();
            ins.bindInt(1, i);
            ins.bindText(2, f.kind);
            ins.bindText(3, f.target);
            ins.bindText(4, f.name);
            ins.bindText(5, f.detail);
            ins.bindText(6, f.art);
            ok = ins.stepDone();
        }
    }

    if (ok && (m_dirty & DirtyExcludedVideos)) {
        ok = db.exec("DELETE FROM video_excluded;");
        Database::Statement ins(db, "INSERT OR IGNORE INTO video_excluded(path) VALUES(?1);");
        for (const QString &p : m_excludedVideos) {
            if (!ok)
                break;
            ins.reset();
            ins.bindText(1, p);
            ok = ins.stepDone();
        }
    }

    if (ok && (m_dirty & DirtyMeta)) {
        if (m_metaReset) {
            ok = db.exec("DELETE FROM media_meta;");
            Database::Statement ins(
                db, "INSERT OR REPLACE INTO media_meta(location, title, artist, art) VALUES(?1, ?2, ?3, ?4);");
            for (auto it = m_meta.constBegin(); ok && it != m_meta.constEnd(); ++it) {
                ins.reset();
                ins.bindText(1, it.key());
                ins.bindText(2, it->title);
                ins.bindText(3, it->artist);
                ins.bindText(4, it->art);
                ok = ins.stepDone();
            }
        } else {
            Database::Statement ins(
                db, "INSERT OR REPLACE INTO media_meta(location, title, artist, art) VALUES(?1, ?2, ?3, ?4);");
            Database::Statement del(db, "DELETE FROM media_meta WHERE location = ?1;");
            for (const QString &loc : m_dirtyMeta) {
                if (!ok)
                    break;
                const auto it = m_meta.constFind(loc);
                if (it != m_meta.constEnd()) {
                    ins.reset();
                    ins.bindText(1, loc);
                    ins.bindText(2, it->title);
                    ins.bindText(3, it->artist);
                    ins.bindText(4, it->art);
                    ok = ins.stepDone();
                } else {
                    del.reset();
                    del.bindText(1, loc);
                    ok = del.stepDone();
                }
            }
        }
    }

    if (ok && (m_dirty & DirtyFolders)) {
        if (m_foldersReset) {
            ok = db.exec("DELETE FROM folder_visits;");
            Database::Statement ins(db, "INSERT OR REPLACE INTO folder_visits(path, count) VALUES(?1, ?2);");
            for (auto it = m_folderVisits.constBegin(); ok && it != m_folderVisits.constEnd(); ++it) {
                ins.reset();
                ins.bindText(1, it.key());
                ins.bindInt(2, it.value());
                ok = ins.stepDone();
            }
        } else {
            Database::Statement ins(db, "INSERT OR REPLACE INTO folder_visits(path, count) VALUES(?1, ?2);");
            Database::Statement del(db, "DELETE FROM folder_visits WHERE path = ?1;");
            for (const QString &dir : m_dirtyFolders) {
                if (!ok)
                    break;
                const auto it = m_folderVisits.constFind(dir);
                if (it != m_folderVisits.constEnd()) {
                    ins.reset();
                    ins.bindText(1, dir);
                    ins.bindInt(2, it.value());
                    ok = ins.stepDone();
                } else {
                    del.reset();
                    del.bindText(1, dir);
                    ok = del.stepDone();
                }
            }
        }
    }

    if (ok && !m_pendingMigrationFlag.isEmpty())
        ok = db.setFlag(m_pendingMigrationFlag, QStringLiteral("1"));

    if (ok && tx.commit()) {
        m_dirty = DirtyNone;
        m_dirtyPositions.clear();
        m_dirtyMeta.clear();
        m_dirtyFolders.clear();
        m_pendingMigrationFlag.clear();
        m_positionsReset = false;
        m_metaReset = false;
        m_foldersReset = false;
        return true;
    }
    if (retryOnFail)
        m_saveTimer.start(5000);
    return false;
}

QList<LibraryEntry> Library::listFolder(const QString &dir, int filter) const
{
    QList<LibraryEntry> out;
    if (filter == 0 && isVideoExcluded(dir))
        return out;
    QDir d(dir);
    const QFileInfoList infos =
        d.entryInfoList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot | QDir::Readable |
                            (prefs().flag("library/showHidden") ? QDir::Hidden : QDir::Filters()),
                        QDir::DirsFirst);
    for (const QFileInfo &fi : infos) {
        LibraryEntry e;
        e.path = fi.absoluteFilePath();
        e.name = fi.fileName();
        e.modified = fi.lastModified();
        if (fi.isDir()) {
            if (filter == 0 && isVideoExcluded(e.path))
                continue;
            e.kind = EntryKind::Folder;
        } else {
            const QString p = fi.fileName();
            if (isVideoFile(p) && filter != 1) {
                if (filter == 0 && isVideoExcluded(e.path))
                    continue;
                e.kind = EntryKind::Video;
            } else if (isAudioFile(p) && filter != 0) {
                if (filter == 1 && musicIndex().isExcluded(e.path))
                    continue;
                e.kind = EntryKind::Audio;
            } else
                continue;
            e.size = fi.size();
        }
        out << e;
    }
    return out;
}

QStringList Library::mediaInFolder(const QString &dir, int filter) const
{
    struct Item {
        QString path;
        QCollatorSortKey key;
    };
    const QCollator &coll = textCollator();
    QList<Item> items;
    for (const LibraryEntry &e : listFolder(dir, filter))
        if (e.kind != EntryKind::Folder)
            items.append({e.path, coll.sortKey(e.name)});
    std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) { return a.key < b.key; });
    QStringList files;
    files.reserve(items.size());
    for (const Item &it : items)
        files << it.path;
    return files;
}

static QStringList parsePlaylistFile(const QString &path)
{
    QStringList out;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return out;
    const QString base = QFileInfo(path).absolutePath();
    auto resolve = [&](QString line) {
        if (line.startsWith("file://"))
            line = QUrl(line).toLocalFile();
        else if (!Library::isUrl(line) && QFileInfo(line).isRelative())
            line = QDir(base).absoluteFilePath(line);
        if (!line.isEmpty())
            out << line;
    };
    const QString e = locations::suffix(path);
    if (e == "xspf") {
        QXmlStreamReader xml(&f);
        while (!xml.atEnd()) {
            if (xml.readNext() == QXmlStreamReader::StartElement &&
                xml.name().compare(QLatin1String("location"), Qt::CaseInsensitive) == 0) {
                resolve(xml.readElementText().trimmed());
            }
        }
        return out;
    }
    QTextStream in(&f);
    while (!in.atEnd()) {
        QString line = in.readLine().trimmed();
        if (e == "pls") {
            if (!line.startsWith("File", Qt::CaseInsensitive))
                continue;
            line = line.section('=', 1);
        } else if (line.isEmpty() || line.startsWith('#')) {
            continue;
        }
        resolve(line);
    }
    return out;
}

QStringList Library::expand(const QStringList &locations) const
{
    QStringList out;
    for (const QString &loc : locations) {
        const QString path = loc.startsWith("file://") ? QUrl(loc).toLocalFile() : loc;
        const QFileInfo fi(path);
        if (!isUrl(path) && fi.isDir())
            out << mediaInFolder(path);
        else if (!isUrl(path) && isPlaylistFile(path))
            out << parsePlaylistFile(path);
        else
            out << path;
    }
    return out;
}

void Library::addRecent(const QString &location)
{
    if (!prefs().flag("privacy/history"))
        return;
    m_recent.removeAll(location);
    m_recent.prepend(location);
    while (m_recent.size() > 60)
        m_recent.removeLast();
    if (!isUrl(location) && QFileInfo(location).isFile())
        visitFolder(QFileInfo(location).absolutePath());
    markDirty(DirtyRecent);
    emit recentChanged();
}

void Library::setMeta(const QString &location, const Meta &meta)
{
    if (!prefs().flag("privacy/history") || location.isEmpty())
        return;
    const Meta old = m_meta.value(location);
    if (old.title == meta.title && old.artist == meta.artist && old.art == meta.art)
        return;
    m_meta.insert(location, meta);
    m_dirtyMeta.insert(location);
    if (old.art != meta.art)
        Thumbnailer::instance().forget(location);
    // Only what's still in the history is worth keeping.
    if (m_meta.size() > 200) {
        for (auto it = m_meta.begin(); it != m_meta.end();) {
            if (m_recent.contains(it.key())) {
                ++it;
            } else {
                it = m_meta.erase(it);
                m_metaReset = true;
            }
        }
    }
    markDirty(DirtyMeta);
    emit recentChanged();
}

void Library::visitFolder(const QString &dir)
{
    if (!prefs().flag("privacy/history") || dir.isEmpty())
        return;
    const QString clean = QDir::cleanPath(dir);
    ++m_folderVisits[clean];
    m_dirtyFolders.insert(clean);
    markDirty(DirtyFolders);
}

QStringList Library::frequentFolders(int count) const
{
    if (count <= 0 || m_folderVisits.isEmpty())
        return {};
    QList<QPair<int, QString>> ranked;
    ranked.reserve(m_folderVisits.size());
    for (auto it = m_folderVisits.constBegin(); it != m_folderVisits.constEnd(); ++it)
        ranked.append({it.value(), it.key()});
    std::sort(ranked.begin(), ranked.end(), [](const auto &a, const auto &b) {
        return a.first != b.first ? a.first > b.first : a.second < b.second;
    });
    QStringList out;
    out.reserve(count);
    for (const auto &entry : ranked) {
        if (isVideoExcluded(entry.second))
            continue;
        if (QFileInfo(entry.second).isDir()) {
            out << entry.second;
            if (out.size() >= count)
                break;
        }
    }
    return out;
}

void Library::removeRecent(const QString &location)
{
    if (m_recent.removeAll(location) > 0) {
        markDirty(DirtyRecent);
        emit recentChanged();
    }
}

void Library::removeRecents(const QStringList &locations)
{
    bool any = false;
    for (const QString &loc : locations)
        any |= m_recent.removeAll(loc) > 0;
    if (any) {
        markDirty(DirtyRecent);
        emit recentChanged();
    }
}

void Library::clearRecent()
{
    m_recent.clear();
    m_meta.clear();
    m_folderVisits.clear();
    m_metaReset = true;
    m_dirtyMeta.clear();
    m_foldersReset = true;
    m_dirtyFolders.clear();
    markDirty(DirtyRecent | DirtyMeta | DirtyFolders);
    emit recentChanged();
}

void Library::forgetLocations(const QStringList &locations)
{
    if (locations.isEmpty())
        return;
    QSet<QString> drop;
    bool droppedAudio = false;
    for (const QString &loc : locations) {
        if (loc.isEmpty())
            continue;
        drop.insert(loc);
        drop.insert(QDir::cleanPath(loc));
        if (isAudioFile(loc))
            droppedAudio = true;
    }
    if (drop.isEmpty())
        return;

    auto matches = [&drop](const QString &p) { return drop.contains(p) || drop.contains(QDir::cleanPath(p)); };
    auto matchesOrUnder = [&drop](const QString &p) {
        const QString clean = QDir::cleanPath(p);
        if (drop.contains(p) || drop.contains(clean))
            return true;
        for (const QString &d : drop) {
            if (!d.isEmpty() && clean.startsWith(d + QLatin1Char('/')))
                return true;
        }
        return false;
    };

    bool any = false, recentDirty = false, posDirty = false, metaDirty = false, plDirty = false, pinsDirty = false,
         favDirty = false, foldersDirty = false;

    for (auto it = m_folderVisits.begin(); it != m_folderVisits.end();) {
        if (matchesOrUnder(it.key())) {
            m_dirtyFolders.insert(it.key());
            it = m_folderVisits.erase(it);
            foldersDirty = any = true;
        } else {
            ++it;
        }
    }

    for (auto it = m_recent.begin(); it != m_recent.end();) {
        if (matches(*it)) {
            it = m_recent.erase(it);
            recentDirty = any = true;
        } else {
            ++it;
        }
    }
    for (auto it = m_positions.begin(); it != m_positions.end();) {
        if (matches(it.key())) {
            m_dirtyPositions.insert(it.key());
            it = m_positions.erase(it);
            posDirty = any = true;
        } else {
            ++it;
        }
    }
    for (auto it = m_meta.begin(); it != m_meta.end();) {
        if (matches(it.key())) {
            m_dirtyMeta.insert(it.key());
            it = m_meta.erase(it);
            metaDirty = any = true;
        } else {
            ++it;
        }
    }
    for (auto it = m_playlists.begin(); it != m_playlists.end(); ++it) {
        QStringList &items = it.value();
        for (auto jt = items.begin(); jt != items.end();) {
            if (matches(*jt)) {
                jt = items.erase(jt);
                plDirty = any = true;
            } else {
                ++jt;
            }
        }
    }
    // Collect remaining music group keys only when audio locations were actually dropped
    // (removing videos must never prune music favorites/pins when MusicIndex is unloaded).
    bool needMusicSets = false;
    if (droppedAudio) {
        for (const Pin &p : m_pins) {
            if (p.kind == QLatin1String("music")) {
                needMusicSets = true;
                break;
            }
        }
        if (!needMusicSets) {
            for (const Favorite &f : m_favorites) {
                if (f.kind == QLatin1String("album") || f.kind == QLatin1String("artist")) {
                    needMusicSets = true;
                    break;
                }
            }
        }
    }
    QHash<QString, QString> albumCovers, artistCovers, albumArtistCovers;
    QSet<QString> artists, albumArtists, genres;
    if (needMusicSets) {
        for (const MusicIndex::Group &g : musicIndex().groups(MusicIndex::Album))
            albumCovers.insert(g.key, g.cover);
        for (const MusicIndex::Group &g : musicIndex().groups(MusicIndex::Artist)) {
            artists.insert(g.key);
            artistCovers.insert(g.key, g.cover);
        }
        for (const MusicIndex::Group &g : musicIndex().groups(MusicIndex::AlbumArtist)) {
            albumArtists.insert(g.key);
            albumArtistCovers.insert(g.key, g.cover);
        }
        for (const MusicIndex::Group &g : musicIndex().groups(MusicIndex::Genre))
            genres.insert(g.key);
    }

    for (auto it = m_pins.begin(); it != m_pins.end();) {
        bool stale = false;
        if ((it->kind == "file" && matches(it->target)) || (it->kind == "folder" && matchesOrUnder(it->target))) {
            stale = true;
        } else if (droppedAudio && it->kind == "music") {
            QString view, rawGroup, rawAlbum;
            parseMusicPinTarget(it->target, &view, &rawGroup, &rawAlbum);
            const QString group = rawGroup.startsWith(QLatin1String("g:")) ? rawGroup.mid(2) : rawGroup;
            const QString album = rawAlbum.startsWith(QLatin1String("a:")) ? rawAlbum.mid(2) : rawAlbum;
            if (!album.isEmpty() && !albumCovers.contains(album))
                stale = true;
            else if (!group.isEmpty() && view == QLatin1String("albums") && !albumCovers.contains(group))
                stale = true;
            else if (!group.isEmpty() && view == QLatin1String("artists") && !albumArtists.contains(group) &&
                     !artists.contains(group))
                stale = true;
            else if (!group.isEmpty() && view == QLatin1String("genres") && !genres.contains(group))
                stale = true;
        }
        if (stale) {
            it = m_pins.erase(it);
            pinsDirty = any = true;
        } else {
            ++it;
        }
    }
    for (auto it = m_favorites.begin(); it != m_favorites.end();) {
        if (it->kind == "album") {
            if (!droppedAudio) {
                ++it;
                continue;
            }
            const QString coverTrack = albumCovers.value(it->target);
            if (coverTrack.isEmpty()) {
                it = m_favorites.erase(it);
                favDirty = any = true;
            } else {
                if (matches(it->art)) {
                    it->art = coverTrack;
                    favDirty = any = true;
                }
                ++it;
            }
        } else if (it->kind == "artist") {
            if (!droppedAudio) {
                ++it;
                continue;
            }
            if (!albumArtists.contains(it->target) && !artists.contains(it->target)) {
                it = m_favorites.erase(it);
                favDirty = any = true;
            } else {
                if (matches(it->art)) {
                    const QString cover = albumArtistCovers.value(it->target);
                    it->art = !cover.isEmpty() ? cover : artistCovers.value(it->target);
                    favDirty = any = true;
                }
                ++it;
            }
        } else if (matches(it->target)) {
            it = m_favorites.erase(it);
            favDirty = any = true;
        } else {
            ++it;
        }
    }

    if (!any)
        return;
    unsigned flags = DirtyNone;
    if (recentDirty)
        flags |= DirtyRecent;
    if (posDirty)
        flags |= DirtyPositions;
    if (metaDirty)
        flags |= DirtyMeta;
    if (plDirty)
        flags |= DirtyPlaylists;
    if (pinsDirty)
        flags |= DirtyPins;
    if (favDirty)
        flags |= DirtyFavorites;
    if (foldersDirty)
        flags |= DirtyFolders;
    markDirty(flags);
    if (recentDirty || foldersDirty)
        emit recentChanged();
    if (posDirty)
        emit positionsChanged();
    if (plDirty)
        emit playlistsChanged();
    if (pinsDirty)
        emit pinsChanged();
    if (favDirty)
        emit favoritesChanged();
}

qint64 Library::resumeTime(const QString &location) const
{
    return m_positions.value(location).first;
}

double Library::progress(const QString &location) const
{
    const auto p = m_positions.value(location);
    return p.second > 0 ? qBound(0.0, double(p.first) / double(p.second), 1.0) : 0.0;
}

void Library::setPosition(const QString &location, qint64 timeMs, qint64 lengthMs)
{
    if (!prefs().flag("privacy/positions") || lengthMs <= 0)
        return;
    // Paused, or the same spot as last time: nothing to save or redraw.
    if (const auto it = m_positions.constFind(location);
        it != m_positions.cend() && qAbs(it->first - timeMs) < 1000 && it->second == lengthMs)
        return;
    m_positions.insert(location, {timeMs, lengthMs});
    m_dirtyPositions.insert(location);
    markDirty(DirtyPositions, 2000); // WAL row upsert; flushed immediately on quit
    emit positionsChanged();
}

void Library::setWatched(const QString &location, bool watched)
{
    const qint64 len = qMax<qint64>(1, m_positions.value(location).second);
    m_positions.insert(location, {watched ? len : 0, len});
    m_dirtyPositions.insert(location);
    markDirty(DirtyPositions);
    emit positionsChanged();
}

void Library::clearPositions()
{
    m_positions.clear();
    m_positionsReset = true;
    m_dirtyPositions.clear();
    markDirty(DirtyPositions);
    emit positionsChanged();
}

QStringList Library::playlistNames() const
{
    return m_playlistOrder;
}

QString Library::createPlaylist(const QString &name)
{
    QString unique = name.trimmed().isEmpty() ? tr("New playlist") : name.trimmed();
    const QString base = unique;
    for (int i = 2; m_playlists.contains(unique); ++i)
        unique = QString("%1 %2").arg(base).arg(i);
    m_playlists.insert(unique, {});
    m_playlistOrder << unique;
    markDirty(DirtyPlaylists);
    emit playlistsChanged();
    return unique;
}

void Library::renamePlaylist(const QString &from, const QString &to)
{
    const QString name = to.trimmed();
    if (!m_playlists.contains(from) || name.isEmpty() || m_playlists.contains(name))
        return;
    m_playlists.insert(name, m_playlists.take(from));
    m_playlistOrder[m_playlistOrder.indexOf(from)] = name;
    bool pinChanged = false;
    for (Pin &p : m_pins) // pinned playlists follow the new name
        if (p.kind == "playlist" && p.target == from) {
            p.target = name;
            p.name = name;
            pinChanged = true;
            emit pinsChanged();
        }
    markDirty(DirtyPlaylists | (pinChanged ? DirtyPins : DirtyNone));
    emit playlistsChanged();
}

void Library::deletePlaylist(const QString &name)
{
    m_playlists.remove(name);
    m_playlistOrder.removeAll(name);
    unpin("playlist", name);
    markDirty(DirtyPlaylists);
    emit playlistsChanged();
}

void Library::addToPlaylist(const QString &name, const QStringList &items)
{
    if (!m_playlists.contains(name))
        return;
    m_playlists[name] << items;
    markDirty(DirtyPlaylists);
    emit playlistsChanged();
}

void Library::removeFromPlaylist(const QString &name, int index)
{
    if (!m_playlists.contains(name) || index < 0 || index >= m_playlists[name].size())
        return;
    m_playlists[name].removeAt(index);
    markDirty(DirtyPlaylists);
    emit playlistsChanged();
}

void Library::removeFromPlaylist(const QString &name, const QList<int> &indices)
{
    if (!m_playlists.contains(name) || indices.isEmpty())
        return;
    QList<int> sorted = indices;
    std::sort(sorted.begin(), sorted.end(), std::greater<int>());
    auto &items = m_playlists[name];
    bool any = false;
    int last = -1;
    for (int idx : sorted) {
        if (idx == last || idx < 0 || idx >= items.size())
            continue;
        last = idx;
        items.removeAt(idx);
        any = true;
    }
    if (any) {
        markDirty(DirtyPlaylists);
        emit playlistsChanged();
    }
}

void Library::addStream(const QString &url, const QString &name)
{
    m_streams.removeAll(url);
    m_streams.prepend(url);
    if (!name.isEmpty())
        m_names[url].first = name;
    markDirty(DirtyStreams);
    emit streamsChanged();
}

void Library::addChannelList(const QString &url, const QString &name)
{
    m_channelLists.removeAll(url);
    m_channelLists.prepend(url);
    if (!name.isEmpty())
        m_names[url].first = name;
    markDirty(DirtyStreams);
    emit streamsChanged();
}

void Library::removeChannelList(const QString &url)
{
    m_channelLists.removeAll(url);
    markDirty(DirtyStreams);
    emit streamsChanged();
}

void Library::addPodcast(const QString &feedUrl, const QString &name)
{
    if (!m_podcasts.contains(feedUrl))
        m_podcasts.append(feedUrl);
    if (!name.isEmpty())
        m_names[feedUrl].first = name;
    markDirty(DirtyStreams);
    emit streamsChanged();
}

void Library::removePodcast(const QString &feedUrl)
{
    m_podcasts.removeAll(feedUrl);
    markDirty(DirtyStreams);
    emit streamsChanged();
}

void Library::setStreamInfo(const QString &url, const QString &name, const QString &image)
{
    const QPair<QString, QString> info{name, image.isEmpty() ? m_names.value(url).second : image};
    if (m_names.value(url) == info)
        return;
    m_names.insert(url, info);
    markDirty(DirtyStreams);
}

bool Library::isPinned(const QString &kind, const QString &target) const
{
    return m_pins.contains(Pin{kind, target, {}, 0});
}

void Library::pin(const Pin &pin)
{
    if (m_pins.contains(pin))
        return;
    m_pins.append(pin);
    markDirty(DirtyPins);
    emit pinsChanged();
}

void Library::unpin(const QString &kind, const QString &target)
{
    if (m_pins.removeAll(Pin{kind, target, {}, 0}) == 0)
        return;
    markDirty(DirtyPins);
    emit pinsChanged();
}

void Library::movePin(int from, int to)
{
    if (from < 0 || from >= m_pins.size() || to < 0 || to >= m_pins.size() || from == to)
        return;
    m_pins.move(from, to);
    markDirty(DirtyPins);
    emit pinsChanged();
}

bool Library::isFavorite(const QString &kind, const QString &target) const
{
    return m_favorites.contains(Favorite{kind, target, {}, {}, {}});
}

void Library::addFavorite(const Favorite &favorite)
{
    if (favorite.target.isEmpty() || m_favorites.contains(favorite))
        return;
    m_favorites.append(favorite);
    markDirty(DirtyFavorites);
    emit favoritesChanged();
}

void Library::removeFavorite(const QString &kind, const QString &target)
{
    if (m_favorites.removeAll(Favorite{kind, target, {}, {}, {}}) == 0)
        return;
    markDirty(DirtyFavorites);
    emit favoritesChanged();
}

void Library::excludeVideoPaths(const QStringList &paths)
{
    bool any = false;
    for (const QString &raw : paths) {
        if (raw.isEmpty() || isUrl(raw))
            continue;
        const QString clean = QDir::cleanPath(raw);
        if (!clean.isEmpty() && !m_excludedVideos.contains(clean)) {
            m_excludedVideos.insert(clean);
            any = true;
        }
    }
    if (!any)
        return;
    markDirty(DirtyExcludedVideos);
    emit excludedVideosChanged();
}

bool Library::isVideoExcluded(const QString &path) const
{
    if (m_excludedVideos.isEmpty() || path.isEmpty())
        return false;
    QString cur = QDir::cleanPath(path);
    while (!cur.isEmpty()) {
        if (m_excludedVideos.contains(cur))
            return true;
        const qsizetype slash = cur.lastIndexOf(QLatin1Char('/'));
        if (slash <= 0)
            break;
        cur.truncate(slash);
    }
    return false;
}

void Library::clearExcludedVideos()
{
    if (m_excludedVideos.isEmpty())
        return;
    m_excludedVideos.clear();
    markDirty(DirtyExcludedVideos);
    emit excludedVideosChanged();
}

void Library::removeStream(const QString &url)
{
    m_streams.removeAll(url);
    markDirty(DirtyStreams);
    emit streamsChanged();
}

void Library::parseMusicPinTarget(const QString &target, QString *viewOut, QString *groupOut, QString *albumOut)
{
    QString view, group, album;
    if (target.contains(QChar('\x1f'))) {
        const QStringList parts = target.split(QChar('\x1f'));
        view = parts.value(0);
        group = parts.value(1);
        album = parts.value(2);
    } else {
        const QStringList parts = target.split(QChar('\n'));
        view = parts.value(0);
        if (view == QLatin1String("albums") && parts.size() >= 3) {
            group = parts.mid(1).join(QChar('\n'));
        } else if (view == QLatin1String("artists") && parts.size() >= 4) {
            group = parts.value(1);
            album = parts.mid(2).join(QChar('\n'));
        } else {
            group = parts.value(1);
            album = parts.value(2);
        }
    }
    if (viewOut)
        *viewOut = view;
    if (groupOut)
        *groupOut = group;
    if (albumOut)
        *albumOut = album;
}

// ---------------------------------------------------------------------------
// Thumbnailer

Thumbnailer &Thumbnailer::instance()
{
    // Heap-allocated so QThreadPool workers never outlive a static destructor.
    static Thumbnailer *t = new Thumbnailer;
    return *t;
}

Thumbnailer::Thumbnailer()
    : m_cacheDir(QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/thumbs"))
{
    // 128 MB holds ~320+ thumbnails at 320px (zero eviction thrashing on ultrawide grids).
    m_memory.setMaxCost(128 * 1024);
    QDir().mkpath(m_cacheDir);
}

static QString folderCover(const QString &dir)
{
    static const QStringList names = {"poster.jpg", "poster.png", "poster.webp", "Poster.jpg",
                                      "cover.jpg", "cover.png", "cover.webp", "folder.jpg", "folder.png",
                                      "folder.webp", "front.jpg", "front.png", "Cover.jpg", "Folder.jpg",
                                      "AlbumArt.jpg", "albumart.jpg"};
    for (const QString &n : names) {
        const QString p = dir + "/" + n;
        if (QFile::exists(p))
            return p;
    }
    return {};
}

QString Thumbnailer::folderArtCacheFile(const QString &folderPath)
{
    const QString clean = QDir::cleanPath(folderPath);
    if (clean.isEmpty())
        return {};
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/folderart");
    const QString hash = QString::fromLatin1(QCryptographicHash::hash(clean.toUtf8(), QCryptographicHash::Md5).toHex());
    return dir + QLatin1Char('/') + hash + QStringLiteral(".user.jpg");
}

bool Thumbnailer::hasCustomFolderArt(const QString &folderPath)
{
    const QString file = folderArtCacheFile(folderPath);
    return !file.isEmpty() && QFile::exists(file);
}

void Thumbnailer::setFolderArt(const QString &folderPath, const QByteArray &imageData, bool saveLocalPoster,
                               std::function<void(const QString &error)> done)
{
    const QString clean = QDir::cleanPath(folderPath);
    const QString cacheFile = folderArtCacheFile(clean);
    if (clean.isEmpty() || cacheFile.isEmpty() || imageData.isEmpty()) {
        if (done)
            done(tr("That isn't a picture Konos can read."));
        return;
    }
    quint64 gen = 0;
    {
        QMutexLocker lock(&m_folderArtMutex);
        gen = ++m_folderArtGen[clean];
    }
    QThreadPool::globalInstance()->start([this, folderPath, clean, cacheFile, imageData, saveLocalPoster, gen, done] {
        QBuffer inBuf;
        inBuf.setData(imageData);
        inBuf.open(QIODevice::ReadOnly);
        QImageReader reader(&inBuf);
        reader.setAutoTransform(true);
        const QSize full = reader.size();
        if (full.isValid() && (full.width() > 1000 || full.height() > 1000))
            reader.setScaledSize(full.scaled(1000, 1000, Qt::KeepAspectRatio));
        const QImage image = reader.read();
        if (image.isNull()) {
            QMetaObject::invokeMethod(this, [done] {
                if (done)
                    done(tr("That isn't a picture Konos can read."));
            }, Qt::QueuedConnection);
            return;
        }
        QByteArray encoded;
        QBuffer buf(&encoded);
        buf.open(QIODevice::WriteOnly);
        if (!image.save(&buf, "JPG", 90)) {
            QMetaObject::invokeMethod(this, [done] {
                if (done)
                    done(tr("Couldn't save the picture."));
            }, Qt::QueuedConnection);
            return;
        }
        const QString localPoster = clean + QStringLiteral("/poster.jpg");
        QString error;
        bool stale = false;
        {
            QMutexLocker lock(&m_folderArtMutex);
            if (m_folderArtGen.value(clean) != gen) {
                stale = true;
            } else {
                QDir().mkpath(QFileInfo(cacheFile).absolutePath());
                if (!DataFile::write(cacheFile, encoded)) {
                    error = tr("Couldn't save the picture.");
                } else if (saveLocalPoster) {
                    if (!DataFile::write(localPoster, encoded))
                        error = tr("Saved box art in cache, but couldn't write poster.jpg in the folder.");
                }
            }
        }
        if (stale)
            return;
        QMetaObject::invokeMethod(this, [this, folderPath, clean, cacheFile, localPoster, saveLocalPoster, error, done] {
            forget(cacheFile);
            if (saveLocalPoster)
                forget(localPoster);
            forget(folderPath);
            if (clean != folderPath)
                forget(clean);
            emit ready(folderPath);
            if (clean != folderPath)
                emit ready(clean);
            if (done)
                done(error);
        }, Qt::QueuedConnection);
    });
}

void Thumbnailer::clearFolderArt(const QString &folderPath)
{
    const QString clean = QDir::cleanPath(folderPath);
    const QString cacheFile = folderArtCacheFile(clean);
    {
        QMutexLocker lock(&m_folderArtMutex);
        ++m_folderArtGen[clean];
        if (!cacheFile.isEmpty())
            QFile::remove(cacheFile);
    }
    if (!cacheFile.isEmpty())
        forget(cacheFile);
    forget(folderPath);
    if (clean != folderPath)
        forget(clean);
    emit ready(folderPath);
    if (clean != folderPath)
        emit ready(clean);
}

struct ScaledKey {
    qint64 cacheKey;
    int width;
    int height;
    int dprPct;
    int mode;
    bool operator==(const ScaledKey &o) const
    {
        return cacheKey == o.cacheKey && width == o.width && height == o.height && dprPct == o.dprPct &&
               mode == o.mode;
    }
};

static size_t qHash(const ScaledKey &k, size_t seed = 0)
{
    return qHashMulti(seed, k.cacheKey, k.width, k.height, k.dprPct, k.mode);
}

static QCache<ScaledKey, QPixmap> &scaledCache()
{
    static QCache<ScaledKey, QPixmap> cache(64 * 1024); // KB
    return cache;
}

void Thumbnailer::trimScaledCache()
{
    scaledCache().clear();
}

void Thumbnailer::forget(const QString &path)
{
    m_memory.remove(path);
    const QString alias = m_alias.take(path);
    if (!alias.isEmpty())
        m_memory.remove(alias);
    m_failed.remove(path);
    m_loading.remove(path);
    m_loadQueue.removeAll(path);
    m_pending.remove(path);
    m_queue.removeAll(path);
    // Defer stale disk removal to the next worker load for this path so an
    // immediate forget()+get() (e.g. Resync) never races against file deletion.
    m_skipDiskCache.insert(path);
    // Only invalidate in-flight loads for this specific path, not every thumbnail.
    QMutexLocker lock(&m_pathEpochMutex);
    m_pathEpoch[path] = m_pathEpoch.value(path) + 1;
}

namespace {
enum LoadResult { Loaded, NoSource, Failed };

// A picture at most 320 pixels across: crisp on library tiles (even at HiDPI)
// while using less than half the RAM of 480px covers.
QImage readScaled(const QString &file)
{
    QImageReader reader(file);
    reader.setAutoTransform(true);
    const QSize full = reader.size();
    if (full.isValid() && (full.width() > 320 || full.height() > 320))
        reader.setScaledSize(full.scaled(320, 320, Qt::KeepAspectRatio));
    return reader.read();
}
} // namespace

QPixmap Thumbnailer::get(const QString &path)
{
    if (QPixmap *pm = m_memory.object(path))
        return *pm;
    if (const auto ait = m_alias.constFind(path); ait != m_alias.constEnd()) {
        if (QPixmap *pm = m_memory.object(*ait))
            return *pm;
    }
    // Fast-path: all tracks of an album share the same canonical art file in m_memory
    // (and identical cacheKey() in scaledCache()), cutting RAM & decodes by ~10x.
    if (Library::isAudioFile(path) && !m_skipDiskCache.contains(path)) {
        const QString metaArt = library().meta(path).art;
        if (!metaArt.isEmpty()) {
            if (QPixmap *pm = m_memory.object(metaArt)) {
                m_alias.insert(path, metaArt);
                return *pm;
            }
        }
        if (const MusicIndex::Track *t = musicIndex().track(path); t && !t->art.isEmpty()) {
            if (QPixmap *pm = m_memory.object(t->art)) {
                m_alias.insert(path, t->art);
                return *pm;
            }
        }
    }
    if (m_failed.contains(path) || m_pending.contains(path) || m_loading.contains(path))
        return {};
    m_loading.insert(path);
    m_loadQueue.enqueue(path);
    pumpLoads();
    return {};
}

void Thumbnailer::pumpLoads()
{
    constexpr int kMaxConcurrentLoads = 6;
    while (m_loadRunning < kMaxConcurrentLoads && !m_loadQueue.isEmpty()) {
        const QString path = m_loadQueue.dequeue();
        if (!m_loading.contains(path))
            continue;
        QString metaArt, trackArt;
        if (Library::isAudioFile(path)) {
            metaArt = library().meta(path).art;
            if (const MusicIndex::Track *t = musicIndex().track(path))
                trackArt = t->art;
        }
        const bool skipDisk = m_skipDiskCache.remove(path);
        const quint64 epoch = m_epoch.load(std::memory_order_acquire);
        quint64 pathEpoch = 0;
        {
            QMutexLocker lock(&m_pathEpochMutex);
            pathEpoch = m_pathEpoch.value(path);
        }
        const QString cacheDir = m_cacheDir;
        ++m_loadRunning;
        QThreadPool::globalInstance()->start([this, path, metaArt, trackArt, cacheDir, skipDisk, epoch, pathEpoch] {
            static const QSet<QString> kImageExt = {"jpg", "jpeg", "png", "webp"};
            const QFileInfo fi(path);
            QString source;
            if (fi.isDir()) {
                // User-chosen box art takes precedence, then local poster/cover files
                // (and one level down for artist/series folders).
                const QString custom = Thumbnailer::folderArtCacheFile(path);
                if (!custom.isEmpty() && QFile::exists(custom))
                    source = custom;
                if (source.isEmpty())
                    source = folderCover(path);
                const QFileInfoList subs =
                    source.isEmpty() ? QDir(path).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)
                                     : QFileInfoList();
                for (int i = 0; i < qMin<qsizetype>(subs.size(), 4) && source.isEmpty(); ++i)
                    source = folderCover(subs[i].absoluteFilePath());
            } else if (kImageExt.contains(fi.suffix().toLower())) {
                source = path; // a picture already (e.g. an artist image)
            } else if (Library::isAudioFile(path)) {
                source = !metaArt.isEmpty() && QFile::exists(metaArt)     ? metaArt
                         : !trackArt.isEmpty() && QFile::exists(trackArt) ? trackArt
                                                                          : folderCover(fi.absolutePath());
            }
            QImage image;
            int result;
            if (!source.isEmpty()) {
                image = readScaled(source);
                result = image.isNull() ? Failed : Loaded;
            } else if (fi.isDir()) {
                result = Failed;
            } else {
                const QByteArray key = path.toUtf8() + QByteArray::number(fi.lastModified().toSecsSinceEpoch());
                const QString cached = cacheDir + QLatin1Char('/') +
                                       QString::fromLatin1(QCryptographicHash::hash(key, QCryptographicHash::Md5).toHex()) +
                                       QStringLiteral(".jpg");
                if (skipDisk) {
                    QFile::remove(cached);
                    result = NoSource;
                } else if (QFile::exists(cached)) {
                    image = QImage(cached); // an empty marker means it couldn't be made
                    result = image.isNull() ? Failed : Loaded;
                } else {
                    result = NoSource; // decode a representative frame in-process with libav
                }
            }
            QMetaObject::invokeMethod(this, [this, path, source, image, result, skipDisk, epoch, pathEpoch] {
                --m_loadRunning;
                quint64 curPathEpoch = 0;
                {
                    QMutexLocker lock(&m_pathEpochMutex);
                    curPathEpoch = m_pathEpoch.value(path);
                }
                if (epoch == m_epoch.load(std::memory_order_acquire) && pathEpoch == curPathEpoch)
                    loaded(path, source, image, result, skipDisk);
                pumpLoads();
            }, Qt::QueuedConnection);
        });
    }
}

void Thumbnailer::loaded(const QString &path, const QString &source, const QImage &image, int result, bool forceRefresh)
{
    m_loading.remove(path);
    if (result == Loaded) {
        if (!source.isEmpty() && source != path) {
            if (m_alias.size() > 8192)
                m_alias.clear();
            m_alias.insert(path, source);
            if (forceRefresh || !m_memory.contains(source))
                insert(source, QPixmap::fromImage(image));
        } else {
            insert(path, QPixmap::fromImage(image));
        }
        emit ready(path);
    } else if (result == NoSource && !Library::isUrl(path)) {
        m_pending.insert(path);
        m_queue.enqueue(path);
        pump();
    } else {
        m_failed.insert(path);
    }
}

void Thumbnailer::insert(const QString &path, const QPixmap &pm)
{
    // Cost in KB, so the cache holds a size rather than a count.
    m_memory.insert(path, new QPixmap(pm), qMax<qsizetype>(1, qsizetype(pm.width()) * pm.height() * 4 / 1024));
}

QPixmap Thumbnailer::scaled(const QPixmap &pm, const QSize &size, qreal dpr, Qt::AspectRatioMode mode)
{
    if (pm.isNull() || size.isEmpty())
        return pm;
    auto &cache = scaledCache();
    const QSize px = (QSizeF(size) * dpr).toSize();
    const ScaledKey key{pm.cacheKey(), px.width(), px.height(), qRound(dpr * 100.0), int(mode)};
    if (QPixmap *hit = cache.object(key))
        return *hit;
    QPixmap out = pm.scaled(px, mode, Qt::SmoothTransformation);
    if (mode == Qt::KeepAspectRatioByExpanding) // crop to the middle
        out = out.copy((out.width() - px.width()) / 2, (out.height() - px.height()) / 2, px.width(), px.height());
    out.setDevicePixelRatio(dpr);
    cache.insert(key, new QPixmap(out), qMax(1, out.width() * out.height() * 4 / 1024));
    return out;
}

QImage Thumbnailer::extractVideoFrame(const QString &path, int maxWidth)
{
    if (path.isEmpty() || maxWidth < 16)
        return {};
    AVFormatContext *fmt = nullptr;
    AVCodecContext *ctx = nullptr;
    SwsContext *sws = nullptr;
    AVPacket *pkt = nullptr;
    AVFrame *frame = nullptr;
    auto cleanup = qScopeGuard([&] {
        sws_freeContext(sws);
        av_frame_free(&frame);
        av_packet_free(&pkt);
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
    });

    const QByteArray encoded = QFile::encodeName(path);
    if (avformat_open_input(&fmt, encoded.constData(), nullptr, nullptr) != 0)
        return {};
    if (avformat_find_stream_info(fmt, nullptr) < 0)
        return {};

    int videoStream = -1;
    const AVCodec *codec = nullptr;
    int attachedPic = -1;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        AVStream *s = fmt->streams[i];
        if (s->codecpar->codec_type != AVMEDIA_TYPE_VIDEO)
            continue;
        if (s->disposition & AV_DISPOSITION_ATTACHED_PIC) {
            if (attachedPic < 0 && s->attached_pic.data && s->attached_pic.size > 0)
                attachedPic = int(i);
            continue;
        }
        if (videoStream < 0) {
            if (const AVCodec *c = avcodec_find_decoder(s->codecpar->codec_id)) {
                videoStream = int(i);
                codec = c;
            }
        }
    }

    // Audio / container with an embedded cover picture and no real video stream.
    if (videoStream < 0) {
        if (attachedPic >= 0) {
            const AVPacket &pic = fmt->streams[attachedPic]->attached_pic;
            QBuffer buf;
            buf.setData(QByteArray::fromRawData(reinterpret_cast<const char *>(pic.data), pic.size));
            buf.open(QIODevice::ReadOnly);
            QImageReader reader(&buf);
            reader.setAutoTransform(true);
            const QSize full = reader.size();
            if (full.isValid() && (full.width() > maxWidth || full.height() > maxWidth))
                reader.setScaledSize(full.scaled(maxWidth, maxWidth, Qt::KeepAspectRatio));
            return reader.read();
        }
        return {};
    }

    for (unsigned i = 0; i < fmt->nb_streams; ++i)
        if (int(i) != videoStream)
            fmt->streams[i]->discard = AVDISCARD_ALL;

    ctx = avcodec_alloc_context3(codec);
    if (!ctx || avcodec_parameters_to_context(ctx, fmt->streams[videoStream]->codecpar) < 0)
        return {};
    ctx->thread_count = 2;
    if (avcodec_open2(ctx, codec, nullptr) < 0)
        return {};
    pkt = av_packet_alloc();
    frame = av_frame_alloc();
    if (!pkt || !frame)
        return {};

    AVStream *st = fmt->streams[videoStream];
    const int64_t baseTs = st->start_time != AV_NOPTS_VALUE ? st->start_time : 0;
    qint64 seekMs = 2000;
    if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) {
        const qint64 durMs = fmt->duration / (AV_TIME_BASE / 1000);
        seekMs = durMs < 4000 ? 0 : qBound(qint64(2000), durMs * 12 / 100, qint64(600000));
    }

    auto decodeFirstFrame = [&](qint64 atMs) -> bool {
        if (st->time_base.num > 0 && st->time_base.den > 0) {
            const int64_t targetTs = baseTs + av_rescale_q(atMs, AVRational{1, 1000}, st->time_base);
            av_seek_frame(fmt, videoStream, targetTs, AVSEEK_FLAG_BACKWARD);
        }
        avcodec_flush_buffers(ctx);
        int videoPackets = 0;
        int totalPackets = 0;
        while (videoPackets < 96 && totalPackets < 2000 && av_read_frame(fmt, pkt) >= 0) {
            ++totalPackets;
            if (pkt->stream_index != videoStream) {
                av_packet_unref(pkt);
                continue;
            }
            ++videoPackets;
            const int sent = avcodec_send_packet(ctx, pkt);
            av_packet_unref(pkt);
            if (sent < 0 && sent != AVERROR(EAGAIN))
                break;
            while (avcodec_receive_frame(ctx, frame) == 0) {
                if (frame->width > 0 && frame->height > 0)
                    return true;
                av_frame_unref(frame);
            }
        }
        avcodec_send_packet(ctx, nullptr);
        while (avcodec_receive_frame(ctx, frame) == 0) {
            if (frame->width > 0 && frame->height > 0)
                return true;
            av_frame_unref(frame);
        }
        return false;
    };

    bool gotFrame = decodeFirstFrame(seekMs);
    if (!gotFrame && seekMs > 0)
        gotFrame = decodeFirstFrame(0);
    if (!gotFrame)
        return {};

    AVRational sar = frame->sample_aspect_ratio;
    if (sar.num <= 0 || sar.den <= 0)
        sar = st->sample_aspect_ratio;
    double displayW = double(frame->width);
    if (sar.num > 0 && sar.den > 0 && sar.num != sar.den)
        displayW = displayW * double(sar.num) / double(sar.den);
    const double aspect = displayW / double(qMax(1, frame->height));
    const int dstW = qMax(2, qMin(maxWidth, int(qRound(displayW))) & ~1);
    const int dstH = qMax(2, int(qRound(double(dstW) / qMax(0.1, aspect))) & ~1);

    sws = sws_getContext(frame->width, frame->height, AVPixelFormat(frame->format), dstW, dstH, AV_PIX_FMT_RGB32,
                         SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws)
        return {};
    const int cs = frame->colorspace == AVCOL_SPC_BT709 ? SWS_CS_ITU709
                   : (frame->colorspace == AVCOL_SPC_BT2020_NCL || frame->colorspace == AVCOL_SPC_BT2020_CL)
                       ? SWS_CS_BT2020
                   : (frame->colorspace == AVCOL_SPC_SMPTE170M || frame->colorspace == AVCOL_SPC_BT470BG)
                       ? SWS_CS_ITU601
                   : (frame->width >= 1280 || frame->height >= 720) ? SWS_CS_ITU709
                                                                    : SWS_CS_ITU601;
    const int srcRange = frame->color_range == AVCOL_RANGE_JPEG ? 1 : 0;
    sws_setColorspaceDetails(sws, sws_getCoefficients(cs), srcRange, sws_getCoefficients(SWS_CS_ITU709), 1, 0, 1 << 16,
                             1 << 16);

    QImage img(dstW, dstH, QImage::Format_RGB32);
    uint8_t *dstData[4] = {img.bits(), nullptr, nullptr, nullptr};
    int dstStride[4] = {int(img.bytesPerLine()), 0, 0, 0};
    sws_scale(sws, frame->data, frame->linesize, 0, frame->height, dstData, dstStride);
    return img;
}

void Thumbnailer::pump()
{
    while (m_running < 3 && !m_queue.isEmpty()) {
        const QString path = m_queue.dequeue();
        if (!m_pending.contains(path))
            continue;
        const quint64 epoch = m_epoch.load(std::memory_order_acquire);
        quint64 pathEpoch = 0;
        {
            QMutexLocker lock(&m_pathEpochMutex);
            pathEpoch = m_pathEpoch.value(path);
        }
        const QString cacheDir = m_cacheDir;
        ++m_running;
        QThreadPool::globalInstance()->start([this, path, cacheDir, epoch, pathEpoch] {
            const QImage image = extractVideoFrame(path, 320);
            bool stillCurrent = (m_epoch.load(std::memory_order_acquire) == epoch);
            if (stillCurrent) {
                QMutexLocker lock(&m_pathEpochMutex);
                stillCurrent = (m_pathEpoch.value(path) == pathEpoch);
            }
            if (stillCurrent) {
                const QFileInfo fi(path);
                const QByteArray key = path.toUtf8() + QByteArray::number(fi.lastModified().toSecsSinceEpoch());
                const QString out = cacheDir + QLatin1Char('/') +
                                    QString::fromLatin1(QCryptographicHash::hash(key, QCryptographicHash::Md5).toHex()) +
                                    QStringLiteral(".jpg");
                QDir().mkpath(cacheDir);
                if (!image.isNull()) {
                    QSaveFile sf(out);
                    sf.setDirectWriteFallback(false);
                    if (sf.open(QIODevice::WriteOnly) && image.save(&sf, "JPG", 88))
                        sf.commit();
                } else if (fi.exists()) {
                    // Only cache failure marker when the source file is actually accessible.
                    QFile marker(out);
                    if (marker.open(QIODevice::WriteOnly))
                        marker.close();
                }
            }
            QMetaObject::invokeMethod(this, [this, path, image, epoch, pathEpoch] {
                --m_running;
                quint64 curPathEpoch = 0;
                {
                    QMutexLocker lock(&m_pathEpochMutex);
                    curPathEpoch = m_pathEpoch.value(path);
                }
                if (epoch == m_epoch.load(std::memory_order_acquire) && pathEpoch == curPathEpoch) {
                    m_pending.remove(path);
                    if (image.isNull())
                        m_failed.insert(path);
                    else {
                        insert(path, QPixmap::fromImage(image));
                        emit ready(path);
                    }
                }
                pump();
            }, Qt::QueuedConnection);
        });
    }
}

void Thumbnailer::clearCache()
{
    m_memory.clear();
    m_alias.clear();
    m_skipDiskCache.clear();
    scaledCache().clear();
    m_failed.clear();
    m_loadQueue.clear();
    m_queue.clear();
    m_pending.clear();
    {
        QMutexLocker lock(&m_pathEpochMutex);
        m_pathEpoch.clear();
    }
    const quint64 nextEpoch = m_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
    m_loading.clear();
    // Atomically move the old cache dir aside so newly generated thumbnails never race deletion.
    const QString trash = m_cacheDir + QStringLiteral(".old-%1").arg(nextEpoch);
    if (QDir().rename(m_cacheDir, trash)) {
        QDir().mkpath(m_cacheDir);
        QThreadPool::globalInstance()->start([trash] { QDir(trash).removeRecursively(); });
    } else {
        const QString path = m_cacheDir;
        QThreadPool::globalInstance()->start([path] {
            QDir dir(path);
            for (const QString &name : dir.entryList(QDir::Files | QDir::NoDotAndDotDot))
                dir.remove(name);
        });
    }
}
