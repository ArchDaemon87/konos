// PortalFilePicker follows Omacut (MIT, David Heinemeier Hansson).
#include "portalfilepicker.h"

#include <QCoreApplication>
#include <QDBusArgument>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QFile>
#include <QRegularExpression>
#include <QUrl>

namespace {

constexpr const char *kPortalService = "org.freedesktop.portal.Desktop";
constexpr const char *kPortalPath = "/org/freedesktop/portal/desktop";
constexpr const char *kFileChooserInterface = "org.freedesktop.portal.FileChooser";
constexpr const char *kRequestInterface = "org.freedesktop.portal.Request";

struct PortalFilterRule {
    uint type = 0; // 0 = glob pattern, 1 = MIME type
    QString pattern;
};

struct PortalFilter {
    QString name;
    QList<PortalFilterRule> rules;
};

QDBusArgument &operator<<(QDBusArgument &arg, const PortalFilterRule &rule)
{
    arg.beginStructure();
    arg << rule.type << rule.pattern;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, PortalFilterRule &rule)
{
    arg.beginStructure();
    arg >> rule.type >> rule.pattern;
    arg.endStructure();
    return arg;
}

QDBusArgument &operator<<(QDBusArgument &arg, const PortalFilter &filter)
{
    arg.beginStructure();
    arg << filter.name << filter.rules;
    arg.endStructure();
    return arg;
}

const QDBusArgument &operator>>(const QDBusArgument &arg, PortalFilter &filter)
{
    arg.beginStructure();
    arg >> filter.name >> filter.rules;
    arg.endStructure();
    return arg;
}

void registerPortalTypes()
{
    static bool done = false;
    if (done)
        return;
    done = true;
    qDBusRegisterMetaType<PortalFilterRule>();
    qDBusRegisterMetaType<QList<PortalFilterRule>>();
    qDBusRegisterMetaType<PortalFilter>();
    qDBusRegisterMetaType<QList<PortalFilter>>();
}

} // namespace

Q_DECLARE_METATYPE(PortalFilterRule)
Q_DECLARE_METATYPE(QList<PortalFilterRule>)
Q_DECLARE_METATYPE(PortalFilter)
Q_DECLARE_METATYPE(QList<PortalFilter>)

PortalFilePicker::PortalFilePicker(QObject *parent, const QDBusConnection &bus)
    : FilePicker(parent),
      m_bus(bus),
      m_portalWatcher(QString::fromLatin1(kPortalService), bus, QDBusServiceWatcher::WatchForOwnerChange, this)
{
    registerPortalTypes();

    // If the portal crashes or is replaced mid-dialog, its old Request will
    // never emit Response, so fail the pending pick instead of hanging forever.
    connect(&m_portalWatcher, &QDBusServiceWatcher::serviceOwnerChanged, this,
            [this](const QString &, const QString &oldOwner, const QString &newOwner) {
                if (!m_active)
                    return;
                // D-Bus activation: portal wasn't running yet when pick() started.
                if (m_portalOwner.isEmpty() && !newOwner.isEmpty()) {
                    m_portalOwner = newOwner;
                    return;
                }
                if (oldOwner == m_portalOwner || newOwner != m_portalOwner)
                    finish({}, tr("The desktop file portal stopped answering."));
            });
}

PortalFilePicker::~PortalFilePicker()
{
    disconnectRequest();
}

QList<FilePicker::Filter> PortalFilePicker::parseQtFilters(const QString &filter)
{
    QList<Filter> result;
    static const QRegularExpression groupRe(R"re(^(.+?)\s*\(([^)]+)\)\s*$)re");
    for (const QString &part : filter.split(";;", Qt::SkipEmptyParts)) {
        const QString trimmed = part.trimmed();
        if (trimmed.isEmpty())
            continue;
        const auto m = groupRe.match(trimmed);
        if (!m.hasMatch())
            continue;
        QStringList patterns = m.captured(2).split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
        if (patterns.isEmpty())
            continue;
        Filter entry;
        entry.name = m.captured(1).trimmed();
        entry.patterns = patterns;
        result << entry;
    }
    return result;
}

