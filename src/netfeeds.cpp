#include "netfeeds.h"
#include "prefs.h"
#include "version.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QThreadPool>
#include <QTimeZone>
#include <QUrlQuery>
#include <QXmlStreamReader>

namespace {
QNetworkRequest request(const QUrl &url)
{
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::UserAgentHeader, "Konos/" KONOS_VERSION);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    req.setTransferTimeout(20000);
    // Some feed hosts (NPR's CDN) stall Qt's HTTP/2 requests; HTTP/1.1 works everywhere.
    req.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
    return req;
}

QString imageCacheFile(const QString &url)
{
    static const QString dir = [] {
        const QString d = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/netimages";
        QDir().mkpath(d);
        return d;
    }();
    return dir + "/" + QCryptographicHash::hash(url.toUtf8(), QCryptographicHash::Sha1).toHex() + ".jpg";
}

bool isHttpUrl(const QUrl &u)
{
    const QString s = u.scheme().toLower();
    return u.isValid() && (s == "http" || s == "https") && !u.host().isEmpty();
}

bool isSafeStreamUrl(const QUrl &u)
{
    if (!u.isValid() || u.host().isEmpty())
        return false;
    const QString s = u.scheme().toLower();
    return s == QLatin1String("http") || s == QLatin1String("https") || s == QLatin1String("rtsp") ||
           s == QLatin1String("rtmp") || s == QLatin1String("rtmps") || s == QLatin1String("mms") ||
           s == QLatin1String("mmsh");
}

// "54:12", "3252", "1:02:03" → "54m", "1h 2m"
QString durationText(const QString &s)
{
    qint64 secs = 0;
    for (const QString &part : s.trimmed().split(':'))
        secs = secs * 60 + part.toLongLong();
    if (secs <= 0)
        return {};
    const qint64 mins = (secs + 30) / 60;
    return mins < 60 ? QObject::tr("%1m").arg(qMax<qint64>(1, mins)) : QObject::tr("%1h %2m").arg(mins / 60).arg(mins % 60);
}

// "Tue, 03 Nov 2026 10:00:00 GMT", "3 Nov 2026 10:00 +0100", ISO 8601.
QDateTime feedDate(const QString &text)
{
    QString d = text.trimmed();
    QDateTime t = QDateTime::fromString(d, Qt::RFC2822Date);
    if (t.isValid())
        return t;
    t = QDateTime::fromString(d, Qt::ISODate);
    if (t.isValid())
        return t;
    if (d.indexOf(',') >= 0 && d.indexOf(',') < 5)
        d = d.mid(d.indexOf(',') + 1).trimmed(); // the day name
    const QStringList parts = d.split(' ', Qt::SkipEmptyParts);
    if (parts.size() < 3)
        return {};
    const QString date = parts.mid(0, 3).join(' ');
    const QString time = parts.value(3, "00:00:00");
    for (const char *fmt : {"d MMM yyyy hh:mm:ss", "d MMM yyyy hh:mm"}) {
        t = QLocale::c().toDateTime(date + " " + time, fmt);
        if (t.isValid()) {
            t.setTimeZone(QTimeZone::UTC); // close enough for a date
            return t;
        }
    }
    return {};
}

QString stripHtml(QString s)
{
    static const QRegularExpression tags("<[^>]*>");
    s.remove(tags);
    s.replace("&amp;", "&").replace("&lt;", "<").replace("&gt;", ">").replace("&quot;", "\"").replace("&#39;", "'");
    return s.simplified();
}
} // namespace

NetFeeds &NetFeeds::instance()
{
    // Heap-allocated so QThreadPool workers never outlive a static destructor.
    static NetFeeds *n = new NetFeeds;
    return *n;
}

QNetworkAccessManager *NetFeeds::network()
{
    static QNetworkAccessManager *shared = new QNetworkAccessManager(QCoreApplication::instance());
    return shared;
}

QNetworkAccessManager *NetFeeds::net()
{
    return network();
}

// Radio and podcast search ask outside directories; Settings → Privacy can turn that off.
bool NetFeeds::blocked(const QString &key)
{
    return (key.startsWith("radio:") || key.startsWith("podcasts:")) && !prefs().flag("network/directories");
}

