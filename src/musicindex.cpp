#include "datafile.h"
#include "player.h"
#include "musicindex.h"
#include "library.h"
#include "collation.h"
#include "prefs.h"

#include <QCollator>
#include <QCoreApplication>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QThread>
#include <QUrl>
#include <algorithm>
#include <vlc/vlc.h>

namespace {
const int kMaxInFlight = 4;

bool before(const QString &a, const QString &b) { return textBefore(a, b); }

QString indexFile()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/music.json";
}

QStringList musicRoots()
{
    QStringList out;
    for (const QString &r : prefs().list("library/musicFolders"))
        if (!r.isEmpty() && QFileInfo(r).isDir())
            out << QDir::cleanPath(r);
    return out;
}
} // namespace

QString MusicIndex::Track::displayTitle() const
{
    return title.isEmpty() ? QFileInfo(path).completeBaseName() : title;
}

QString MusicIndex::Track::displayArtist() const
{
    return artist.isEmpty() ? QObject::tr("Unknown Artist") : artist;
}

QString MusicIndex::Track::displayAlbum() const
{
    return album.isEmpty() ? QObject::tr("Unknown Album") : album;
}

QString MusicIndex::Track::displayGenre() const
{
    return genre.isEmpty() ? QObject::tr("Unknown Genre") : genre;
}

QString MusicIndex::Track::displayAlbumArtist() const
{
    return !albumArtist.isEmpty() ? albumArtist : !impliedAlbumArtist.isEmpty() ? impliedAlbumArtist : displayArtist();
}

// "Tech N9ne feat. Krizz Kaliko", "Song (ft. X)" → the main artist.
static QString withoutFeatured(const QString &artist)
{
    static const QRegularExpression featured(
        R"(\s*(?:[(\[]\s*(?:feat\.?|ft\.?|featuring)\s[^)\]]*[)\]]|\s(?:feat\.?|ft\.?|featuring)\s.*)$)",
        QRegularExpression::CaseInsensitiveOption);
    const QString main = QString(artist).remove(featured).trimmed();
    return main.isEmpty() ? artist : main;
}

void MusicIndex::resolveAlbumArtists()
{
    // Albums as they sit on disk: the same album name in the same folder.
    QHash<QString, QList<Track *>> albums;
    for (Track &t : m_tracks) {
        t.impliedAlbumArtist.clear();
        if (!t.album.isEmpty())
            albums[QFileInfo(t.path).absolutePath() + '\n' + t.album] << &t;
        else if (t.albumArtist.isEmpty())
            t.impliedAlbumArtist = withoutFeatured(t.artist);
    }
    for (const QList<Track *> &songs : albums) {
        // The album artist its tagged songs give, else the artist most of its
        // songs are by (featured artists aside). Without a majority it's a
        // compilation: each song keeps its own artist.
        QHash<QString, int> tagged, main;
        for (const Track *t : songs) {
            if (!t->albumArtist.isEmpty())
                ++tagged[t->albumArtist];
            else if (!t->artist.isEmpty())
                ++main[withoutFeatured(t->artist)];
        }
        auto most = [](const QHash<QString, int> &counts, int *n) {
            QString best;
            *n = 0;
            for (auto it = counts.begin(); it != counts.end(); ++it)
                if (it.value() > *n || (it.value() == *n && it.key() < best)) {
                    best = it.key();
                    *n = it.value();
                }
            return best;
        };
        int n = 0;
        QString who = most(tagged, &n);
        if (who.isEmpty()) {
            who = most(main, &n);
            if (n * 2 <= songs.size())
                who.clear();
        }
        for (Track *t : songs)
            if (t->albumArtist.isEmpty())
                t->impliedAlbumArtist = who.isEmpty() ? withoutFeatured(t->artist) : who;
    }
}

QString MusicIndex::Track::label() const
{
    return artist.isEmpty() ? displayTitle() : displayTitle() + " - " + artist;
}

MusicIndex &MusicIndex::instance()
{
    // Never destroyed: libVLC may still be reading files when the app quits.
    static MusicIndex *index = new MusicIndex;
    return *index;
}

