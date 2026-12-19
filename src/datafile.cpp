#include "datafile.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>

namespace DataFile {

static QStringList &asideList()
{
    static QStringList list;
    return list;
}

QStringList setAside()
{
    return asideList();
}

bool write(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QSaveFile f(path);
    f.setDirectWriteFallback(false);
    if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size()) {
        f.cancelWriting();
        qWarning("Couldn't save %s: %s", qPrintable(path), qPrintable(f.errorString()));
        return false;
    }
    if (!f.commit()) {
        qWarning("Couldn't save %s: %s", qPrintable(path), qPrintable(f.errorString()));
        return false;
    }
    return true;
}

QJsonObject readJson(const QString &path, bool *ok)
{
    if (ok)
        *ok = true;
    if (!QFileInfo::exists(path))
        return {};
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (ok)
            *ok = false;
        qWarning("Couldn't open %s: %s", qPrintable(path), qPrintable(f.errorString()));
        return {};
    }
    const QByteArray data = f.readAll();
    const QFileDevice::FileError readErr = f.error();
    const QString errStr = f.errorString();
    f.close();
    if (readErr != QFileDevice::NoError) {
        if (ok)
            *ok = false;
        qWarning("Couldn't read %s: %s", qPrintable(path), qPrintable(errStr));
        return {};
    }
    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(data, &error);
    if (error.error == QJsonParseError::NoError && doc.isObject())
        return doc.object();
    // Keep it for recovery instead of letting the next save replace it.
    const QString aside = path + ".broken-" + QDateTime::currentDateTime().toString("yyyyMMdd-hhmmss");
    if (QFile::rename(path, aside)) {
        asideList() << aside;
        qWarning("%s couldn't be read (%s); kept as %s and starting fresh", qPrintable(path),
                 data.isEmpty() ? "empty" : qPrintable(error.errorString()), qPrintable(aside));
    } else {
        qWarning("%s couldn't be read (%s); couldn't move aside to %s", qPrintable(path),
                 data.isEmpty() ? "empty" : qPrintable(error.errorString()), qPrintable(aside));
    }
    return {};
}

} // namespace DataFile
