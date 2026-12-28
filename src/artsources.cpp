#include "artsources.h"
#include "artistimages.h"
#include "prefs.h"
#include "version.h"

#include <QElapsedTimer>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLocale>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QObject>
#include <QPointer>
#include <QRegularExpression>
#include <QSharedPointer>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

namespace ArtSources {

namespace {

// MusicBrainz and Discogs ask every program to name itself.
const char *const kUserAgent = "Konos/" KONOS_VERSION " ( desktop media player )";

// TheAudioDB's public key for free use.
const char *const kAudioDb = "https://www.theaudiodb.com/api/v1/json/123/";

QString fanartKey() { return prefs().string("art/fanartKey").trimmed(); }
QString discogsToken() { return prefs().string("art/discogsToken").trimmed(); }

QNetworkRequest request(const QUrl &url, int timeoutMs = 20000)
{
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::UserAgentHeader, kUserAgent);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setRawHeader("Accept", "application/json");
    req.setTransferTimeout(timeoutMs);
    return req;
}

QUrl withQuery(QString base, const QList<QPair<QString, QString>> &items)
{
    QUrl url(base);
    QUrlQuery q;
    for (const auto &kv : items)
        q.addQueryItem(kv.first, kv.second);
    url.setQuery(q);
    return url;
}

QNetworkRequest fanartRequest(const QUrl &url)
{
    QNetworkRequest req = request(url);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::SameOriginRedirectPolicy);
    req.setRawHeader("api-key", fanartKey().toUtf8());
    return req;
}

void capReply(QNetworkReply *reply, qint64 maxBytes)
{
    QObject::connect(reply, &QNetworkReply::downloadProgress, reply, [reply, maxBytes](qint64 got, qint64 total) {
        if (got > maxBytes || total > maxBytes) {
            reply->setProperty("tooBig", true);
            reply->abort();
        }
    });
}

void bindReplyLifetime(QNetworkReply *reply, QObject *context)
{
    QObject::connect(reply, &QNetworkReply::finished, reply, &QObject::deleteLater);
    if (context) {
        // QueuedConnection avoids invoking finished() slots synchronously on a half-destroyed receiver.
        QObject::connect(context, &QObject::destroyed, reply, &QNetworkReply::abort, Qt::QueuedConnection);
    }
}

// GETs JSON from a source and hands over the document, or an error naming it.
void getJson(QObject *context, const QString &source, QNetworkRequest req,
             std::function<void(const QJsonDocument &, const QString &error)> done)
{
    QNetworkReply *reply = ArtistImages::instance().network()->get(req);
    capReply(reply, 8 << 20);
    bindReplyLifetime(reply, context);
    QObject::connect(reply, &QNetworkReply::finished, context, [reply, source, done] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status == 401 || status == 403) {
            done({}, QObject::tr("%1 didn't accept the key. Check it in Settings → Library.").arg(label(source)));
            return;
        }
        if (status == 404) { // Fanart.tv: nothing for this artist or album
            done({}, QString());
            return;
        }
        if (reply->property("tooBig").toBool() || reply->error() != QNetworkReply::NoError) {
            done({}, QObject::tr("Couldn't reach %1 (%2).").arg(label(source), reply->errorString()));
            return;
        }
        done(QJsonDocument::fromJson(reply->readAll()), QString());
    });
}

QString year(const QString &date) { return date.left(4); }

QString joined(const QStringList &parts)
{
    QStringList out;
    for (const QString &p : parts)
        if (!p.trimmed().isEmpty())
            out << p.trimmed();
    return out.join(" · ");
}

bool tagged(const QString &query, const QString &album, const QString &artist)
{
    return !album.isEmpty() && query == QString(album + " " + artist).trimmed();
}

QString quoted(QString s) { return "\"" + s.replace('"', ' ') + "\""; }

// Discogs tells artists with one name apart as "Name (2)", "Name (3)".
QString withoutDiscogsNumber(QString name)
{
    static const QRegularExpression suffix(" \\(\\d+\\)$");
    return name.remove(suffix);
}