MusicIndex::MusicIndex()
{
    m_notify.setSingleShot(true);
    m_notify.setInterval(400);
    connect(&m_notify, &QTimer::timeout, this, [this] {
        resolveAlbumArtists();
        emit changed();
    });
    m_save.setSingleShot(true);
    m_save.setInterval(2000);
    connect(&m_save, &QTimer::timeout, this, &MusicIndex::save);
    if (QCoreApplication::instance()) {
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, [this] {
            if (m_save.isActive()) {
                m_save.stop();
                save();
            }
        });
    }
    connect(&prefs(), &Prefs::changed, this, [this](const QString &key) {
        if (key == "library/musicFolders" && m_loaded)
            rescan();
    });
}

QString MusicIndex::fieldName(Field field)
{
    switch (field) {
    case Album: return tr("Albums");
    case Artist: return tr("Artists");
    case Genre: return tr("Genres");
    case AlbumArtist: return tr("Album Artists");
    }
    return {};
}

void MusicIndex::ensureScanned()
{
    if (m_loaded)
        return;
    m_loaded = true;
    load();
    rescan();
}

void MusicIndex::load()
{
    const QJsonObject root = DataFile::readJson(indexFile());
    // Version 1 didn't store years: keep showing it, but read every file again.
    const bool stale = root.value("version").toInt() < 2;
    m_excluded.clear();
    for (const QJsonValue &v : root.value("excluded").toArray()) {
        const QString p = QDir::cleanPath(v.toString());
        if (!p.isEmpty())
            m_excluded.insert(p);
    }
    const QJsonArray arr = root.value("tracks").toArray();
    for (const QJsonValue &v : arr) {
        const QJsonObject o = v.toObject();
        Track t;
        t.path = o.value("p").toString();
        t.title = o.value("t").toString();
        t.artist = o.value("a").toString();
        t.albumArtist = o.value("aa").toString();
        t.album = o.value("al").toString();
        t.genre = o.value("g").toString();
        t.art = o.value("art").toString();
        t.number = o.value("n").toInt();
        t.year = o.value("y").toInt();
        t.duration = qint64(o.value("d").toDouble());
        t.mtime = stale ? -1 : qint64(o.value("m").toDouble());
        if (!t.path.isEmpty() && !m_excluded.contains(QDir::cleanPath(t.path)))
            m_tracks.insert(t.path, t);
    }
    resolveAlbumArtists();
}

void MusicIndex::save() const
{
    QJsonArray arr;
    for (const Track &t : m_tracks) {
        QJsonObject o{{"p", t.path}, {"m", double(t.mtime)}};
        auto put = [&o](const char *k, const QString &v) {
            if (!v.isEmpty())
                o.insert(k, v);
        };
        put("t", t.title);
        put("a", t.artist);
        put("aa", t.albumArtist);
        put("al", t.album);
        put("g", t.genre);
        put("art", t.art);
        if (t.number)
            o.insert("n", t.number);
        if (t.year)
            o.insert("y", t.year);
        if (t.duration)
            o.insert("d", double(t.duration));
        arr.append(o);
    }
    QStringList excluded = m_excluded.values();
    excluded.sort();
    QJsonObject root{{"version", 2}, {"tracks", arr}};
    if (!excluded.isEmpty())
        root.insert("excluded", QJsonArray::fromStringList(excluded));
    DataFile::write(indexFile(), QJsonDocument(root).toJson(QJsonDocument::Compact));
}