NetFeeds::Feed NetFeeds::feed(const QString &key)
{
    if (blocked(key)) {
        Feed off;
        off.loaded = true;
        off.error = tr("Radio and podcast directories are turned off in Settings → Privacy → Advanced Options.");
        return off;
    }
    Feed &f = m_feeds[key];
    m_feedOrder.removeAll(key);
    m_feedOrder.append(key);
    const QDateTime now = QDateTime::currentDateTime();
    const QDateTime when = m_fetched.value(key);
    const QDateTime failed = m_failedAt.value(key);
    const bool cooledDown = !failed.isValid() || failed.secsTo(now) > 20;
    if (!f.loading && cooledDown && (!f.loaded || !when.isValid() || when.secsTo(now) > 3600))
        fetch(key);
    return m_feeds.value(key);
}

void NetFeeds::refresh(const QString &key)
{
    m_failedAt.remove(key);
    if (!m_feeds.value(key).loading)
        fetch(key);
}

void NetFeeds::fetch(const QString &key)
{
    QUrl url;
    const QString kind = key.section(':', 0, 0);
    const QString rest = key.section(':', 1);
    if (blocked(key))
        return;
    if (kind == "m3u" || kind == "rss") {
        url = QUrl(rest);
    } else if (kind == "radio") {
        // all.api resolves to one of the community's servers.
        if (rest == "top") {
            url = QUrl("https://all.api.radio-browser.info/json/stations/topvote");
            url.setQuery("limit=150&hidebroken=true");
        } else {
            url = QUrl("https://all.api.radio-browser.info/json/stations/search");
            QUrlQuery q;
            q.addQueryItem("name", rest.section(':', 1));
            q.addQueryItem("limit", "150");
            q.addQueryItem("hidebroken", "true");
            q.addQueryItem("order", "votes");
            q.addQueryItem("reverse", "true");
            url.setQuery(q);
        }
    } else if (kind == "podcasts") {
        url = QUrl("https://itunes.apple.com/search");
        QUrlQuery q;
        q.addQueryItem("media", "podcast");
        q.addQueryItem("limit", "60");
        q.addQueryItem("term", rest.section(':', 1));
        url.setQuery(q);
    }
    Feed &f = m_feeds[key];
    if (!isHttpUrl(url)) {
        f.error = tr("That isn't a web address.");
        f.loaded = true;
        emit ready(key);
        return;
    }
    f.loading = true;
    QNetworkReply *reply = net()->get(request(url));
    limitSize(reply, 24 << 20); // a channel list or feed; a link to a big file stops here
    connect(reply, &QNetworkReply::finished, this, [this, reply, key, kind, url] {
        reply->deleteLater();
        Feed out;
        out.loaded = true;
        const QByteArray data = reply->readAll();
        if (reply->property("tooBig").toBool()) {
            out = m_feeds.value(key);
            out.error = tr("This link is too big to be a channel list or feed.");
        } else if (reply->error() != QNetworkReply::NoError) {
            out = m_feeds.value(key); // keep what was there
            out.error = tr("Couldn't load it (%1).").arg(reply->errorString());
        } else if (kind == "m3u") {
            out.items = parseM3u(data, url);
            if (out.items.isEmpty())
                out.error = tr("No channels found in this list.");
        } else if (kind == "rss") {
            out = parseRss(data);
            if (out.items.isEmpty() && out.error.isEmpty())
                out.error = tr("This feed has no episodes.");
        } else if (kind == "radio") {
            for (const QJsonValue &v : QJsonDocument::fromJson(data).array()) {
                const QJsonObject o = v.toObject();
                Item it;
                it.title = o.value("name").toString().trimmed();
                it.url = o.value("url_resolved").toString();
                if (it.url.isEmpty())
                    it.url = o.value("url").toString();
                it.image = o.value("favicon").toString();
                QStringList detail;
                const QString tags = o.value("tags").toString().section(',', 0, 1).replace(',', ", ");
                if (!tags.isEmpty())
                    detail << tags;
                if (!o.value("country").toString().isEmpty())
                    detail << o.value("country").toString();
                if (o.value("bitrate").toInt() > 0)
                    detail << tr("%1 kbps").arg(o.value("bitrate").toInt());
                it.detail = detail.join(" · ");
                if (!it.title.isEmpty() && isSafeStreamUrl(QUrl(it.url)))
                    out.items << it;
            }
            if (out.items.isEmpty())
                out.error = tr("No stations found.");
        } else if (kind == "podcasts") {
            for (const QJsonValue &v : QJsonDocument::fromJson(data).object().value("results").toArray()) {
                const QJsonObject o = v.toObject();
                Item it;
                it.title = o.value("collectionName").toString();
                it.url = o.value("feedUrl").toString();
                it.image = o.value("artworkUrl600").toString();
                if (it.image.isEmpty())
                    it.image = o.value("artworkUrl100").toString();
                it.detail = o.value("artistName").toString();
                if (!it.title.isEmpty() && isHttpUrl(QUrl(it.url)))
                    out.items << it;
            }
            if (out.items.isEmpty())
                out.error = tr("No podcasts found.");
        }
        // Done: only stamp m_fetched on success so transient errors can retry after cooldown.
        const bool ok = out.error.isEmpty();
        out.loading = false;
        out.loaded = true;
        m_feeds.insert(key, out);
        m_feedOrder.removeAll(key);
        m_feedOrder.append(key);
        constexpr int kMaxCachedFeeds = 24;
        while (m_feeds.size() > kMaxCachedFeeds && !m_feedOrder.isEmpty()) {
            const QString oldest = m_feedOrder.takeFirst();
            if (oldest == key || m_feeds.value(oldest).loading)
                continue;
            m_feeds.remove(oldest);
            m_fetched.remove(oldest);
            m_failedAt.remove(oldest);
        }
        const QDateTime now = QDateTime::currentDateTime();
        if (ok) {
            m_fetched.insert(key, now);
            m_failedAt.remove(key);
        } else {
            m_failedAt.insert(key, now);
        }
        emit ready(key);
    });
}