// Fanart.tv's small copy of a picture lives under /preview/ instead of /fanart/.
QString fanartPreview(QString url) { return url.replace("/fanart/", "/preview/"); }

// The picture with the most likes on Fanart.tv.
QJsonArray byLikes(QJsonArray pictures)
{
    QList<QJsonValue> list(pictures.begin(), pictures.end());
    std::stable_sort(list.begin(), list.end(), [](const QJsonValue &a, const QJsonValue &b) {
        return a.toObject().value("likes").toString().toInt() > b.toObject().value("likes").toString().toInt();
    });
    QJsonArray out;
    for (const QJsonValue &v : list)
        out.append(v);
    return out;
}

QNetworkRequest discogsRequest(const QUrl &url)
{
    QNetworkRequest req = request(url);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::SameOriginRedirectPolicy);
    req.setRawHeader("Authorization", "Discogs token=" + discogsToken().toUtf8());
    return req;
}

bool discogsBlank(const QString &url) { return url.isEmpty() || url.contains("spacer.gif"); }

// ---------------------------------------------------------------------------
// Artists

void deezerArtists(QObject *context, const QString &query, Done done)
{
    getJson(context, Deezer, request(withQuery("https://api.deezer.com/search/artist", {{"q", query}, {"limit", "24"}})),
            [done](const QJsonDocument &doc, const QString &error) {
        QList<Result> out;
        for (const QJsonValue &v : doc.object().value("data").toArray()) {
            const QJsonObject o = v.toObject();
            const QString thumb = o.value("picture_medium").toString();
            if (thumb.isEmpty() || thumb.contains("/artist//")) // Deezer's blank placeholder
                continue;
            const int fans = o.value("nb_fan").toInt();
            QString full = o.value("picture_xl").toString();
            if (full.isEmpty())
                full = o.value("picture_big").toString();
            if (full.isEmpty())
                full = thumb;
            out << Result{Deezer, o.value("name").toString(),
                          fans > 0 ? QObject::tr("%1 fans").arg(QLocale().toString(fans)) : QString(), thumb, full};
        }
        done(out, error);
    });
}

void audioDbArtists(QObject *context, const QString &query, Done done)
{
    getJson(context, AudioDb, request(withQuery(QString(kAudioDb) + "search.php", {{"s", query}})),
            [done](const QJsonDocument &doc, const QString &error) {
        QList<Result> out;
        for (const QJsonValue &v : doc.object().value("artists").toArray()) {
            const QJsonObject o = v.toObject();
            const QString genre = o.value("strGenre").toString();
            const QString formed = o.value("intFormedYear").toString();
            for (const char *field : {"strArtistThumb", "strArtistWideThumb", "strArtistCutout"}) {
                const QString pic = o.value(field).toString();
                if (!pic.isEmpty())
                    out << Result{AudioDb, o.value("strArtist").toString(), joined({genre, formed}), pic + "/small", pic};
            }
        }
        done(out, error);
    });
}

// Fanart.tv files pictures under MusicBrainz ids: find the artists there
// first, then ask Fanart.tv for each one's pictures.
void fanartArtists(QObject *context, const QString &query, Done done)
{
    QPointer<QObject> self(context);
    musicBrainz(context, "artist/", {{"query", query}, {"limit", "6"}},
                [self, done](const QJsonObject &reply, const QString &error) {
        if (!self)
            return;
        const QJsonArray artists = reply.value("artists").toArray();
        if (!error.isEmpty() || artists.isEmpty()) {
            done({}, error);
            return;
        }
        auto results = QSharedPointer<QList<Result>>::create();
        auto errors = QSharedPointer<QString>::create();
        auto pending = QSharedPointer<int>::create(int(artists.size()));
        for (const QJsonValue &a : artists) {
            const QJsonObject artist = a.toObject();
            const QString name = artist.value("name").toString();
            const QString about = joined({artist.value("disambiguation").toString(), artist.value("country").toString()});
            getJson(self, Fanart,
                    fanartRequest(QUrl("https://webservice.fanart.tv/v3/music/" + artist.value("id").toString())),
                    [done, results, errors, pending, name, about](const QJsonDocument &doc, const QString &error) {
                if (!error.isEmpty())
                    *errors = error;
                for (const QJsonValue &p : byLikes(doc.object().value("artistthumb").toArray())) {
                    const QString url = p.toObject().value("url").toString();
                    if (!url.isEmpty())
                        *results << Result{Fanart, name, about, fanartPreview(url), url};
                }
                if (--*pending == 0)
                    done(*results, results->isEmpty() ? *errors : QString());
            });
        }
    });
}