void MusicIndex::rescan()
{
    m_loaded = true;
    if (m_scanning) {
        m_rescanAgain = true;
        return;
    }
    m_scanning = true;
    m_notify.start();
    // Walking a big collection takes a moment; do it off the UI thread.
    // Track visited canonical directories so symlink loops can never hang or OOM.
    const QStringList roots = musicRoots();
    QThread *walker = QThread::create([this, roots] {
        QHash<QString, qint64> files;
        QSet<QString> visitedDirs;
        QQueue<QString> pendingDirs;
        for (const QString &root : roots) {
            const QString canon = QFileInfo(root).canonicalFilePath();
            if (!canon.isEmpty() && !visitedDirs.contains(canon)) {
                visitedDirs.insert(canon);
                pendingDirs.enqueue(root);
            }
        }
        while (!pendingDirs.isEmpty()) {
            const QString dirPath = pendingDirs.dequeue();
            QDir dir(dirPath);
            const QFileInfoList entries =
                dir.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::Readable);
            for (const QFileInfo &fi : entries) {
                if (fi.isDir()) {
                    const QString canon = fi.canonicalFilePath();
                    if (!canon.isEmpty() && !visitedDirs.contains(canon)) {
                        visitedDirs.insert(canon);
                        pendingDirs.enqueue(fi.absoluteFilePath());
                    }
                } else {
                    const QString p = fi.absoluteFilePath();
                    if (Library::isAudioFile(p) && !files.contains(p))
                        files.insert(p, fi.lastModified().toSecsSinceEpoch());
                }
            }
        }
        QMetaObject::invokeMethod(this, [this, files] { scanned(files); }, Qt::QueuedConnection);
    });
    connect(walker, &QThread::finished, walker, &QObject::deleteLater);
    walker->start(QThread::LowPriority);
}

void MusicIndex::scanned(const QHash<QString, qint64> &files)
{
    m_scanning = false;
    bool dropped = false;
    for (auto it = m_tracks.begin(); it != m_tracks.end();) {
        if (!files.contains(it.key()) || m_excluded.contains(QDir::cleanPath(it.key()))) {
            it = m_tracks.erase(it);
            dropped = true;
        } else {
            ++it;
        }
    }
    m_queue.clear();
    for (auto it = files.begin(); it != files.end(); ++it) {
        if (m_excluded.contains(QDir::cleanPath(it.key())))
            continue;
        const auto known = m_tracks.constFind(it.key());
        if (known == m_tracks.constEnd() || known->mtime != it.value())
            m_queue.enqueue({it.key(), it.value()});
    }
    if (dropped)
        m_save.start();
    m_notify.start();
    if (m_rescanAgain) {
        m_rescanAgain = false;
        rescan();
        return;
    }
    pump();
}

static void onParsed(const libvlc_event_t *event, void *opaque)
{
    if (event->u.media_parsed_changed.new_status == 0)
        return;
    auto *self = static_cast<MusicIndex *>(opaque);
    auto *media = static_cast<libvlc_media_t *>(event->p_obj);
    libvlc_media_retain(media);
    QMetaObject::invokeMethod(self, "onParsedQueued", Qt::QueuedConnection, Q_ARG(void *, media));
}

void MusicIndex::pump()
{
    if (m_queue.isEmpty())
        return;
    if (!m_vlc) {
        m_vlc = Player::parserInstance(); // shared with Durations
        if (!m_vlc) {
            m_queue.clear();
            return;
        }
    }
    while (m_inFlight < kMaxInFlight && !m_queue.isEmpty()) {
        const auto job = m_queue.dequeue();
        libvlc_media_t *media = libvlc_media_new_path(m_vlc, QFile::encodeName(job.first).constData());
        if (!media)
            continue;
        m_parsing.insert(media, job);
        ++m_inFlight;
        libvlc_event_attach(libvlc_media_event_manager(media), libvlc_MediaParsedChanged, onParsed, this);
        if (libvlc_media_parse_with_options(
                media, libvlc_media_parse_flag_t(libvlc_media_parse_local | libvlc_media_fetch_local), 10000) != 0) {
            libvlc_event_detach(libvlc_media_event_manager(media), libvlc_MediaParsedChanged, onParsed, this);
            m_parsing.remove(media);
            libvlc_media_release(media);
            --m_inFlight;
        }
    }
}

void MusicIndex::onParsedQueued(void *media)
{
    parsed(static_cast<libvlc_media_t *>(media));
}

