#pragma once

#include "filepicker.h"

#include <QDBusConnection>
#include <QDBusObjectPath>
#include <QDBusServiceWatcher>
#include <QVariantMap>

// Opens and saves files through org.freedesktop.portal.FileChooser over D-Bus
// (derived from Omacut's PortalFilePicker, MIT, David Heinemeier Hansson).
// Survives a portal that stops answering or is replaced mid-dialog.
class PortalFilePicker : public FilePicker {
    Q_OBJECT
public:
    explicit PortalFilePicker(QObject *parent = nullptr,
                              const QDBusConnection &bus = QDBusConnection::sessionBus());
    ~PortalFilePicker() override;

    void pick(const Request &request, Callback callback) override;

    // Converts Qt-style filters ("Media files (*.mp4 *.mkv);;All files (*)")
    // into portal filter entries.
    static QList<Filter> parseQtFilters(const QString &filter);

private slots:
    void onPortalResponse(uint response, const QVariantMap &results);

private:
    void finish(const QStringList &paths, const QString &error = {});
    void disconnectRequest();

    QDBusConnection m_bus;
    QDBusServiceWatcher m_portalWatcher;
    QString m_portalOwner;
    QString m_requestPath;
    Callback m_callback;
    bool m_active = false;
    quint64 m_counter = 0;
};