void discogsArtists(QObject *context, const QString &query, Done done)
{
    getJson(context, Discogs,
            discogsRequest(withQuery("https://api.discogs.com/database/search",
                                     {{"q", query}, {"type", "artist"}, {"per_page", "24"}})),
            [done](const QJsonDocument &doc, const QString &error) {
        QList<Result> out;
        for (const QJsonValue &v : doc.object().value("results").toArray()) {
            const QJsonObject o = v.toObject();
            const QString full = o.value("cover_image").toString();
            if (discogsBlank(full))
                continue;
            const QString thumb = o.value("thumb").toString();
            out << Result{Discogs, o.value("title").toString(), QString(), discogsBlank(thumb) ? full : thumb, full};
        }
        done(out, error);
    });
}

// ---------------------------------------------------------------------------
// Albums

void musicBrainzAlbums(QObject *context, const QString &query, const QString &album, const QString &artist,
                       const QString &source, Done done);

void deezerAlbums(QObject *context, const QString &query, const QString &album, const QString &artist, Done done)
{
    const QString q = tagged(query, album, artist)
                          ? "album:" + quoted(album) + (artist.isEmpty() ? QString() : " artist:" + quoted(artist))
                          : query;
    getJson(context, Deezer, request(withQuery("https://api.deezer.com/search/album", {{"q", q}, {"limit", "24"}})),
            [done](const QJsonDocument &doc, const QString &error) {
        QList<Result> out;
        for (const QJsonValue &v : doc.object().value("data").toArray()) {
            const QJsonObject o = v.toObject();
            const QString thumb = o.value("cover_medium").toString();
            if (thumb.isEmpty() || thumb.contains("/cover//"))
                continue;
            QString full = o.value("cover_xl").toString();
            if (full.isEmpty())
                full = o.value("cover_big").toString();
            if (full.isEmpty())
                full = thumb;
            out << Result{Deezer, o.value("title").toString(), o.value("artist").toObject().value("name").toString(),
                          thumb, full};
        }
        done(out, error);
    });
}

void iTunesAlbums(QObject *context, const QString &query, Done done)
{
    getJson(context, ITunes,
            request(withQuery("https://itunes.apple.com/search",
                              {{"term", query}, {"entity", "album"}, {"media", "music"}, {"limit", "24"}})),
            [done](const QJsonDocument &doc, const QString &error) {
        QList<Result> out;
        for (const QJsonValue &v : doc.object().value("results").toArray()) {
            const QJsonObject o = v.toObject();
            QString art = o.value("artworkUrl100").toString();
            if (!art.contains("100x100"))
                continue;
            // Apple serves any size asked for, up to the original.
            QString thumb = art, full = art;
            thumb.replace("100x100bb", "250x250bb");
            full.replace("100x100bb", "1400x1400bb");
            out << Result{ITunes, o.value("collectionName").toString(),
                          joined({o.value("artistName").toString(), year(o.value("releaseDate").toString())}), thumb, full};
        }
        done(out, error);
    });
}

void audioDbAlbums(QObject *context, const QString &query, const QString &album, const QString &artist, Done done)
{
    // TheAudioDB looks albums up by artist (and title), not free text.
    QList<QPair<QString, QString>> q;
    if (tagged(query, album, artist) && !artist.isEmpty())
        q = {{"s", artist}, {"a", album}};
    else
        q = {{"s", query}};
    getJson(context, AudioDb, request(withQuery(QString(kAudioDb) + "searchalbum.php", q)),
            [done](const QJsonDocument &doc, const QString &error) {
        QList<Result> out;
        for (const QJsonValue &v : doc.object().value("album").toArray()) {
            const QJsonObject o = v.toObject();
            const QString pic = o.value("strAlbumThumb").toString();
            if (pic.isEmpty())
                continue;
            out << Result{AudioDb, o.value("strAlbum").toString(),
                          joined({o.value("strArtist").toString(), o.value("intYearReleased").toString()}),
                          pic + "/small", pic};
        }
        done(out, error);
    });
}

