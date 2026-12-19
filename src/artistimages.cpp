#include "datafile.h"
#include "artistimages.h"
#include "artsources.h"
#include "netfeeds.h"
#include "version.h"
#include "library.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QStandardPaths>
#include <QUrl>
#include <QUrlQuery>

namespace {
using ArtSources::normalised;

QNetworkRequest request(const QUrl &url)
{
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::UserAgentHeader, "Konos/" KONOS_VERSION);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setTransferTimeout(15000);
    return req;
}
} // namespace

ArtistImages &ArtistImages::instance()
{
    static ArtistImages images;
    return images;
}

ArtistImages::ArtistImages()
{
    m_cacheDir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/artists");
    QDir().mkpath(m_cacheDir);
    const QStringList existing = QDir(m_cacheDir).entryList(QDir::Files | QDir::NoDotAndDotDot);
    m_diskFiles.reserve(existing.size());
    for (const QString &f : existing)
        m_diskFiles.insert(f);
    // Stay well under Deezer's limit (50 requests per 5 s).
    m_pace.setSingleShot(true);
    m_pace.setInterval(150);
    connect(&m_pace, &QTimer::timeout, this, &ArtistImages::next);
}

QString ArtistImages::cacheBase(const QString &name) const
{
    return m_cacheDir + QLatin1Char('/') +
           QString::fromLatin1(QCryptographicHash::hash(normalised(name).toUtf8(), QCryptographicHash::Md5).toHex());
}

QString ArtistImages::image(const QString &name, const QStringList &trackPaths)
{
    const QString norm = normalised(name);
    if (norm.isEmpty())
        return {};
    if (const auto it = m_known.constFind(norm); it != m_known.constEnd())
        return *it;

    const QString hash = QString::fromLatin1(QCryptographicHash::hash(norm.toUtf8(), QCryptographicHash::Md5).toHex());
    const QString userName = hash + QStringLiteral(".user.jpg");
    // 0. One the user picked.
    if (m_diskFiles.contains(userName)) {
        const QString p = m_cacheDir + QLatin1Char('/') + userName;
        if (QFile::exists(p))
            return m_known[norm] = p;
        m_diskFiles.remove(userName);
    }

    // 1. A picture in the artist's own folder (Artist/Album/track → Artist/artist.jpg).
    static const QStringList names = {"artist.jpg", "artist.png", "artist.webp", "Artist.jpg", "Artist.png"};
    QSet<QString> dirs;
    for (const QString &p : trackPaths) {
        const qsizetype s1 = p.lastIndexOf('/');
        if (s1 <= 0)
            continue;
        const QString albumDir = p.left(s1);
        dirs.insert(albumDir);
        const qsizetype s2 = albumDir.lastIndexOf('/');
        if (s2 > 0)
            dirs.insert(albumDir.left(s2));
        if (dirs.size() >= 8)
            break;
    }
    for (const QString &d : dirs)
        for (const QString &n : names)
            if (QFile::exists(d + QLatin1Char('/') + n))
                return m_known[norm] = d + QLatin1Char('/') + n;

    // 2. One fetched earlier. A ".none" marker means no source had one; ask
    //    again after a month in case it has since.
    const QString jpgName = hash + QStringLiteral(".jpg");
    if (m_diskFiles.contains(jpgName)) {
        const QString p = m_cacheDir + QLatin1Char('/') + jpgName;
        if (QFile::exists(p))
            return m_known[norm] = p;
        m_diskFiles.remove(jpgName);
    }
    const QString noneName = hash + QStringLiteral(".none");
    if (m_diskFiles.contains(noneName)) {
        const QFileInfo none(m_cacheDir + QLatin1Char('/') + noneName);
        if (none.exists() && none.lastModified().daysTo(QDateTime::currentDateTime()) < 30)
            return m_known[norm] = QString();
    }

    // 3. Look it up.
    if (!m_queued.contains(name)) {
        m_queued.insert(name);
        m_queue.enqueue(name);
        if (!m_busy && !m_pace.isActive())
            m_pace.start(0);
    }
    return {};
}

