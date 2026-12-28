#include "drives.h"
#include "collation.h"

#include <QDBusConnection>
#include <QDir>
#include <QFileInfo>
#include <QSet>
#include <QStorageInfo>
#include <algorithm>
#include <pwd.h>
#include <unistd.h>

namespace Drives {

bool isUserMountedDrive(const QString &rootPath, const QByteArray &device, const QByteArray &fsType,
                        const QByteArray &rootDevice, const QByteArray &homeDevice)
{
    if (rootPath.isEmpty() || rootPath == "/")
        return false;

    const QByteArray fs = fsType.toLower();
    static const QSet<QByteArray> ignoredFs = {
        "tmpfs",        "devtmpfs",     "proc",         "sysfs",       "cgroup",       "cgroup2",
        "devpts",       "debugfs",      "tracefs",      "securityfs",  "pstore",       "efivarfs",
        "autofs",       "mqueue",       "hugetlbfs",    "fusectl",     "configfs",     "ramfs",
        "overlay",      "squashfs",     "nsfs",         "bpf",         "rpc_pipefs",   "binfmt_misc",
        "fuse.portal",  "fuse.gvfsd-fuse", "fuse.xdg-document-portal",
    };
    if (fs.isEmpty() || ignoredFs.contains(fs))
        return false;

    const bool explicitMediaMount = rootPath.startsWith("/run/media/") || rootPath.startsWith("/media/") ||
                                    rootPath.startsWith("/mnt/");
    if (!explicitMediaMount) {
        static const QStringList systemPrefixes = {
            "/boot", "/efi", "/proc", "/sys", "/dev", "/run", "/tmp",
            "/var",  "/usr", "/etc",  "/opt", "/srv", "/snap", "/.snapshots",
        };
        for (const QString &prefix : systemPrefixes) {
            if (rootPath == prefix || rootPath.startsWith(prefix + '/'))
                return false;
        }
        const QString home = QDir::homePath();
        if (rootPath == "/home" || (!home.isEmpty() && rootPath == home))
            return false;
        // Skip OS-drive subvolumes / bind mounts (e.g. Arch/Omarchy Btrfs @log, @cache).
        if (!device.isEmpty() && ((!rootDevice.isEmpty() && device == rootDevice) ||
                                  (!homeDevice.isEmpty() && device == homeDevice)))
            return false;
    }

    return true;
}

bool isVideoDiscMount(const QString &rootPath, const QByteArray &device,
                      const QList<Disc::Drive> &videoDiscs)
{
    if (videoDiscs.isEmpty())
        return false;
    const QString dev = QString::fromUtf8(device);
    const QString canonRoot = QFileInfo(rootPath).canonicalFilePath();
    const QString normRoot = canonRoot.isEmpty() ? rootPath : canonRoot;
    for (const Disc::Drive &d : videoDiscs) {
        if (!d.device.isEmpty() && !dev.isEmpty() && dev == d.device)
            return true;
        if (!d.mountPoint.isEmpty() && !normRoot.isEmpty()) {
            const QString canonMount = QFileInfo(d.mountPoint).canonicalFilePath();
            const QString normMount = canonMount.isEmpty() ? d.mountPoint : canonMount;
            if (normRoot == normMount)
                return true;
        }
    }
    return false;
}

QList<MountedDrive> mountedDrives()
{
    const QByteArray rootDev = QStorageInfo::root().device();
    const QByteArray homeDev = QStorageInfo(QDir::homePath()).device();
    const QList<Disc::Drive> videoDiscs = insertedVideoDiscs();
    QList<MountedDrive> out;
    QSet<QString> seenPaths;

    for (const QStorageInfo &vol : QStorageInfo::mountedVolumes()) {
        if (!vol.isValid())
            continue;
        const QString path = vol.rootPath();
        if (!isUserMountedDrive(path, vol.device(), vol.fileSystemType(), rootDev, homeDev))
            continue;
        if (!vol.isReady())
            continue;
        if (isVideoDiscMount(path, vol.device(), videoDiscs))
            continue;
        const QString canonical = QFileInfo(path).canonicalFilePath();
        const QString key = canonical.isEmpty() ? path : canonical;
        if (seenPaths.contains(key))
            continue;
        seenPaths.insert(key);

        MountedDrive d;
        d.path = path;
        d.name = vol.name().trimmed();
        if (d.name.isEmpty())
            d.name = QFileInfo(path).fileName();
        if (d.name.isEmpty())
            d.name = path;
        d.device = QString::fromUtf8(vol.device());
        d.bytesTotal = vol.bytesTotal();
        out << d;
    }

    std::sort(out.begin(), out.end(), [](const MountedDrive &a, const MountedDrive &b) {
        return textBefore(a.name, b.name);
    });
    return out;
}

QList<Disc::Drive> insertedVideoDiscs()
{
    QList<Disc::Drive> out;
    for (const Disc::Drive &d : Disc::drives()) {
        if (d.type == Disc::Type::Dvd || d.type == Disc::Type::BluRay || d.type == Disc::Type::VideoCd)
            out << d;
    }
    return out;
}

} // namespace Drives