void discogsAlbums(QObject *context, const QString &query, const QString &album, const QString &artist, Done done)
{
    // Masters: an album once, however many pressings it had.
    QList<QPair<QString, QString>> q = {{"type", "master"}, {"per_page", "24"}};
    if (tagged(query, album, artist)) {
        q << qMakePair(QString("release_title"), album);
        if (!artist.isEmpty())
            q << qMakePair(QString("artist"), artist);
    } else {
        q << qMakePair(QString("q"), query);
    }
    getJson(context, Discogs, discogsRequest(withQuery("https://api.discogs.com/database/search", q)),
            [done](const QJsonDocument &doc, const QString &error) {
        QList<Result> out;
        for (const QJsonValue &v : doc.object().value("results").toArray()) {
            const QJsonObject o = v.toObject();
            const QString full = o.value("cover_image").toString();
            if (discogsBlank(full))
                continue;
            const QString thumb = o.value("thumb").toString();
            // Discogs titles are "Artist - Album".
            const QString title = o.value("title").toString();
            const int dash = title.indexOf(" - ");
            out << Result{Discogs, dash > 0 ? title.mid(dash + 3) : title,
                          joined({dash > 0 ? withoutDiscogsNumber(title.left(dash)) : QString(),
                                  o.value("year").toString()}),
                          discogsBlank(thumb) ? full : thumb, full};
        }
        done(out, error);
    });
}

// MusicBrainz release groups, then each one's cover on the Cover Art Archive
// (source MusicBrainz) or on Fanart.tv (source Fanart).
void musicBrainzAlbums(QObject *context, const QString &query, const QString &album, const QString &artist,
                       const QString &source, Done done)
{
    const QString q = tagged(query, album, artist)
                          ? "releasegroup:" + quoted(album) + (artist.isEmpty() ? QString() : " AND artist:" + quoted(artist))
                          : query;
    QPointer<QObject> self(context);
    musicBrainz(context, "release-group/", {{"query", q}, {"limit", source == Fanart ? "12" : "24"}},
                [self, done, source, album](const QJsonObject &reply, const QString &error) {
        if (!self)
            return;
        if (!error.isEmpty()) {
            done({}, error);
            return;
        }
        // Albums with this very title first (MusicBrainz's order otherwise).
        QList<QJsonObject> groups, rest;
        for (const QJsonValue &v : reply.value("release-groups").toArray()) {
            const QJsonObject g = v.toObject();
            if (g.value("primary-type").toString() == "Album" &&
                g.value("title").toString().compare(album, Qt::CaseInsensitive) == 0)
                groups << g;
            else
                rest << g;
        }
        groups << rest;
        if (groups.isEmpty()) {
            done({}, QString());
            return;
        }
        auto info = [](const QJsonObject &g) {
            QString credit;
            for (const QJsonValue &c : g.value("artist-credit").toArray())
                credit += c.toObject().value("name").toString() + c.toObject().value("joinphrase").toString();
            return joined({credit, year(g.value("first-release-date").toString()), g.value("primary-type").toString()});
        };
        if (source == MusicBrainz) {
            // The Cover Art Archive has a fixed address for each album's front
            // cover; the picker hides those that turn out to have none.
            QList<Result> out;
            for (const QJsonObject &g : groups) {
                const QString front = "https://coverartarchive.org/release-group/" + g.value("id").toString() + "/front";
                out << Result{MusicBrainz, g.value("title").toString(), info(g), front + "-250", front};
            }
            done(out, QString());
            return;
        }
        auto results = QSharedPointer<QList<Result>>::create();
        auto errors = QSharedPointer<QString>::create();
        auto pending = QSharedPointer<int>::create(int(groups.size()));
        for (const QJsonObject &g : groups) {
            const QString id = g.value("id").toString();
            const QString title = g.value("title").toString(), about = info(g);
            getJson(self, Fanart, fanartRequest(QUrl("https://webservice.fanart.tv/v3/music/albums/" + id)),
                    [done, results, errors, pending, id, title, about](const QJsonDocument &doc, const QString &error) {
                if (!error.isEmpty())
                    *errors = error;
                const QJsonObject albums = doc.object().value("albums").toObject();
                for (const QJsonValue &p : byLikes(albums.value(id).toObject().value("albumcover").toArray())) {
                    const QString url = p.toObject().value("url").toString();
                    if (!url.isEmpty())
                        *results << Result{Fanart, title, about, fanartPreview(url), url};
                }
                if (--*pending == 0)
                    done(*results, results->isEmpty() ? *errors : QString());
            });
        }
    });
}

} // namespace

