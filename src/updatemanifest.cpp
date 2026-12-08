#include "updatemanifest.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QUrl>

static bool isHex(const QString &s)
{
    for (QChar ch : s) {
        const ushort c = ch.unicode();
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok)
            return false;
    }
    return true;
}

bool parseUpdateManifest(const QByteArray &json, UpdateManifest &out)
{
    out = {};
    const QJsonDocument doc = QJsonDocument::fromJson(json);
    if (!doc.isObject())
        return false;
    const QJsonObject o = doc.object();
    out.version = o.value("version").toString().trimmed();
    if (out.version.isEmpty())
        return false;
    out.page = o.value("page").toString().trimmed();
    if (!out.page.isEmpty()) {
        const QUrl pageUrl(out.page);
        if (!pageUrl.isValid() || (pageUrl.scheme() != "https" && pageUrl.scheme() != "http"))
            return false;
    }
    const QJsonObject image = o.value("appimage").toObject();
    if (!image.isEmpty()) {
        out.appImageUrl = image.value("url").toString().trimmed();
        const QUrl imgUrl(out.appImageUrl);
        if (out.appImageUrl.isEmpty() || !imgUrl.isValid() || imgUrl.scheme() != "https" || imgUrl.host().isEmpty())
            return false;
        const double rawSize = image.value("size").toDouble(-1);
        if (rawSize <= 0)
            return false;
        out.appImageSize = qint64(rawSize);
        out.appImageSha256 = image.value("sha256").toString().trimmed().toLower();
        if (out.appImageSha256.isEmpty() || !isHex(out.appImageSha256))
            return false;
    }
    return true;
}
