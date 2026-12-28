#include "database.h"
#include "datafile.h"
#include "musicindex.h"
#include "library.h"
#include "collation.h"
#include "prefs.h"
#include "taglibopen.h"

#include <QCollator>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QMutex>
#include <QQueue>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QThread>
#include <algorithm>
#include <thread>
#include <vector>
#include <taglib/audioproperties.h>
#include <taglib/fileref.h>
#include <taglib/tag.h>
#include <taglib/tpropertymap.h>
#include <taglib/tvariant.h>

namespace {
QString artCacheFolder()
{
    return QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/art";
}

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
    if (!artist.contains(QLatin1String("feat"), Qt::CaseInsensitive) &&
        !artist.contains(QLatin1String("ft"), Qt::CaseInsensitive))
        return artist;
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
    albums.reserve(qMax<qsizetype>(16, m_tracks.size() / 8));
    for (Track &t : m_tracks) {
        t.impliedAlbumArtist.clear();
        if (!t.album.isEmpty()) {
            const qsizetype slash = t.path.lastIndexOf('/');
            QString key;
            key.reserve((slash > 0 ? slash : 0) + 1 + t.album.size());
            if (slash > 0)
                key.append(QStringView(t.path).left(slash));
            key.append(QChar('\n'));
            key.append(t.album);
            albums[key] << &t;
        } else if (t.albumArtist.isEmpty()) {
            t.impliedAlbumArtist = withoutFeatured(t.artist);
        }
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
    connect(&m_notify, &QTimer::timeout, this, &MusicIndex::changed);
    m_save.setSingleShot(true);
    m_save.setInterval(5000);
    connect(&m_save, &QTimer::timeout, this, [this] {
        if (save(m_pendingMigrationFlag))
            m_pendingMigrationFlag.clear();
        else
            m_save.start(5000);
    });
    if (QCoreApplication::instance()) {
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, [this] {
            if (m_cancel)
                m_cancel->store(true, std::memory_order_relaxed);
            if (m_save.isActive()) {
                m_save.stop();
                if (save(m_pendingMigrationFlag))
                    m_pendingMigrationFlag.clear();
            }
            if (m_walker && m_walker->isRunning())
                m_walker->wait();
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

void MusicIndex::ensureLoaded()
{
    if (m_loaded)
        return;
    m_loaded = true;
    load();
}

void MusicIndex::reloadFromStorage()
{
    const bool wasScanning = m_scanning;
    ++m_scanGen;
    m_save.stop();
    m_rescanAgain = false;
    m_pendingDeletes.clear();
    if (m_cancel) {
        m_cancel->store(true, std::memory_order_relaxed);
        m_cancel.reset();
    }
    if (m_walker) {
        if (m_walker->isRunning())
            m_walker->wait(2000);
        m_walker = nullptr;
    }
    m_scanning = false;
    m_scanned = false;
    m_loaded = true;
    load();
    if (wasScanning)
        emit scanStateChanged();
}

void MusicIndex::ensureScanned()
{
    ensureLoaded();
    if (!m_scanned) {
        m_scanned = true;
        rescan();
    }
}

void MusicIndex::load()
{
    m_tracks.clear();
    m_excluded.clear();
    m_pendingMigrationFlag.clear();

    Database &db = database();
    if (!db.ensureOpen())
        return;

    // One-time transparent migration from legacy music.json (original file kept untouched).
    bool flagOk = false;
    const QString migrated = db.flag(QStringLiteral("migrated_music"), &flagOk);
    if (!flagOk)
        return;
    if (migrated != QLatin1String("1")) {
        const QString legacyPath = indexFile();
        if (QFileInfo::exists(legacyPath)) {
            bool readOk = true;
            const QJsonObject root = DataFile::readJson(legacyPath, &readOk);
            if (!readOk)
                return;
            // Version 1 didn't store years: keep showing it, but read every file again.
            const bool stale = root.value("version").toInt() < 2;
            for (const QJsonValue &v : root.value("excluded").toArray()) {
                const QString p = QDir::cleanPath(v.toString());
                if (!p.isEmpty())
                    m_excluded.insert(p);
            }
            const QJsonArray arr = root.value("tracks").toArray();
            m_tracks.reserve(arr.size());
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
                if (!t.path.isEmpty() && (m_excluded.isEmpty() || !m_excluded.contains(QDir::cleanPath(t.path))))
                    m_tracks.insert(t.path, std::move(t));
            }
            if (!save(QStringLiteral("migrated_music"))) {
                m_pendingMigrationFlag = QStringLiteral("migrated_music");
                m_save.start(5000);
            }
        } else {
            db.setFlag(QStringLiteral("migrated_music"), QStringLiteral("1"));
        }
        resolveAlbumArtists();
        return;
    }

    {
        Database::Statement st(db, "SELECT path FROM music_excluded;");
        while (st.stepRow()) {
            const QString p = QDir::cleanPath(st.text(0));
            if (!p.isEmpty())
                m_excluded.insert(p);
        }
    }
    {
        Database::Statement cnt(db, "SELECT COUNT(*) FROM music_tracks;");
        if (cnt.stepRow() && cnt.integer(0) > 0)
            m_tracks.reserve(cnt.integer(0));
    }
    {
        Database::Statement st(
            db, "SELECT path, title, artist, album_artist, album, genre, art, track_number, year, duration, mtime "
                "FROM music_tracks;");
        const bool hasExcluded = !m_excluded.isEmpty();
        // Intern repeated artist/album/genre/art strings via Qt CoW QStrings (~20 MB saved on 50k tracks).
        QSet<QString> pool;
        auto intern = [&pool](QString s) -> QString {
            if (s.isEmpty())
                return {};
            return *pool.insert(std::move(s));
        };
        while (st.stepRow()) {
            Track t;
            t.path = st.text(0);
            t.title = st.text(1);
            t.artist = intern(st.text(2));
            t.albumArtist = intern(st.text(3));
            t.album = intern(st.text(4));
            t.genre = intern(st.text(5));
            t.art = intern(st.text(6));
            t.number = st.integer(7);
            t.year = st.integer(8);
            t.duration = st.int64(9);
            t.mtime = st.int64(10);
            if (!t.path.isEmpty() && (!hasExcluded || !m_excluded.contains(QDir::cleanPath(t.path))))
                m_tracks.insert(t.path, std::move(t));
        }
    }
    resolveAlbumArtists();
}

bool MusicIndex::save(const QString &markFlag) const
{
    Database &db = database();
    if (!db.ensureOpen())
        return false;
    Database::Transaction tx(db);
    if (!tx.active())
        return false;
    bool ok = db.exec("DELETE FROM music_tracks;") && db.exec("DELETE FROM music_excluded;");
    if (ok) {
        Database::Statement ins(
            db, "INSERT OR REPLACE INTO music_tracks "
                "(path, title, artist, album_artist, album, genre, art, track_number, year, duration, mtime) "
                "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11);");
        for (const Track &t : m_tracks) {
            ins.reset();
            ins.bindText(1, t.path);
            ins.bindText(2, t.title);
            ins.bindText(3, t.artist);
            ins.bindText(4, t.albumArtist);
            ins.bindText(5, t.album);
            ins.bindText(6, t.genre);
            ins.bindText(7, t.art);
            ins.bindInt(8, t.number);
            ins.bindInt(9, t.year);
            ins.bindInt64(10, t.duration);
            ins.bindInt64(11, t.mtime);
            if (!ins.stepDone()) {
                ok = false;
                break;
            }
        }
    }
    if (ok) {
        Database::Statement ins(db, "INSERT OR IGNORE INTO music_excluded(path) VALUES(?1);");
        for (const QString &p : m_excluded) {
            ins.reset();
            ins.bindText(1, p);
            if (!ins.stepDone()) {
                ok = false;
                break;
            }
        }
    }
    if (ok && !markFlag.isEmpty())
        ok = db.setFlag(markFlag, QStringLiteral("1"));
    return ok && tx.commit();
}

bool MusicIndex::persistDelta(const QStringList &removedPaths, const QList<Track> &upsertedTracks) const
{
    if (removedPaths.isEmpty() && upsertedTracks.isEmpty())
        return true;
    Database &db = database();
    if (!db.ensureOpen())
        return false;
    Database::Transaction tx(db);
    if (!tx.active())
        return false;
    bool ok = true;
    if (!removedPaths.isEmpty()) {
        Database::Statement del(db, "DELETE FROM music_tracks WHERE path = ?1;");
        for (const QString &p : removedPaths) {
            del.reset();
            del.bindText(1, p);
            if (!del.stepDone()) {
                ok = false;
                break;
            }
        }
    }
    if (ok && !upsertedTracks.isEmpty()) {
        Database::Statement ins(
            db, "INSERT OR REPLACE INTO music_tracks "
                "(path, title, artist, album_artist, album, genre, art, track_number, year, duration, mtime) "
                "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11);");
        for (const Track &t : upsertedTracks) {
            ins.reset();
            ins.bindText(1, t.path);
            ins.bindText(2, t.title);
            ins.bindText(3, t.artist);
            ins.bindText(4, t.albumArtist);
            ins.bindText(5, t.album);
            ins.bindText(6, t.genre);
            ins.bindText(7, t.art);
            ins.bindInt(8, t.number);
            ins.bindInt(9, t.year);
            ins.bindInt64(10, t.duration);
            ins.bindInt64(11, t.mtime);
            if (!ins.stepDone()) {
                ok = false;
                break;
            }
        }
    }
    return ok && tx.commit();
}

MusicIndex::Track MusicIndex::readTrackTags(const QString &path, qint64 mtime, const QString &artCacheDir)
{
    Track t;
    t.path = path;
    t.mtime = mtime;

    auto fromTl = [](const TagLib::String &s) { return QString::fromUtf8(s.toCString(true)).trimmed(); };

    TagLib::FileRef ref = openTagLibFile(path, true);
    if (ref.isNull())
        return t;

    if (const TagLib::Tag *tag = ref.tag()) {
        t.title = fromTl(tag->title());
        t.artist = fromTl(tag->artist());
        t.album = fromTl(tag->album());
        t.genre = fromTl(tag->genre());
        t.number = int(tag->track());
        t.year = int(tag->year());
    }

    const TagLib::PropertyMap props = ref.properties();
    auto firstProp = [&](const char *key) -> QString {
        const auto it = props.find(key);
        if (it == props.end() || it->second.isEmpty())
            return {};
        return fromTl(it->second.front());
    };
    t.albumArtist = firstProp("ALBUMARTIST");
    if (t.albumArtist.isEmpty())
        t.albumArtist = firstProp("ALBUM ARTIST");
    if (t.year == 0) {
        static const QRegularExpression yearRe("(\\d{4})");
        const QString date = firstProp("DATE");
        const auto ym = yearRe.match(date.isEmpty() ? firstProp("ORIGINALDATE") : date);
        if (ym.hasMatch() && ym.captured(1).toInt() > 1000)
            t.year = ym.captured(1).toInt();
    }

    if (const TagLib::AudioProperties *ap = ref.audioProperties())
        t.duration = qMax<qint64>(0, qint64(ap->lengthInMilliseconds()));

    if (!artCacheDir.isEmpty()) {
        const auto pics = ref.complexProperties("PICTURE");
        if (!pics.isEmpty()) {
            const TagLib::VariantMap *chosen = &pics.front();
            for (const auto &pic : pics) {
                const auto pt = pic.find("pictureType");
                if (pt != pic.end() && fromTl(pt->second.toString()).compare("Front Cover", Qt::CaseInsensitive) == 0) {
                    chosen = &pic;
                    break;
                }
            }
            const auto dataIt = chosen->find("data");
            if (dataIt != chosen->end()) {
                const TagLib::ByteVector bv = dataIt->second.toByteVector();
                if (!bv.isEmpty()) {
                    QString ext = QStringLiteral(".jpg");
                    if (const auto mt = chosen->find("mimeType"); mt != chosen->end()) {
                        const QString mime = fromTl(mt->second.toString()).toLower();
                        if (mime.contains("png"))
                            ext = QStringLiteral(".png");
                        else if (mime.contains("webp"))
                            ext = QStringLiteral(".webp");
                    }
                    const QByteArray raw = QByteArray::fromRawData(bv.data(), int(bv.size()));
                    const QString hash = QString::fromLatin1(QCryptographicHash::hash(raw, QCryptographicHash::Md5).toHex());
                    const QString artPath = artCacheDir + '/' + hash + ext;
                    bool artOk = QFileInfo::exists(artPath);
                    if (!artOk) {
                        static QMutex artWriteMutex;
                        QMutexLocker lock(&artWriteMutex);
                        artOk = QFileInfo::exists(artPath) || DataFile::write(artPath, raw);
                    }
                    if (artOk)
                        t.art = artPath;
                }
            }
        }
    }
    return t;
}

void MusicIndex::rescan()
{
    ensureLoaded();
    if (m_scanning) {
        m_rescanAgain = true;
        return;
    }
    m_scanning = true;
    emit scanStateChanged();
    m_pendingDeletes.clear();
    const quint64 gen = ++m_scanGen;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    m_cancel = cancel;
    // Walk and parse tags with TagLib off the UI thread.
    // Track visited canonical directories so symlink loops can never hang or OOM.
    const QStringList roots = musicRoots();
    const QSet<QString> excluded = m_excluded;
    const QString artDir = artCacheFolder();
    QHash<QString, qint64> known;
    known.reserve(m_tracks.size());
    for (auto it = m_tracks.constBegin(); it != m_tracks.constEnd(); ++it)
        known.insert(it.key(), it->mtime);

    QThread *walker = QThread::create([this, roots, excluded, known, artDir, gen, cancel] {
        QSet<QString> existing;
        QList<QPair<QString, qint64>> toParse;
        QSet<QString> visitedDirs;
        QQueue<QString> pendingDirs;
        QDir().mkpath(artDir);
        for (const QString &root : roots) {
            const QString canon = QFileInfo(root).canonicalFilePath();
            if (!canon.isEmpty() && !visitedDirs.contains(canon)) {
                visitedDirs.insert(canon);
                pendingDirs.enqueue(root);
            }
        }
        while (!pendingDirs.isEmpty() && !cancel->load(std::memory_order_relaxed)) {
            const QString dirPath = pendingDirs.dequeue();
            QDir dir(dirPath);
            const QFileInfoList entries =
                dir.entryInfoList(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot | QDir::Readable);
            for (const QFileInfo &fi : entries) {
                if (cancel->load(std::memory_order_relaxed))
                    break;
                if (fi.isDir()) {
                    const QString canon = fi.canonicalFilePath();
                    if (!canon.isEmpty() && !visitedDirs.contains(canon)) {
                        visitedDirs.insert(canon);
                        pendingDirs.enqueue(fi.absoluteFilePath());
                    }
                } else {
                    const QString p = fi.absoluteFilePath();
                    if (!Library::isAudioFile(p) || existing.contains(p))
                        continue;
                    existing.insert(p);
                    if (!excluded.isEmpty() && excluded.contains(QDir::cleanPath(p)))
                        continue;
                    const qint64 mtime = fi.lastModified().toSecsSinceEpoch();
                    const auto it = known.constFind(p);
                    if (it == known.constEnd() || it.value() != mtime)
                        toParse.append({p, mtime});
                }
            }
        }
        if (cancel->load(std::memory_order_relaxed))
            return;
        const int count = int(toParse.size());
        QList<Track> updated(count);
        const int workers = count >= 16 ? qBound(2, QThread::idealThreadCount(), 8) : 1;
        if (workers == 1) {
            for (int i = 0; i < count && !cancel->load(std::memory_order_relaxed); ++i)
                updated[i] = readTrackTags(toParse[i].first, toParse[i].second, artDir);
        } else {
            std::vector<std::thread> pool;
            pool.reserve(size_t(workers));
            const int chunk = (count + workers - 1) / workers;
            for (int w = 0; w < workers; ++w) {
                const int begin = w * chunk;
                const int end = qMin(count, begin + chunk);
                if (begin >= end)
                    break;
                pool.emplace_back([begin, end, &toParse, &updated, &artDir, cancel] {
                    for (int i = begin; i < end && !cancel->load(std::memory_order_relaxed); ++i)
                        updated[i] = readTrackTags(toParse[i].first, toParse[i].second, artDir);
                });
            }
            for (auto &th : pool)
                th.join();
        }
        if (cancel->load(std::memory_order_relaxed))
            return;
        QMetaObject::invokeMethod(
            this, [this, existing, updated, gen] { scanned(existing, updated, gen); }, Qt::QueuedConnection);
    });
    m_walker = walker;
    connect(walker, &QThread::finished, walker, &QObject::deleteLater);
    walker->start(QThread::LowPriority);
}

void MusicIndex::scanned(const QSet<QString> &existingFiles, const QList<Track> &updated, quint64 gen)
{
    if (gen != m_scanGen)
        return;
    m_scanning = false;
    const QSet<QString> deletedDuringScan = std::move(m_pendingDeletes);
    m_pendingDeletes.clear();

    QStringList removed;
    QList<Track> upserted;
    const bool checkExcluded = !m_excluded.isEmpty() || !deletedDuringScan.isEmpty();
    for (auto it = m_tracks.begin(); it != m_tracks.end();) {
        bool drop = !existingFiles.contains(it.key());
        if (!drop && checkExcluded) {
            const QString clean = QDir::cleanPath(it.key());
            drop = m_excluded.contains(clean) || deletedDuringScan.contains(clean);
        }
        if (drop) {
            removed << it.key();
            it = m_tracks.erase(it);
        } else {
            ++it;
        }
    }
    QSet<QString> pool;
    auto intern = [&pool](QString s) -> QString {
        if (s.isEmpty())
            return {};
        return *pool.insert(std::move(s));
    };
    upserted.reserve(updated.size());
    for (Track t : updated) {
        if (checkExcluded) {
            const QString clean = QDir::cleanPath(t.path);
            if (m_excluded.contains(clean) || deletedDuringScan.contains(clean))
                continue;
        }
        t.artist = intern(std::move(t.artist));
        t.albumArtist = intern(std::move(t.albumArtist));
        t.album = intern(std::move(t.album));
        t.genre = intern(std::move(t.genre));
        t.art = intern(std::move(t.art));
        const Track old = m_tracks.value(t.path);
        m_tracks.insert(t.path, t);
        if (old.art != t.art)
            Thumbnailer::instance().forget(t.path);
        upserted << std::move(t);
    }
    if (!removed.isEmpty() || !upserted.isEmpty()) {
        resolveAlbumArtists();
        if (!persistDelta(removed, upserted))
            m_save.start(5000);
        m_notify.start(50);
    }
    if (m_rescanAgain) {
        m_rescanAgain = false;
        rescan();
    } else {
        emit scanStateChanged();
    }
}

void MusicIndex::excludeTracks(const QStringList &paths)
{
    ensureLoaded();
    QStringList addedExcluded;
    QStringList removedTracks;
    for (const QString &p : paths) {
        if (p.isEmpty())
            continue;
        const QString clean = QDir::cleanPath(p);
        if (!m_excluded.contains(clean)) {
            m_excluded.insert(clean);
            addedExcluded << clean;
        }
        if (m_tracks.remove(p) > 0)
            removedTracks << p;
        if (clean != p && m_tracks.remove(clean) > 0)
            removedTracks << clean;
    }
    if (!addedExcluded.isEmpty() || !removedTracks.isEmpty()) {
        resolveAlbumArtists();
        bool persisted = false;
        Database &db = database();
        if (db.ensureOpen()) {
            Database::Transaction tx(db);
            if (tx.active()) {
                bool ok = true;
                if (!addedExcluded.isEmpty()) {
                    Database::Statement ins(db, "INSERT OR IGNORE INTO music_excluded(path) VALUES(?1);");
                    for (const QString &p : addedExcluded) {
                        ins.reset();
                        ins.bindText(1, p);
                        if (!ins.stepDone()) {
                            ok = false;
                            break;
                        }
                    }
                }
                if (ok && !removedTracks.isEmpty()) {
                    Database::Statement del(db, "DELETE FROM music_tracks WHERE path = ?1;");
                    for (const QString &p : removedTracks) {
                        del.reset();
                        del.bindText(1, p);
                        if (!del.stepDone()) {
                            ok = false;
                            break;
                        }
                    }
                }
                persisted = ok && tx.commit();
            }
        }
        if (!persisted)
            m_save.start(5000);
        emit changed();
    }
}

void MusicIndex::removeTracks(const QStringList &paths)
{
    ensureLoaded();
    QStringList removedTracks;
    QStringList removedExcluded;
    for (const QString &p : paths) {
        if (p.isEmpty())
            continue;
        const QString clean = QDir::cleanPath(p);
        if (m_scanning)
            m_pendingDeletes.insert(clean);
        if (m_tracks.remove(p) > 0)
            removedTracks << p;
        if (clean != p && m_tracks.remove(clean) > 0)
            removedTracks << clean;
        if (m_excluded.remove(clean))
            removedExcluded << clean;
    }
    if (!removedTracks.isEmpty() || !removedExcluded.isEmpty()) {
        resolveAlbumArtists();
        bool persisted = false;
        Database &db = database();
        if (db.ensureOpen()) {
            Database::Transaction tx(db);
            if (tx.active()) {
                bool ok = true;
                if (!removedTracks.isEmpty()) {
                    Database::Statement del(db, "DELETE FROM music_tracks WHERE path = ?1;");
                    for (const QString &p : removedTracks) {
                        del.reset();
                        del.bindText(1, p);
                        if (!del.stepDone()) {
                            ok = false;
                            break;
                        }
                    }
                }
                if (ok && !removedExcluded.isEmpty()) {
                    Database::Statement del(db, "DELETE FROM music_excluded WHERE path = ?1;");
                    for (const QString &p : removedExcluded) {
                        del.reset();
                        del.bindText(1, p);
                        if (!del.stepDone()) {
                            ok = false;
                            break;
                        }
                    }
                }
                persisted = ok && tx.commit();
            }
        }
        if (!persisted)
            m_save.start(5000);
        emit changed();
    }
}

bool MusicIndex::isExcluded(const QString &path) const
{
    if (!m_loaded)
        const_cast<MusicIndex *>(this)->ensureLoaded();
    return !m_excluded.isEmpty() && m_excluded.contains(QDir::cleanPath(path));
}

int MusicIndex::excludedCount() const
{
    if (!m_loaded)
        const_cast<MusicIndex *>(this)->ensureLoaded();
    return int(m_excluded.size());
}

void MusicIndex::clearExcluded()
{
    ensureLoaded();
    if (m_excluded.isEmpty())
        return;
    m_excluded.clear();
    Database &db = database();
    if (!db.ensureOpen() || !db.exec("DELETE FROM music_excluded;"))
        m_save.start(5000);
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
    if (!m_loaded)
        const_cast<MusicIndex *>(this)->ensureLoaded();
    const auto it = m_tracks.constFind(path);
    return it == m_tracks.constEnd() ? nullptr : &*it;
}

QList<MusicIndex::Track> MusicIndex::tracks() const
{
    if (!m_loaded)
        const_cast<MusicIndex *>(this)->ensureLoaded();
    struct Row {
        const Track *track;
        QCollatorSortKey titleKey;
    };
    const QCollator &coll = textCollator();
    QList<Row> rows;
    rows.reserve(m_tracks.size());
    for (auto it = m_tracks.constBegin(); it != m_tracks.constEnd(); ++it)
        rows.append({&*it, coll.sortKey(it->displayTitle())});
    std::sort(rows.begin(), rows.end(), [&coll](const Row &a, const Row &b) {
        if (a.titleKey != b.titleKey)
            return a.titleKey < b.titleKey;
        return coll.compare(a.track->path, b.track->path) < 0;
    });
    QList<Track> out;
    out.reserve(rows.size());
    for (const Row &r : rows)
        out << *r.track;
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
    if (!m_loaded)
        const_cast<MusicIndex *>(this)->ensureLoaded();
    struct Acc {
        Group group;
        bool coverHasArt = false;
        int coverNumber = 0;
    };
    QHash<QString, Acc> map;
    for (const Track &t : m_tracks) {
        if (within.active && groupKey(t, within.field) != within.key)
            continue;
        const QString key = groupKey(t, field);
        Acc &acc = map[key];
        Group &g = acc.group;
        const bool hasArt = !t.art.isEmpty();
        if (!g.count) {
            g.key = key;
            g.name = displayFor(t, field);
            g.cover = t.path;
            g.artist = t.displayAlbumArtist();
            acc.coverHasArt = hasArt;
            acc.coverNumber = t.number;
        } else {
            if (field == Album && t.albumArtist.isEmpty() && t.displayAlbumArtist() != g.artist)
                g.artist = tr("Various Artists");
            // Prefer a track with a cover, then the album's first track.
            if ((!acc.coverHasArt && hasArt) ||
                (acc.coverHasArt == hasArt && t.number && (!acc.coverNumber || t.number < acc.coverNumber))) {
                g.cover = t.path;
                acc.coverHasArt = hasArt;
                acc.coverNumber = t.number;
            }
        }
        if (t.year && (!g.year || t.year < g.year))
            g.year = t.year;
        ++g.count;
    }

    struct Row {
        Group group;
        bool unknown = false;
        QCollatorSortKey nameKey;
    };
    const QCollator &coll = textCollator();
    QList<Row> rows;
    rows.reserve(map.size());
    for (auto it = map.begin(); it != map.end(); ++it) {
        Group g = std::move(it.value().group);
        const bool unk = g.key.isEmpty() || g.key.startsWith('\n');
        QCollatorSortKey nk = coll.sortKey(g.name);
        rows.append({std::move(g), unk, std::move(nk)});
    }
    std::sort(rows.begin(), rows.end(), [&coll](const Row &a, const Row &b) {
        // "Unknown …" (no tag) goes last.
        if (a.unknown != b.unknown)
            return b.unknown;
        if (a.nameKey != b.nameKey)
            return a.nameKey < b.nameKey;
        return coll.compare(a.group.artist, b.group.artist) < 0;
    });
    QList<Group> out;
    out.reserve(rows.size());
    for (Row &r : rows)
        out.append(std::move(r.group));
    return out;
}

bool MusicIndex::hasTrackIn(Field field, const QString &key) const
{
    if (!m_loaded)
        const_cast<MusicIndex *>(this)->ensureLoaded();
    for (const Track &t : m_tracks)
        if (groupKey(t, field) == key)
            return true;
    return false;
}

QString MusicIndex::firstTrackPathIn(Field field, const QString &key) const
{
    if (!m_loaded)
        const_cast<MusicIndex *>(this)->ensureLoaded();
    QString best;
    bool bestHasArt = false;
    int bestNum = 0;
    for (const Track &t : m_tracks) {
        if (groupKey(t, field) != key)
            continue;
        const bool hasArt = !t.art.isEmpty();
        if (best.isEmpty() || (!bestHasArt && hasArt) ||
            (bestHasArt == hasArt && t.number && (!bestNum || t.number < bestNum))) {
            best = t.path;
            bestHasArt = hasArt;
            bestNum = t.number;
        }
    }
    return best;
}

QHash<QString, QStringList> MusicIndex::samplePaths(Field field, int n) const
{
    if (!m_loaded)
        const_cast<MusicIndex *>(this)->ensureLoaded();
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
    if (!m_loaded)
        const_cast<MusicIndex *>(this)->ensureLoaded();
    for (const Track &t : m_tracks)
        if (groupKey(t, field) == key)
            return displayFor(t, field);
    return key.section('\n', 0, 0);
}

QList<MusicIndex::Track> MusicIndex::tracksIn(Field field, const QString &key, const Within &within) const
{
    if (!m_loaded)
        const_cast<MusicIndex *>(this)->ensureLoaded();
    QList<const Track *> matched;
    QHash<QString, int> years;
    for (auto it = m_tracks.constBegin(); it != m_tracks.constEnd(); ++it) {
        const Track &t = *it;
        if (groupKey(t, field) != key || (within.active && groupKey(t, within.field) != within.key))
            continue;
        matched << &t;
        if (field != Album && t.year) {
            int &y = years[albumKey(t.album, t.albumArtist)];
            if (!y || t.year < y)
                y = t.year;
        }
    }
    struct Row {
        const Track *track;
        int albumYear = INT_MAX;
        QCollatorSortKey artistKey;
        QCollatorSortKey albumKeySort;
        QCollatorSortKey titleKey;
    };
    const QCollator &coll = textCollator();
    const QCollatorSortKey emptyKey = coll.sortKey(QString());
    QList<Row> rows;
    rows.reserve(matched.size());
    for (const Track *t : matched) {
        const int y = field != Album ? years.value(albumKey(t->album, t->albumArtist)) : 0;
        rows.append({t, y ? y : INT_MAX, field == Genre ? coll.sortKey(t->displayArtist()) : emptyKey,
                     field != Album ? coll.sortKey(t->displayAlbum()) : emptyKey, coll.sortKey(t->displayTitle())});
    }
    std::sort(rows.begin(), rows.end(), [field, &coll](const Row &a, const Row &b) {
        if (field == Genre && a.artistKey != b.artistKey)
            return a.artistKey < b.artistKey;
        if (field != Album) {
            if (a.albumYear != b.albumYear)
                return a.albumYear < b.albumYear;
            if (a.albumKeySort != b.albumKeySort)
                return a.albumKeySort < b.albumKeySort;
        }
        if (a.track->number != b.track->number)
            return (a.track->number ? a.track->number : INT_MAX) < (b.track->number ? b.track->number : INT_MAX);
        if (a.titleKey != b.titleKey)
            return a.titleKey < b.titleKey;
        return coll.compare(a.track->path, b.track->path) < 0;
    });
    QList<Track> out;
    out.reserve(rows.size());
    for (const Row &r : rows)
        out << *r.track;
    return out;
}