// ---------------------------------------------------------------------------

QString normalised(const QString &name)
{
    QString out;
    for (const QChar ch : name.toCaseFolded())
        if (ch.isLetterOrNumber())
            out += ch;
    return out;
}

QString label(const QString &source)
{
    if (source == Deezer)
        return QStringLiteral("Deezer");
    if (source == ITunes)
        return QStringLiteral("iTunes");
    if (source == AudioDb)
        return QStringLiteral("TheAudioDB");
    if (source == MusicBrainz)
        return QStringLiteral("MusicBrainz");
    if (source == Fanart)
        return QStringLiteral("Fanart.tv");
    if (source == Discogs)
        return QStringLiteral("Discogs");
    if (source == TvMaze)
        return QStringLiteral("TVMaze");
    return source;
}

bool enabled(const QString &source)
{
    if (source == Fanart)
        return prefs().flag("art/fanart") && !fanartKey().isEmpty();
    if (source == Discogs)
        return prefs().flag("art/discogs") && !discogsToken().isEmpty();
    return source == Deezer || source == ITunes || source == AudioDb || source == MusicBrainz || source == TvMaze;
}

QStringList artistSources()
{
    QStringList out;
    for (const QString &s : {Deezer, AudioDb, Fanart, Discogs})
        if (enabled(s))
            out << s;
    return out;
}

QStringList albumSources()
{
    QStringList out;
    for (const QString &s : {MusicBrainz, Deezer, ITunes, AudioDb, Fanart, Discogs})
        if (enabled(s))
            out << s;
    return out;
}

QStringList videoSources()
{
    QStringList out;
    for (const QString &s : {ITunes, TvMaze})
        if (enabled(s))
            out << s;
    return out;
}

QString cleanVideoQuery(const QString &folderName)
{
    QString s = folderName.trimmed();
    if (s.isEmpty())
        return {};
    static const QRegularExpression brackets(QStringLiteral("\\[[^\\]]*\\]|\\([^)]*\\)"));
    s.remove(brackets);
    s.replace('.', ' ');
    s.replace('_', ' ');
    static const QRegularExpression releaseNoise(
        QStringLiteral("\\b(2160p|1080p|720p|480p|4k|uhd|hdr10?|bluray|blu-ray|bdrip|brrip|web-dl|webrip|dvdrip|"
                       "remux|x264|x265|h264|h265|hevc|av1|aac|dts|ac3|complete|season\\s*\\d+|s\\d{1,2}(?:e\\d{1,2})?)\\b.*$"),
        QRegularExpression::CaseInsensitiveOption);
    s.remove(releaseNoise);
    static const QRegularExpression trailingYear(QStringLiteral("(?:\\s+-)?\\s+(19|20)\\d{2}\\s*$"));
    s.remove(trailingYear);
    static const QRegularExpression trailingDash(QStringLiteral("[\\s\\-–—]+$"));
    s.remove(trailingDash);
    static const QRegularExpression spaces(QStringLiteral("\\s+"));
    s = s.simplified().replace(spaces, QStringLiteral(" "));
    return s.isEmpty() ? folderName.trimmed() : s;
}