QNetworkAccessManager *ArtistImages::network()
{
    return NetFeeds::network();
}

bool ArtistImages::hasChoice(const QString &name) const
{
    const QString hash =
        QString::fromLatin1(QCryptographicHash::hash(normalised(name).toUtf8(), QCryptographicHash::Md5).toHex());
    return m_diskFiles.contains(hash + QStringLiteral(".user.jpg")) && QFile::exists(cacheBase(name) + ".user.jpg");
}

void ArtistImages::choose(const QString &name, const QString &urlOrFile, std::function<void(const QString &)> done)
{
    const QUrl parsed(urlOrFile);
    const QString scheme = parsed.scheme().toLower();
    if (!(parsed.isValid() && (scheme == "http" || scheme == "https") && !parsed.host().isEmpty())) {
        const QString localPath = parsed.isLocalFile() ? parsed.toLocalFile() : urlOrFile;
        QFile f(localPath);
        if (!f.open(QIODevice::ReadOnly)) {
            done(tr("Couldn't read “%1”.").arg(QFileInfo(localPath).fileName()));
            return;
        }
        constexpr qint64 kMaxArt = 16 << 20;
        if (f.size() > kMaxArt) {
            done(tr("That picture is too large."));
            return;
        }
        store(name, f.read(kMaxArt), done);
        return;
    }
    QNetworkReply *reply = network()->get(request(parsed));
    connect(reply, &QNetworkReply::downloadProgress, reply, [reply](qint64 got, qint64 total) {
        constexpr qint64 kMaxArt = 16 << 20;
        if (got > kMaxArt || total > kMaxArt) {
            reply->setProperty("tooBig", true);
            reply->abort();
        }
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, name, done] {
        reply->deleteLater();
        if (reply->property("tooBig").toBool()) {
            done(tr("That picture is too large."));
            return;
        }
        if (reply->error() != QNetworkReply::NoError) {
            done(tr("Couldn't download the picture (%1).").arg(reply->errorString()));
            return;
        }
        store(name, reply->readAll(), done);
    });
}

