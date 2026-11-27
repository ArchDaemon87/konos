#pragma once

#include <QByteArray>
#include <QString>

// The release manifest published as version.json next to the AppImage:
//
//   {
//     "version": "0.7.14-beta",
//     "page": "https://gitlab.com/thedoodabides87/konos/-/releases",
//     "appimage": { "url": "...", "size": 123, "sha256": "..." }
//   }
//
// "appimage" is optional: a release without an AppImage still advertises its
// version and page.
struct UpdateManifest {
    QString version;
    QString page;
    QString appImageUrl;
    qint64 appImageSize = -1;
    QString appImageSha256;
};

// Returns false when the data isn't JSON, has no "version", or has an
// "appimage" object without a usable "url".
bool parseUpdateManifest(const QByteArray &json, UpdateManifest &out);
