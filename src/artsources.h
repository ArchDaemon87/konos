#pragma once

#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>
#include <functional>

class QObject;
class QNetworkReply;

// Where Konos finds artist pictures and album covers on the web.
//
//   Deezer, iTunes, TheAudioDB, MusicBrainz (with the Cover Art Archive)
//     need no account and are always on.
//   Fanart.tv and Discogs need a free key from the user. They're off until the
//     user turns them on in Settings → Library and pastes a key.
namespace ArtSources {

// Source ids, as stored in settings and shown in the pickers.
inline const QString Deezer = QStringLiteral("deezer");
inline const QString ITunes = QStringLiteral("itunes");
inline const QString AudioDb = QStringLiteral("audiodb");
inline const QString MusicBrainz = QStringLiteral("musicbrainz");
inline const QString Fanart = QStringLiteral("fanart");
inline const QString Discogs = QStringLiteral("discogs");
inline const QString TvMaze = QStringLiteral("tvmaze");

QString label(const QString &source); // "Deezer", "Fanart.tv", …
bool enabled(const QString &source);  // keyless: always; keyed: switched on and a key entered
QStringList artistSources();          // enabled sources with artist pictures, in search order
QStringList albumSources();           // enabled sources with album covers, in search order
QStringList videoSources();           // enabled sources with movie/TV box art, in search order

// One picture found by a search.
struct Result {
    QString source;   // id, above
    QString title;    // artist or album name
    QString subtitle; // album's artist, year, fans, … (may be empty)
    QString thumb;    // small picture URL, for the grid
    QString full;     // large picture URL, to keep
};
using Done = std::function<void(const QList<Result> &results, const QString &error)>;

// Pictures of artists named like query.
void searchArtists(QObject *context, const QString &source, const QString &query, Done done);
// Album covers. album/artist: the album's own tags, when query is still them;
// query: what's typed in the search box.
void searchAlbums(QObject *context, const QString &source, const QString &query, const QString &album,
                  const QString &artist, Done done);
// Movie and TV show box art / posters for video folders.
void searchVideos(QObject *context, const QString &source, const QString &query, Done done);
// Strips release tags, brackets, and separators from a folder name for cleaner searches.
QString cleanVideoQuery(const QString &folderName);

// The automatic artist lookup's fallback: the large picture URL of an artist
// with exactly this name on one of the sources after Deezer, or empty.
// failed: the source couldn't be asked (offline, refused, over its limit).
void findArtistPicture(QObject *context, const QString &source, const QString &name,
                       std::function<void(const QString &url, bool failed)> done);

// Downloads a picture (following redirects). Cover Art Archive "…/front"
// links get the biggest size there is.
void download(QObject *context, const QString &url, std::function<void(const QByteArray &, const QString &error)> done);
QNetworkReply *get(const QString &url, int timeoutMs = 60000);

// A request to the MusicBrainz web service, queued so requests go out at most
// once a second, as MusicBrainz asks (shared by every caller).
void musicBrainz(QObject *context, const QString &path, const QList<QPair<QString, QString>> &query,
                 std::function<void(const QJsonObject &reply, const QString &error)> done, int attempt = 0);

// "AC/DC" and "ac-dc" are the same artist; so are "Sigur Rós" and "sigur rós".
QString normalised(const QString &name);

} // namespace ArtSources