void MusicIndex::parsed(libvlc_media_t *media)
{
    if (!m_parsing.contains(media)) {
        libvlc_media_release(media); // release the retain from onParsed
        return;
    }
    const auto job = m_parsing.take(media);
    --m_inFlight;
    auto meta = [media](libvlc_meta_t m) {
        char *v = libvlc_media_get_meta(media, m);
        const QString s = v ? QString::fromUtf8(v).trimmed() : QString();
        libvlc_free(v);
        return s;
    };
    Track t;
    t.path = job.first;
    t.mtime = job.second;
    t.title = meta(libvlc_meta_Title);
    // libVLC reports the file name as the title when there's no tag.
    if (t.title == QFileInfo(t.path).fileName())
        t.title.clear();
    t.artist = meta(libvlc_meta_Artist);
    t.albumArtist = meta(libvlc_meta_AlbumArtist);
    t.album = meta(libvlc_meta_Album);
    t.genre = meta(libvlc_meta_Genre);
    t.number = meta(libvlc_meta_TrackNumber).section('/', 0, 0).toInt();
    // "2019", "2019-05-01" or "2019-05-01T00:00:00Z": take the year.
    static const QRegularExpression yearRe("(\\d{4})");
    const QRegularExpressionMatch ym = yearRe.match(meta(libvlc_meta_Date));
    if (ym.hasMatch() && ym.captured(1).toInt() > 1000)
        t.year = ym.captured(1).toInt();
    const QString art = meta(libvlc_meta_ArtworkURL);
    if (art.startsWith("file://"))
        t.art = QUrl(art).toLocalFile();
    const libvlc_time_t d = libvlc_media_get_duration(media);
    t.duration = d > 0 ? d : 0;
    libvlc_event_detach(libvlc_media_event_manager(media), libvlc_MediaParsedChanged, onParsed, this);
    libvlc_media_release(media); // table ref
    libvlc_media_release(media); // retain from onParsed

    if (!m_excluded.contains(QDir::cleanPath(t.path))) {
        const Track old = m_tracks.value(t.path);
        m_tracks.insert(t.path, t);
        if (old.art != t.art)
            Thumbnailer::instance().forget(t.path);
        m_save.start();
        if (!m_notify.isActive())
            m_notify.start();
    }
    pump();
    if (!isScanning())
        m_notify.start(50);
}

void MusicIndex::excludeTracks(const QStringList &paths)
{
    bool modified = false;
    QSet<QString> drop;
    for (const QString &p : paths) {
        if (p.isEmpty())
            continue;
        const QString clean = QDir::cleanPath(p);
        if (!m_excluded.contains(clean)) {
            m_excluded.insert(clean);
            modified = true;
        }
        drop.insert(p);
        drop.insert(clean);
        if (m_tracks.remove(p) > 0 || m_tracks.remove(clean) > 0)
            modified = true;
    }
    if (!drop.isEmpty() && !m_queue.isEmpty()) {
        QQueue<QPair<QString, qint64>> kept;
        while (!m_queue.isEmpty()) {
            const auto job = m_queue.dequeue();
            if (!drop.contains(job.first) && !drop.contains(QDir::cleanPath(job.first)))
                kept.enqueue(job);
        }
        m_queue = kept;
    }
    if (modified) {
        resolveAlbumArtists();
        save();
        emit changed();
    }
}

void MusicIndex::removeTracks(const QStringList &paths)
{
    bool modified = false;
    QSet<QString> drop;
    for (const QString &p : paths) {
        if (p.isEmpty())
            continue;
        const QString clean = QDir::cleanPath(p);
        drop.insert(p);
        drop.insert(clean);
        if (m_tracks.remove(p) > 0 || m_tracks.remove(clean) > 0)
            modified = true;
        if (m_excluded.remove(clean))
            modified = true;
    }
    if (!drop.isEmpty() && !m_queue.isEmpty()) {
        QQueue<QPair<QString, qint64>> kept;
        while (!m_queue.isEmpty()) {
            const auto job = m_queue.dequeue();
            if (!drop.contains(job.first) && !drop.contains(QDir::cleanPath(job.first)))
                kept.enqueue(job);
        }
        m_queue = kept;
    }
    if (modified) {
        resolveAlbumArtists();
        save();
        emit changed();
    }
}