DriveMonitor &DriveMonitor::instance()
{
    // Heap-allocated so QFileSystemWatcher/QSocketNotifier aren't torn down after ~QApplication().
    static DriveMonitor *m = new DriveMonitor;
    return *m;
}

DriveMonitor::~DriveMonitor()
{
    if (m_mountNotifier) {
        m_mountNotifier->setEnabled(false);
        delete m_mountNotifier;
        m_mountNotifier = nullptr;
    }
}

DriveMonitor::DriveMonitor()
{
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(250);
    connect(&m_debounce, &QTimer::timeout, this, [this] {
        armMountWatches();
        emit changed();
    });
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, &DriveMonitor::scheduleRefresh);
    armMountWatches();

    // Watch /proc/self/mountinfo via POLLPRI/POLLERR (QSocketNotifier::Exception)
    // so manual/fstab/NFS/CIFS mounts onto existing directories are noticed too.
    m_mountinfo.setFileName(QStringLiteral("/proc/self/mountinfo"));
    if (m_mountinfo.open(QIODevice::ReadOnly)) {
        m_mountNotifier = new QSocketNotifier(m_mountinfo.handle(), QSocketNotifier::Exception, this);
        connect(m_mountNotifier, &QSocketNotifier::activated, this, &DriveMonitor::scheduleRefresh);
    }

    // UDisks2 announces mount, unmount, and optical disc insert/eject events on
    // the system bus, so the sidebar reacts immediately without polling.
    QDBusConnection bus = QDBusConnection::systemBus();
    if (bus.isConnected()) {
        bus.connect("org.freedesktop.UDisks2", "/org/freedesktop/UDisks2", "org.freedesktop.DBus.ObjectManager",
                    "InterfacesAdded", this, SLOT(scheduleRefresh()));
        bus.connect("org.freedesktop.UDisks2", "/org/freedesktop/UDisks2", "org.freedesktop.DBus.ObjectManager",
                    "InterfacesRemoved", this, SLOT(scheduleRefresh()));
        bus.connect("org.freedesktop.UDisks2", QString(), "org.freedesktop.DBus.Properties", "PropertiesChanged", this,
                    SLOT(onPropertiesChanged(QString, QVariantMap, QStringList)));
    }
}

void DriveMonitor::onPropertiesChanged(const QString &iface, const QVariantMap &changed, const QStringList &invalidated)
{
    // Ignore unrelated UDisks2 SMART temperature/health or Job updates.
    auto touches = [&](const char *prop) {
        const QString k = QLatin1String(prop);
        return changed.contains(k) || invalidated.contains(k);
    };
    if (iface == QLatin1String("org.freedesktop.UDisks2.Filesystem")) {
        if (touches("MountPoints"))
            scheduleRefresh();
    } else if (iface == QLatin1String("org.freedesktop.UDisks2.Drive")) {
        if (touches("MediaAvailable") || touches("Optical") || touches("OpticalNumTracks") ||
            touches("OpticalNumAudioTracks") || touches("OpticalNumDataTracks"))
            scheduleRefresh();
    }
}

void DriveMonitor::scheduleRefresh()
{
    m_debounce.start();
}

void DriveMonitor::armMountWatches()
{
    QString user = qEnvironmentVariable("USER");
    if (user.isEmpty())
        user = qEnvironmentVariable("LOGNAME");
    if (user.isEmpty()) {
        if (const passwd *pw = getpwuid(getuid()); pw && pw->pw_name)
            user = QString::fromLocal8Bit(pw->pw_name);
    }
    QStringList dirs{"/mnt", "/media", "/run/media"};
    if (!user.isEmpty())
        dirs << ("/run/media/" + user) << ("/media/" + user);
    for (const QString &dir : dirs)
        if (QDir(dir).exists() && !m_watcher.directories().contains(dir))
            m_watcher.addPath(dir);
}