static void iTunesVideos(QObject *context, const QString &query, Done done)
{
    getJson(context, ITunes,
            request(withQuery("https://itunes.apple.com/search",
                              {{"term", query}, {"entity", "movie,tvSeason"}, {"limit", "24"}})),
            [done](const QJsonDocument &doc, const QString &error) {
        QList<Result> out;
        for (const QJsonValue &v : doc.object().value("results").toArray()) {
            const QJsonObject o = v.toObject();
            QString art = o.value("artworkUrl100").toString();
            if (!art.contains("100x100"))
                continue;
            QString thumb = art, full = art;
            thumb.replace("100x100bb", "300x300bb");
            full.replace("100x100bb", "1200x1200bb");
            const bool isMovie = o.value("kind").toString() == QLatin1String("feature-movie") ||
                                 o.value("wrapperType").toString() == QLatin1String("track");
            QString title = isMovie ? o.value("trackName").toString() : o.value("collectionName").toString();
            if (title.isEmpty())
                title = o.value("artistName").toString();
            const QString type = isMovie ? QObject::tr("Movie") : QObject::tr("TV Show");
            out << Result{ITunes, title, joined({type, year(o.value("releaseDate").toString())}), thumb, full};
        }
        done(out, error);
    });
}

static void tvMazeShows(QObject *context, const QString &query, Done done)
{
    getJson(context, TvMaze, request(withQuery("https://api.tvmaze.com/search/shows", {{"q", query}})),
            [done](const QJsonDocument &doc, const QString &error) {
        QList<Result> out;
        for (const QJsonValue &v : doc.array()) {
            const QJsonObject show = v.toObject().value("show").toObject();
            const QJsonObject image = show.value("image").toObject();
            const QString thumb = image.value("medium").toString();
            const QString full = image.value("original").toString();
            if (thumb.isEmpty() && full.isEmpty())
                continue;
            out << Result{TvMaze, show.value("name").toString(),
                          joined({QObject::tr("TV Show"), year(show.value("premiered").toString())}),
                          thumb.isEmpty() ? full : thumb, full.isEmpty() ? thumb : full};
        }
        done(out, error);
    });
}

void searchVideos(QObject *context, const QString &source, const QString &query, Done done)
{
    if (source == ITunes)
        iTunesVideos(context, query, done);
    else if (source == TvMaze)
        tvMazeShows(context, query, done);
    else
        done({}, QString());
}

void searchArtists(QObject *context, const QString &source, const QString &query, Done done)
{
    if (source == Deezer)
        deezerArtists(context, query, done);
    else if (source == AudioDb)
        audioDbArtists(context, query, done);
    else if (source == Fanart)
        fanartArtists(context, query, done);
    else if (source == Discogs)
        discogsArtists(context, query, done);
    else
        done({}, QString());
}

void searchAlbums(QObject *context, const QString &source, const QString &query, const QString &album,
                  const QString &artist, Done done)
{
    if (source == MusicBrainz || source == Fanart)
        musicBrainzAlbums(context, query, album, artist, source, done);
    else if (source == Deezer)
        deezerAlbums(context, query, album, artist, done);
    else if (source == ITunes)
        iTunesAlbums(context, query, done);
    else if (source == AudioDb)
        audioDbAlbums(context, query, album, artist, done);
    else if (source == Discogs)
        discogsAlbums(context, query, album, artist, done);
    else
        done({}, QString());
}

void findArtistPicture(QObject *context, const QString &source, const QString &name,
                       std::function<void(const QString &url, bool failed)> done)
{
    const QString want = normalised(name);
    // Only an exact name match: a wrong face is worse than none.
    auto pick = [want, done](const QList<Result> &results, const QString &error) {
        for (const Result &r : results)
            if (normalised(withoutDiscogsNumber(r.title)) == want) {
                done(r.full, false);
                return;
            }
        done(QString(), !error.isEmpty());
    };
    if (source == Fanart)
        fanartArtists(context, "artist:" + quoted(name), pick);
    else
        searchArtists(context, source, name, pick);
}