void NetFeeds::limitSize(QNetworkReply *reply, qint64 bytes)
{
    connect(reply, &QNetworkReply::downloadProgress, reply, [reply, bytes](qint64 got, qint64 total) {
        if (got > bytes || total > bytes) {
            reply->setProperty("tooBig", true);
            reply->abort();
        }
    });
}

void NetFeeds::cacheImage(const QString &url, const QPixmap &pm)
{
    if (pm.isNull()) {
        m_imageFailed.insert(url);
        return;
    }
    m_images.insert(url, new QPixmap(pm), qMax<qsizetype>(1, qsizetype(pm.width()) * pm.height() * 4 / 1024));
}

QPixmap NetFeeds::image(const QString &url)
{
    if (url.isEmpty())
        return {};
    if (QPixmap *hit = m_images.object(url))
        return *hit;
    if (m_imageFailed.contains(url))
        return {};
    const QUrl parsed(url);
    if (!isHttpUrl(parsed)) {
        m_imageFailed.insert(url);
        return {};
    }
    if (m_imageLoading.contains(url) || m_imagePending.contains(url))
        return {};
    const QString file = imageCacheFile(url);
    m_imageLoading.insert(url);
    QThreadPool::globalInstance()->start([this, url, file] {
        QImage img;
        if (QFile::exists(file)) {
            QImageReader reader(file);
            reader.setAutoTransform(true);
            img = reader.read();
        }
        QMetaObject::invokeMethod(this, [this, url, img] {
            m_imageLoading.remove(url);
            if (!img.isNull()) {
                cacheImage(url, QPixmap::fromImage(img));
                emit imageReady(url);
                return;
            }
            if (m_imagePending.contains(url) || m_imageFailed.contains(url))
                return;
            m_imagePending.insert(url);
            m_imageQueue.enqueue(url);
            pumpImages();
        }, Qt::QueuedConnection);
    });
    return {};
}

