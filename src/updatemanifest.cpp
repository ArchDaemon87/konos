#include "updatemanifest.h"

#include <QJsonDocument>
#include <QJsonObject>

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
    out.page = o.value("page").toString();
    const QJsonObject image = o.value("appimage").toObject();
    if (!image.isEmpty()) {
        out.appImageUrl = image.value("url").toString();
        if (out.appImageUrl.isEmpty())
            return false;
        out.appImageSize = qint64(image.value("size").toDouble(-1));
        out.appImageSha256 = image.value("sha256").toString().toLower();
    }
    return true;
}