void PortalFilePicker::pick(const Request &request, Callback callback)
{
    if (m_active) {
        if (callback)
            callback({}, tr("A file dialog is already open."));
        return;
    }
    if (!m_bus.isConnected()) {
        if (callback)
            callback({}, tr("Could not connect to the session D-Bus for the file dialog."));
        return;
    }

    const QString baseName = m_bus.baseService();
    if (baseName.isEmpty()) {
        if (callback)
            callback({}, tr("Session D-Bus connection has no sender name."));
        return;
    }

    m_active = true;
    m_callback = std::move(callback);
    m_portalOwner = m_bus.interface() ? m_bus.interface()->serviceOwner(kPortalService).value() : QString();

    const QString token = QStringLiteral("konos_%1_%2").arg(QCoreApplication::applicationPid()).arg(++m_counter);
    QString sender = baseName;
    if (sender.startsWith(':'))
        sender.remove(0, 1);
    sender.replace('.', '_');
    m_requestPath = QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2").arg(sender, token);

    // Subscribe before sending the call so an immediate Response cannot race.
    m_bus.connect(kPortalService, m_requestPath, kRequestInterface, "Response", this,
                  SLOT(onPortalResponse(uint,QVariantMap)));

    QVariantMap options;
    options.insert("handle_token", token);
    options.insert("modal", true);
    if (!request.currentFolder.isEmpty()) {
        QByteArray folder = QFile::encodeName(request.currentFolder);
        folder.append('\0');
        options.insert("current_folder", folder);
    }
    if (request.save) {
        if (!request.currentName.isEmpty())
            options.insert("current_name", request.currentName);
    } else {
        if (request.multiple)
            options.insert("multiple", true);
        if (request.directory)
            options.insert("directory", true);
    }
    if (!request.filters.isEmpty()) {
        QList<PortalFilter> portalFilters;
        for (const Filter &f : request.filters) {
            PortalFilter pf;
            pf.name = f.name;
            for (const QString &pat : f.patterns)
                pf.rules.append({0u, pat});
            if (!pf.rules.isEmpty())
                portalFilters.append(pf);
        }
        if (!portalFilters.isEmpty())
            options.insert("filters", QVariant::fromValue(portalFilters));
    }

    const QString method = request.save ? QStringLiteral("SaveFile") : QStringLiteral("OpenFile");
    QDBusMessage msg = QDBusMessage::createMethodCall(kPortalService, kPortalPath, kFileChooserInterface, method);
    msg << QString() << request.title << options;

    const quint64 callId = m_counter;
    QDBusPendingCall call = m_bus.asyncCall(msg, 15000);
    auto *watcher = new QDBusPendingCallWatcher(call, this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, watcher, callId] {
        watcher->deleteLater();
        if (!m_active || callId != m_counter)
            return;
        QDBusPendingReply<QDBusObjectPath> reply = *watcher;
        if (reply.isError()) {
            finish({}, tr("The file dialog could not be opened (%1).").arg(reply.error().message()));
            return;
        }
        const QString actualPath = reply.value().path();
        if (!actualPath.isEmpty() && actualPath != m_requestPath) {
            disconnectRequest();
            m_requestPath = actualPath;
            m_bus.connect(kPortalService, m_requestPath, kRequestInterface, "Response", this,
                          SLOT(onPortalResponse(uint,QVariantMap)));
        }
        if (m_bus.interface())
            m_portalOwner = m_bus.interface()->serviceOwner(kPortalService).value();
    });
}

void PortalFilePicker::onPortalResponse(uint response, const QVariantMap &results)
{
    if (!m_active)
        return;
    if (response != 0) {
        // 1 = cancelled by user, 2 = ended by portal.
        finish({}, {});
        return;
    }
    QStringList paths;
    for (const QString &uri : results.value("uris").toStringList()) {
        const QUrl url(uri);
        const QString local = url.isLocalFile() ? url.toLocalFile() : uri;
        if (!local.isEmpty())
            paths << local;
    }
    finish(paths, {});
}

void PortalFilePicker::disconnectRequest()
{
    if (!m_requestPath.isEmpty()) {
        m_bus.disconnect(kPortalService, m_requestPath, kRequestInterface, "Response", this,
                         SLOT(onPortalResponse(uint,QVariantMap)));
        m_requestPath.clear();
    }
}

void PortalFilePicker::finish(const QStringList &paths, const QString &error)
{
    disconnectRequest();
    m_active = false;
    m_portalOwner.clear();
    Callback cb = std::move(m_callback);
    m_callback = nullptr;
    if (cb)
        cb(paths, error);
}