bool MusicIndex::isExcluded(const QString &path) const
{
    return !m_excluded.isEmpty() && m_excluded.contains(QDir::cleanPath(path));
}

void MusicIndex::clearExcluded()
{
    if (m_excluded.isEmpty())
        return;
    m_excluded.clear();
    save();
    emit changed();
    rescan();
}

MusicIndex::DeleteResult MusicIndex::deleteFilesFromDrive(const QStringList &paths, const QStringList &protectedRoots)
{
    DeleteResult res;
    QSet<QString> seen;
    QSet<QString> candidateDirs;
    for (const QString &raw : paths) {
        if (raw.isEmpty() || Library::isUrl(raw))
            continue;
        const QString path = QDir::cleanPath(raw);
        if (seen.contains(path))
            continue;
        seen.insert(path);
        const QFileInfo fi(path);
        if (!fi.exists() && !fi.isSymLink()) {
            res.deleted << raw;
            continue;
        }
        if (QFile::remove(path)) {
            res.deleted << raw;
            candidateDirs.insert(fi.absolutePath());
        } else {
            res.failed << raw;
        }
    }

    QSet<QString> protectedDirs;
    QStringList allowedRoots;
    auto addProtected = [&](const QString &r, bool allowChildren) {
        if (r.isEmpty())
            return;
        const QString clean = QDir::cleanPath(r);
        protectedDirs.insert(clean);
        const QString canon = QFileInfo(clean).canonicalFilePath();
        if (!canon.isEmpty())
            protectedDirs.insert(canon);
        if (allowChildren) {
            allowedRoots << clean;
            if (!canon.isEmpty() && canon != clean)
                allowedRoots << canon;
        }
    };
    addProtected(QStringLiteral("/"), false);
    addProtected(QDir::homePath(), false);
    for (const QString &root : protectedRoots)
        addProtected(root, true);

    auto insideAllowedRoot = [&](const QString &dir) {
        const QString clean = QDir::cleanPath(dir);
        const QString canon = QFileInfo(clean).canonicalFilePath();
        if (protectedDirs.contains(clean) || (!canon.isEmpty() && protectedDirs.contains(canon)))
            return false;
        for (const QString &root : allowedRoots) {
            const QString prefix = root.endsWith('/') ? root : root + '/';
            if (clean.startsWith(prefix) || (!canon.isEmpty() && canon.startsWith(prefix)))
                return true;
        }
        return false;
    };

    // Prune now-empty subdirectories strictly below a configured library root,
    // deepest first so empty artist directories clean up after empty album ones.
    QStringList dirs = candidateDirs.values();
    std::sort(dirs.begin(), dirs.end(), [](const QString &a, const QString &b) { return a.size() > b.size(); });
    for (QString dir : dirs) {
        while (!dir.isEmpty() && insideAllowedRoot(dir)) {
            QDir d(dir);
            if (!d.exists())
                break;
            if (!d.entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System).isEmpty())
                break;
            const QString parent = QFileInfo(dir).absolutePath();
            if (parent == dir || !QDir().rmdir(dir))
                break;
            dir = parent;
        }
    }
    return res;
}

const MusicIndex::Track *MusicIndex::track(const QString &path) const
{
    const auto it = m_tracks.constFind(path);
    return it == m_tracks.constEnd() ? nullptr : &*it;
}

QList<MusicIndex::Track> MusicIndex::tracks() const
{
    QList<Track> out = m_tracks.values();
    std::sort(out.begin(), out.end(), [](const Track &a, const Track &b) {
        const int c = textCollator().compare(a.displayTitle(), b.displayTitle());
        return c ? c < 0 : before(a.path, b.path);
    });
    return out;
}

static QString displayFor(const MusicIndex::Track &t, MusicIndex::Field field)
{
    switch (field) {
    case MusicIndex::Album: return t.displayAlbum();
    case MusicIndex::Artist: return t.displayArtist();
    case MusicIndex::Genre: return t.displayGenre();
    case MusicIndex::AlbumArtist: return t.displayAlbumArtist();
    }
    return {};
}