void NetFeeds::pumpImages()
{
    while (m_imagePending.size() - m_imageQueue.size() < 12 && !m_imageQueue.isEmpty()) {
        const QString url = m_imageQueue.dequeue();
        const QString file = imageCacheFile(url);
        QNetworkReply *reply = net()->get(request(QUrl(url)));
        limitSize(reply, 8 << 20); // artwork, not a film
        connect(reply, &QNetworkReply::finished, this, [this, reply, url, file] {
            reply->deleteLater();
            m_imagePending.remove(url);
            QByteArray data = (!reply->property("tooBig").toBool() && reply->error() == QNetworkReply::NoError)
                                  ? reply->readAll()
                                  : QByteArray();
            if (data.isEmpty()) {
                cacheImage(url, {});
                emit imageReady(url);
                pumpImages();
                return;
            }
            m_imageLoading.insert(url);
            pumpImages();
            QThreadPool::globalInstance()->start([this, url, file, data = std::move(data)]() mutable {
                QBuffer buf(&data);
                QImageReader reader(&buf);
                reader.setAutoTransform(true);
                // Big podcast artwork: decode at tile size (clamping both width and height).
                const QSize sz = reader.size();
                if (sz.isValid() && (sz.width() > 400 || sz.height() > 400))
                    reader.setScaledSize(sz.scaled(400, 400, Qt::KeepAspectRatio));
                const QImage img = reader.read();
                if (!img.isNull()) {
                    QSaveFile sf(file);
                    if (sf.open(QIODevice::WriteOnly) && img.save(&sf, "JPG", 88))
                        sf.commit();
                }
                QMetaObject::invokeMethod(this, [this, url, img] {
                    m_imageLoading.remove(url);
                    cacheImage(url, img.isNull() ? QPixmap() : QPixmap::fromImage(img));
                    emit imageReady(url);
                }, Qt::QueuedConnection);
            });
        });
    }
}

void NetFeeds::probe(const QString &url, std::function<void(const QString &, const QString &)> done)
{
    const QUrl u(url);
    if (!isHttpUrl(u)) {
        done("stream", {});
        return;
    }
    QNetworkRequest req = request(u);
    req.setTransferTimeout(10000);
    QNetworkReply *reply = net()->get(req);
    auto data = std::make_shared<QByteArray>();
    auto finished = std::make_shared<bool>(false);
    auto decide = [reply, data, done, finished] {
        if (*finished)
            return;
        *finished = true;
        const QString type = reply->header(QNetworkRequest::ContentTypeHeader).toString().toLower();
        QString kind = "stream", title;
        if (isChannelList(*data)) {
            kind = "channels";
        } else if (isFeed(*data) || type.contains("rss") || type.contains("xml")) {
            if (isFeed(*data)) {
                kind = "podcast";
                QXmlStreamReader x(*data);
                while (!x.atEnd() && !x.hasError()) // the channel's title comes first
                    if (x.readNext() == QXmlStreamReader::StartElement && x.name() == u"title") {
                        title = x.readElementText(QXmlStreamReader::IncludeChildElements).trimmed();
                        break;
                    }
            }
        }
        reply->abort();
        reply->deleteLater();
        done(kind, title);
    };
    // Audio and video streams never end: decide from the first 64 KB.
    connect(reply, &QNetworkReply::readyRead, reply, [reply, data, decide] {
        constexpr qint64 kMaxProbe = 65536;
        const qint64 room = kMaxProbe + 1 - data->size();
        if (room > 0)
            data->append(reply->read(room));
        const QString type = reply->header(QNetworkRequest::ContentTypeHeader).toString().toLower();
        if (data->size() > kMaxProbe || type.startsWith("audio/") || type.startsWith("video/"))
            decide();
    });
    connect(reply, &QNetworkReply::finished, reply, [reply, data, decide] {
        constexpr qint64 kMaxProbe = 65536;
        const qint64 room = kMaxProbe - data->size();
        if (room > 0)
            data->append(reply->read(room));
        decide();
    });
}

bool NetFeeds::isChannelList(const QByteArray &data)
{
    const QByteArray head = data.left(65536);
    // HLS playlists (#EXT-X-…) are one stream in pieces, not a list of channels.
    return head.trimmed().startsWith("#EXTM3U") && head.contains("#EXTINF") && !head.contains("#EXT-X-");
}

bool NetFeeds::isFeed(const QByteArray &data)
{
    const QByteArray head = data.left(4096);
    return head.contains("<rss") || head.contains("<feed");
}