void ArtistImages::store(const QString &name, const QByteArray &data, std::function<void(const QString &)> done)
{
    // Re-encode as JPEG so any picture format works and the file stays small.
    QImage image = QImage::fromData(data);
    if (image.isNull()) {
        done(tr("That isn't a picture Konos can read."));
        return;
    }
    if (image.width() > 1000 || image.height() > 1000)
        image = image.scaled(1000, 1000, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    QByteArray encoded;
    QBuffer buf(&encoded);
    buf.open(QIODevice::WriteOnly);
    const QString file = cacheBase(name) + ".user.jpg";
    if (!image.save(&buf, "JPG", 90) || !DataFile::write(file, encoded)) {
        done(tr("Couldn't save the picture."));
        return;
    }
    Thumbnailer::instance().forget(file);
    m_diskFiles.insert(QFileInfo(file).fileName());
    m_known[normalised(name)] = file;
    emit ready(name, file);
    done(QString());
}

void ArtistImages::resetChoice(const QString &name)
{
    const QString base = cacheBase(name);
    const QString userFile = base + QStringLiteral(".user.jpg");
    const QString noneFile = base + QStringLiteral(".none");
    Thumbnailer::instance().forget(userFile);
    QFile::remove(userFile);
    QFile::remove(noneFile); // and give the automatic lookup another go
    m_diskFiles.remove(QFileInfo(userFile).fileName());
    m_diskFiles.remove(QFileInfo(noneFile).fileName());
    m_known.remove(normalised(name));
    emit ready(name, image(name, {}));
}

void ArtistImages::next()
{
    if (m_busy || m_queue.isEmpty())
        return;
    m_busy = true;
    const QString name = m_queue.dequeue();
    QUrl url("https://api.deezer.com/search/artist");
    url.setQuery(QUrlQuery{{"q", name}, {"limit", "5"}});
    QNetworkReply *reply = network()->get(request(url));
    connect(reply, &QNetworkReply::downloadProgress, reply, [reply](qint64 got, qint64 total) {
        constexpr qint64 kMaxJson = 2 << 20;
        if (got > kMaxJson || total > kMaxJson) {
            reply->setProperty("tooBig", true);
            reply->abort();
        }
    });
    connect(reply, &QNetworkReply::finished, this, [this, reply, name] {
        reply->deleteLater();
        if (reply->property("tooBig").toBool() || reply->error() != QNetworkReply::NoError) {
            // Offline or refused: try again next time the list is shown.
            m_queued.remove(name);
            m_busy = false;
            m_pace.start();
            return;
        }
        // Only take an exact name match, and skip Deezer's blank placeholder.
        QString picture;
        const QJsonArray data = QJsonDocument::fromJson(reply->readAll()).object().value("data").toArray();
        for (const QJsonValue &v : data) {
            const QJsonObject o = v.toObject();
            if (normalised(o.value("name").toString()) != normalised(name))
                continue;
            const QString pic = o.value("picture_big").toString();
            if (!pic.isEmpty() && !pic.contains("/artist//"))
                picture = pic;
            break;
        }
        if (picture.isEmpty()) {
            QStringList rest = ArtSources::artistSources();
            rest.removeAll(ArtSources::Deezer);
            fallback(name, rest);
            return;
        }
        fetch(name, picture);
    });
}

void ArtistImages::fallback(const QString &name, QStringList sources, bool failed)
{
    if (sources.isEmpty()) {
        if (failed) {
            // A source couldn't be asked: don't write it off for a month,
            // try again next time the list is shown.
            m_queued.remove(name);
            m_busy = false;
            m_pace.start();
        } else {
            done(name, {});
        }
        return;
    }
    const QString source = sources.takeFirst();
    ArtSources::findArtistPicture(this, source, name, [this, name, sources, failed](const QString &url, bool error) {
        if (url.isEmpty())
            fallback(name, sources, failed || error);
        else
            fetch(name, url);
    });
}

void ArtistImages::fetch(const QString &name, const QString &url)
{
    const QUrl parsed(url);
    const QString scheme = parsed.scheme().toLower();
    if (!(parsed.isValid() && (scheme == "http" || scheme == "https") && !parsed.host().isEmpty())) {
        done(name, {});
        return;
    }
    QNetworkReply *img = network()->get(request(parsed));
    connect(img, &QNetworkReply::downloadProgress, img, [img](qint64 got, qint64 total) {
        constexpr qint64 kMaxArt = 16 << 20;
        if (got > kMaxArt || total > kMaxArt) {
            img->setProperty("tooBig", true);
            img->abort();
        }
    });
    connect(img, &QNetworkReply::finished, this, [this, img, name] {
        img->deleteLater();
        const bool tooBig = img->property("tooBig").toBool();
        const auto err = img->error();
        if (err != QNetworkReply::NoError && err != QNetworkReply::ContentNotFoundError && !tooBig) {
            // Transient network error: don't poison the cache with a 30-day .none marker.
            m_queued.remove(name);
            m_busy = false;
            m_pace.start();
            return;
        }
        done(name, (!tooBig && err == QNetworkReply::NoError) ? img->readAll() : QByteArray());
    });
}

void ArtistImages::done(const QString &name, const QByteArray &data)
{
    const QString base = cacheBase(name);
    QString file;
    const QImage decoded = !data.isEmpty() ? QImage::fromData(data) : QImage();
    if (!decoded.isNull()) {
        if (DataFile::write(base + ".jpg", data)) {
            file = base + ".jpg";
            m_diskFiles.insert(QFileInfo(file).fileName());
        }
    } else {
        const QString noneFile = base + QStringLiteral(".none");
        QFile marker(noneFile);
        if (marker.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            marker.close();
            m_diskFiles.insert(QFileInfo(noneFile).fileName());
        }
    }
    m_known[normalised(name)] = file;
    m_queued.remove(name);
    m_busy = false;
    if (!file.isEmpty())
        emit ready(name, file);
    m_pace.start();
}