QNetworkReply *get(const QString &url, int timeoutMs)
{
    const QUrl u(url);
    const QString scheme = u.scheme().toLower();
    if (!u.isValid() || (scheme != QLatin1String("http") && scheme != QLatin1String("https")) || u.host().isEmpty())
        return nullptr;
    QNetworkRequest req = request(u, timeoutMs);
    req.setRawHeader("Accept", "image/*");
    QNetworkReply *reply = ArtistImages::instance().network()->get(req);
    capReply(reply, 16 << 20);
    return reply;
}

void download(QObject *context, const QString &url, std::function<void(const QByteArray &, const QString &)> done)
{
    // A Cover Art Archive front cover: 1200 pixels across, else 500, else the
    // picture as uploaded (older uploads lack the bigger sizes).
    const bool archive = url.contains("coverartarchive.org/") && url.endsWith("/front");
    const QStringList tries = archive ? QStringList{url + "-1200", url + "-500", url} : QStringList{url};
    auto attempt = QSharedPointer<std::function<void(int)>>::create();
    QWeakPointer<std::function<void(int)>> weakAttempt(attempt);
    QPointer<QObject> self(context);
    *attempt = [self, tries, done, weakAttempt](int step) {
        auto strong = weakAttempt.toStrongRef();
        if (!self || !strong)
            return;
        const QUrl u(tries[step]);
        const QString scheme = u.scheme().toLower();
        if (!u.isValid() || (scheme != "http" && scheme != "https") || u.host().isEmpty()) {
            done({}, QObject::tr("Invalid picture address."));
            return;
        }
        QNetworkReply *reply = get(tries[step]);
        if (!reply) {
            done({}, QObject::tr("Invalid picture address."));
            return;
        }
        bindReplyLifetime(reply, self);
        QObject::connect(reply, &QNetworkReply::finished, self, [reply, tries, done, strong, step] {
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (!reply->property("tooBig").toBool() && reply->error() == QNetworkReply::NoError) {
                done(reply->readAll(), {});
            } else if (status == 404 && step + 1 < tries.size()) {
                (*strong)(step + 1);
            } else {
                done({}, QObject::tr("Couldn't download the picture (%1).").arg(reply->errorString()));
            }
        });
    };
    (*attempt)(0);
}

void musicBrainz(QObject *context, const QString &path, const QList<QPair<QString, QString>> &query,
                 std::function<void(const QJsonObject &reply, const QString &error)> done, int attempt)
{
    static QElapsedTimer clock = [] {
        QElapsedTimer t;
        t.start();
        return t;
    }();
    static qint64 nextRequest = 0;
    const qint64 now = clock.elapsed();
    // When it's busy (503, its rate limit), wait longer and ask again, advancing
    // nextRequest past the scheduled fire time so subsequent calls stay >= 1.1s apart.
    const qint64 fireAt = qMax(now, nextRequest) + qint64(attempt) * 1500;
    const qint64 wait = fireAt - now;
    nextRequest = fireAt + 1100;
    QPointer<QObject> self(context);
    QTimer::singleShot(int(wait), context, [self, path, query, done, attempt] {
        if (!self)
            return;
        QList<QPair<QString, QString>> items = query;
        items << qMakePair(QString("fmt"), QString("json"));
        QNetworkReply *reply = ArtistImages::instance().network()->get(
            request(withQuery("https://musicbrainz.org/ws/2/" + path, items)));
        capReply(reply, 8 << 20);
        bindReplyLifetime(reply, self);
        QObject::connect(reply, &QNetworkReply::finished, self, [self, reply, path, query, done, attempt] {
            const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (status == 503 && attempt < 3)
                musicBrainz(self, path, query, done, attempt + 1);
            else if (status == 503)
                done({}, QObject::tr("MusicBrainz is busy; try again in a moment."));
            else if (reply->property("tooBig").toBool() || reply->error() != QNetworkReply::NoError)
                done({}, QObject::tr("Couldn't reach MusicBrainz (%1).").arg(reply->errorString()));
            else
                done(QJsonDocument::fromJson(reply->readAll()).object(), QString());
        });
    });
}

} // namespace ArtSources