QList<NetFeeds::Item> NetFeeds::parseM3u(const QByteArray &data, const QUrl &base)
{
    static const QRegularExpression attr(R"re((tvg-logo|group-title)="([^"]*)")re");
    QList<Item> out;
    Item pending;
    for (QString line : QString::fromUtf8(data).split('\n')) {
        line = line.trimmed();
        if (line.isEmpty())
            continue;
        if (line.startsWith("#EXTINF")) {
            pending = Item();
            // #EXTINF:-1 tvg-logo="…" group-title="News",Channel "Name"
            // Scan for the first comma outside quoted attribute values so quotes in the title don't truncate it.
            int comma = -1;
            bool inQuote = false;
            for (int i = 7; i < line.size(); ++i) {
                const QChar ch = line.at(i);
                if (ch == '"')
                    inQuote = !inQuote;
                else if (ch == ',' && !inQuote) {
                    comma = i;
                    break;
                }
            }
            pending.title = comma >= 0 ? line.mid(comma + 1).trimmed() : QString();
            const QString attrs = comma >= 0 ? line.left(comma) : line;
            auto it = attr.globalMatch(attrs);
            while (it.hasNext()) {
                const auto m = it.next();
                if (m.captured(1) == "tvg-logo")
                    pending.image = m.captured(2);
                else
                    pending.detail = m.captured(2);
            }
        } else if (!line.startsWith('#')) {
            Item it = pending;
            const QUrl resolved = base.resolved(QUrl(line));
            if (isSafeStreamUrl(resolved)) {
                it.url = resolved.toString();
                if (it.title.isEmpty())
                    it.title = resolved.fileName().isEmpty() ? it.url : resolved.fileName();
                out << it;
            }
            pending = Item();
        }
    }
    return out;
}

NetFeeds::Feed NetFeeds::parseRss(const QByteArray &data)
{
    Feed f;
    QXmlStreamReader x(data);
    Item item;
    bool inItem = false;
    bool inImage = false;
    QString itemDuration;
    while (!x.atEnd()) {
        const auto token = x.readNext();
        const auto name = x.name();
        if (token == QXmlStreamReader::StartElement) {
            if (name == u"item" || name == u"entry") {
                inItem = true;
                item = Item();
                itemDuration.clear();
            } else if (name == u"image") {
                // <itunes:image href="…"/> or <image><url>…</url></image>
                const QString href = x.attributes().value("href").toString();
                if (!href.isEmpty()) {
                    if (inItem)
                        item.image = href;
                    else if (f.image.isEmpty())
                        f.image = href;
                } else {
                    inImage = true;
                }
            } else if (name == u"title" && !inImage) {
                const QString t = x.readElementText(QXmlStreamReader::IncludeChildElements).trimmed();
                if (inItem) {
                    if (item.title.isEmpty())
                        item.title = t;
                } else if (f.title.isEmpty()) {
                    f.title = t;
                }
            } else if (name == u"enclosure" && inItem) {
                const QString u = x.attributes().value("url").toString();
                if (isHttpUrl(QUrl(u)))
                    item.url = u;
            } else if (name == u"link" && inItem && item.url.isEmpty() &&
                       x.attributes().value("rel") == u"enclosure") {
                const QString u = x.attributes().value("href").toString();
                if (isHttpUrl(QUrl(u)))
                    item.url = u;
            } else if ((name == u"pubDate" || name == u"published") && inItem) {
                item.date = feedDate(x.readElementText(QXmlStreamReader::IncludeChildElements));
            } else if (name == u"duration" && inItem) {
                itemDuration = durationText(x.readElementText(QXmlStreamReader::IncludeChildElements));
            } else if (name == u"url" && inImage && !inItem && f.image.isEmpty()) {
                f.image = x.readElementText(QXmlStreamReader::IncludeChildElements).trimmed();
            } else if ((name == u"description" || name == u"summary") && !inItem && f.description.isEmpty()) {
                f.description = stripHtml(x.readElementText(QXmlStreamReader::IncludeChildElements));
            }
        } else if (token == QXmlStreamReader::EndElement && name == u"image") {
            inImage = false;
        } else if (token == QXmlStreamReader::EndElement && (name == u"item" || name == u"entry")) {
            inItem = false;
            QStringList detail;
            if (item.date.isValid())
                detail << QLocale().toString(item.date.date(), QLocale::ShortFormat);
            if (!itemDuration.isEmpty())
                detail << itemDuration;
            item.detail = detail.join(" · ");
            if (!item.url.isEmpty())
                f.items << item;
        }
    }
    if (x.hasError() && f.items.isEmpty())
        f.error = QObject::tr("This doesn't look like a podcast feed.");
    for (Item &it : f.items)
        if (it.image.isEmpty())
            it.image = f.image;
    return f;
}
