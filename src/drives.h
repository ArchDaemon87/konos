#pragma once

#include "disc.h"

#include <QByteArray>
#include <QFileSystemWatcher>
#include <QList>
#include <QObject>
#include <QString>
#include <QTimer>

// External, USB, and other user-mounted drives plus live change notifications
// via UDisks2 on D-Bus (event-driven, no polling).
struct MountedDrive {
    QString path;
    QString name;
    QString device;
    qint64 bytesTotal = 0;
};

namespace Drives {

// Pure filter for unit tests: returns true when a mounted volume looks like a
// user-accessible external/secondary/network drive rather than an OS or virtual mount.
bool isUserMountedDrive(const QString &rootPath, const QByteArray &device, const QByteArray &fsType,
                        const QByteArray &rootDevice, const QByteArray &homeDevice = {});

// Returns true when a mounted volume belongs to an inserted video disc (DVD,
// Blu-ray, Video CD) so it is shown only under Disk rather than duplicated in
// Mounted Drives. Data discs remain eligible for Mounted Drives.
bool isVideoDiscMount(const QString &rootPath, const QByteArray &device,
                      const QList<Disc::Drive> &videoDiscs);

// Currently mounted user/external drives, sorted by display name.
QList<MountedDrive> mountedDrives();

// Optical drives that currently have a DVD, Blu-ray, or Video CD inserted.
QList<Disc::Drive> insertedVideoDiscs();

} // namespace Drives

class DriveMonitor : public QObject {
    Q_OBJECT
public:
    static DriveMonitor &instance();

signals:
    void changed();

private slots:
    void scheduleRefresh();

private:
    DriveMonitor();
    void armMountWatches();

    QFileSystemWatcher m_watcher;
    QTimer m_debounce;
};