QString MusicIndex::albumKey(const QString &album, const QString &albumArtist)
{
    return album + '\n' + albumArtist;
}

QString MusicIndex::groupKey(const Track &t, Field field)
{
    switch (field) {
    case Album: return albumKey(t.album, t.albumArtist);
    case Artist: return t.artist;
    case Genre: return t.genre;
    case AlbumArtist: return !t.albumArtist.isEmpty()        ? t.albumArtist
                             : !t.impliedAlbumArtist.isEmpty() ? t.impliedAlbumArtist
                                                               : t.artist;
    }
    return {};
}

QList<MusicIndex::Group> MusicIndex::groups(Field field, const Within &within) const
{
    QHash<QString, Group> map;
    for (const Track &t : m_tracks) {
        if (within.active && groupKey(t, within.field) != within.key)
            continue;
        const QString key = groupKey(t, field);
        Group &g = map[key];
        if (!g.count) {
            g.key = key;
            g.name = displayFor(t, field);
            g.cover = t.path;
            g.artist = t.displayAlbumArtist();
        } else if (field == Album && t.albumArtist.isEmpty() && t.displayAlbumArtist() != g.artist) {
            g.artist = tr("Various Artists");
        }
        // Prefer a track with a cover, then the album's first track.
        const Track *cur = track(g.cover);
        if (cur && ((cur->art.isEmpty() && !t.art.isEmpty()) ||
                    (cur->art.isEmpty() == t.art.isEmpty() && t.number && (!cur->number || t.number < cur->number))))
            g.cover = t.path;
        if (t.year && (!g.year || t.year < g.year))
            g.year = t.year;
        ++g.count;
    }
    QList<Group> out = map.values();
    std::sort(out.begin(), out.end(), [](const Group &a, const Group &b) {
        // "Unknown …" (no tag) goes last.
        const bool ua = a.key.section('\n', 0, 0).isEmpty(), ub = b.key.section('\n', 0, 0).isEmpty();
        if (ua != ub)
            return ub;
        const int c = textCollator().compare(a.name, b.name);
        return c ? c < 0 : before(a.artist, b.artist);
    });
    return out;
}

QHash<QString, QStringList> MusicIndex::samplePaths(Field field, int n) const
{
    QHash<QString, QStringList> out;
    for (const Track &t : m_tracks) {
        QStringList &paths = out[groupKey(t, field)];
        if (paths.size() < n)
            paths << t.path;
    }
    return out;
}

QString MusicIndex::groupName(Field field, const QString &key) const
{
    for (const Track &t : m_tracks)
        if (groupKey(t, field) == key)
            return displayFor(t, field);
    return key.section('\n', 0, 0);
}

QList<MusicIndex::Track> MusicIndex::tracksIn(Field field, const QString &key, const Within &within) const
{
    QList<Track> out;
    for (const Track &t : m_tracks)
        if (groupKey(t, field) == key && (!within.active || groupKey(t, within.field) == within.key))
            out << t;
    // An album's year is its earliest track's.
    QHash<QString, int> years;
    for (const Track &t : out) {
        int &y = years[albumKey(t.album, t.albumArtist)];
        if (t.year && (!y || t.year < y))
            y = t.year;
    }
    std::sort(out.begin(), out.end(), [field, &years](const Track &a, const Track &b) {
        if (field == Genre && a.artist != b.artist)
            return before(a.displayArtist(), b.displayArtist());
        if (field != Album && a.album != b.album) {
            const int ya = years.value(albumKey(a.album, a.albumArtist)), yb = years.value(albumKey(b.album, b.albumArtist));
            if (ya != yb)
                return (ya ? ya : INT_MAX) < (yb ? yb : INT_MAX);
            return before(a.displayAlbum(), b.displayAlbum());
        }
        if (a.number != b.number)
            return (a.number ? a.number : INT_MAX) < (b.number ? b.number : INT_MAX);
        const int c = textCollator().compare(a.displayTitle(), b.displayTitle());
        return c ? c < 0 : before(a.path, b.path);
    });
    return out;
}
