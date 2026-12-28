#include "appstyle.h"
#include "effects.h"
#include "mainwindow.h"
#include "musicindex.h"
#include "prefs.h"
#include "theme.h"
#include "translator.h"
#include "version.h"

#include <QAction>
#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QDirIterator>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QIcon>
#include <QKeyEvent>
#include <QKeySequence>
#include <QNetworkProxy>
#include <QSettings>
#include <QShortcut>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>

static void applyAppProxy()
{
    const QString raw = prefs().string("network/proxy").trimmed();
    if (raw.isEmpty()) {
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::DefaultProxy));
        return;
    }
    const QUrl url = QUrl::fromUserInput(raw);
    if (!url.isValid() || url.host().isEmpty()) {
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::DefaultProxy));
        return;
    }
    const bool socks = url.scheme().startsWith("socks", Qt::CaseInsensitive);
    const quint16 port = url.port(socks ? 1080 : 8080);
    QNetworkProxy proxy(socks ? QNetworkProxy::Socks5Proxy : QNetworkProxy::HttpProxy, url.host(), port,
                        url.userName(), url.password());
    QNetworkProxy::setApplicationProxy(proxy);
}

// Konos was called OmaVideo (0.2–0.4) and "VLC Redesign" before that. On first launch, copy the newest older settings and library (not
// caches, which rebuild themselves).
static void migrateOldNames()
{
    const QString config = QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation);
    const QString data = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    const QString newConf = config + "/konos/konos.conf";
    const QString newData = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (QFile::exists(newConf) || QDir(newData).exists())
        return;
    for (const QString &old : {QStringLiteral("omavideo"), QStringLiteral("vlc-redesign")}) {
        const QString oldConf = config + "/" + old + "/" + old + ".conf";
        const QDir oldData(data + "/" + old + "/" + old);
        if (!QFile::exists(oldConf) && !oldData.exists())
            continue;
        QDir().mkpath(config + "/konos");
        QFile::copy(oldConf, newConf);
        for (QDirIterator it(oldData.path(), QDir::Files | QDir::Hidden, QDirIterator::Subdirectories); it.hasNext();) {
            const QString from = it.next();
            const QString to = newData + "/" + oldData.relativeFilePath(from);
            QDir().mkpath(QFileInfo(to).path());
            QFile::copy(from, to);
        }
        return;
    }
}

int main(int argc, char *argv[])
{
    QApplication::setApplicationName("konos");
    QApplication::setOrganizationName("konos");
    QApplication::setApplicationDisplayName("Konos Media Player");
    QApplication::setApplicationVersion(QStringLiteral(KONOS_CHANNEL).isEmpty()
                                            ? QStringLiteral(KONOS_VERSION)
                                            : QStringLiteral(KONOS_VERSION "-" KONOS_CHANNEL));
    QApplication::setDesktopFileName(KONOS_APP_ID);
    QApplication app(argc, argv);

    // Installed before anything is translated; follows ~/.config/omarchy/language
    // live and sets default QLocale and layout direction (including RTL).
    Translator translator;
    app.installTranslator(&translator);
    QObject::connect(&translator, &Translator::changed, &app, [] {
        for (QWidget *w : QApplication::topLevelWidgets()) {
            w->setLayoutDirection(QGuiApplication::layoutDirection());
            QEvent ev(QEvent::LanguageChange);
            QCoreApplication::sendEvent(w, &ev);
        }
    });

    QCommandLineParser parser;
    parser.setApplicationDescription("Konos Media Player: a native FFmpeg and PipeWire media player");
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption enqueue("enqueue", "Add the given media to the play queue instead of playing it.");
    parser.addOption(enqueue);
    parser.addPositionalArgument("media", "Files, folders or URLs to play.", "[media...]");
    parser.process(app);

    migrateOldNames();
    // Before anything is saved: no settings at all means Konos's first run (onboarding).
    const QString lookShot = qEnvironmentVariable("OMARCHY_LOOK_SCREENSHOT");
    app.setProperty("konosFirstRun", lookShot.isEmpty() && QSettings().allKeys().isEmpty());
    {
        // 0.6: "Load matching subtitle files" (on/off) became a choice of how
        // closely the names must match; off stays off.
        QSettings s;
        if (s.contains("subs/autoload")) {
            if (!s.value("subs/autoload").toBool() && !s.contains("subs/fuzzy"))
                s.setValue("subs/fuzzy", 0);
            s.remove("subs/autoload");
        }
    }

    for (const char *font : {":/fonts/Inter-Regular.ttf", ":/fonts/Inter-Medium.ttf", ":/fonts/Inter-SemiBold.ttf"})
        QFontDatabase::addApplicationFont(font);
    QFont font("Inter");
    font.setPixelSize(13);
    font.setHintingPreference(QFont::PreferNoHinting);
    app.setFont(font);
    app.setWindowIcon(QIcon::fromTheme("konos", QIcon(":/konos.svg")));
    app.setStyle(new AppStyle);

    applyAppProxy();
    QObject::connect(&prefs(), &Prefs::changed, &app, [](const QString &key) {
        if (key == "network/proxy")
            applyAppProxy();
    });

    Theme::loadSaved();
    fx().load();
    app.setPalette(theme().palette());
    app.setStyleSheet(theme().styleSheet());

    MainWindow window;
    window.show();
    // Read new or changed music tags in the background once the window is up.
    if (lookShot.isEmpty())
        QTimer::singleShot(2000, &window, [] { musicIndex().ensureScanned(); });
    if (!parser.positionalArguments().isEmpty())
        window.openLocations(parser.positionalArguments(), parser.isSet(enqueue));

    // `omarchy agent look app` runs the app offscreen with these set, to see
    // the window without a display: size it to OMARCHY_LOOK_SIZE when given,
    // trigger the keys in OMARCHY_LOOK_KEYS through the window's actions and
    // shortcuts, save the rendered window once it has settled, and quit.
    if (!lookShot.isEmpty()) {
        const QStringList size = qEnvironmentVariable("OMARCHY_LOOK_SIZE").split('x');
        if (size.size() == 2 && size[0].toInt() > 0 && size[1].toInt() > 0)
            window.resize(size[0].toInt(), size[1].toInt());
        const QStringList keys = qEnvironmentVariable("OMARCHY_LOOK_KEYS").split(' ', Qt::SkipEmptyParts);
        for (int i = 0; i < keys.size(); ++i) {
            QTimer::singleShot(800 + i * 300, &window, [&window, key = QKeySequence(keys[i])] {
                bool handled = false;
                for (QAction *action : window.findChildren<QAction *>()) {
                    if (action->isEnabled() && action->shortcuts().contains(key)) {
                        action->trigger();
                        handled = true;
                        break;
                    }
                }
                if (!handled) {
                    for (QShortcut *shortcut : window.findChildren<QShortcut *>()) {
                        if (shortcut->isEnabled() && shortcut->keys().contains(key)) {
                            QMetaObject::invokeMethod(shortcut, "activated");
                            handled = true;
                            break;
                        }
                    }
                }
                if (!handled && key.count() > 0) {
                    const QKeyCombination combo = key[0];
                    QWidget *target = QApplication::focusWidget() ? QApplication::focusWidget() : &window;
                    QKeyEvent press(QEvent::KeyPress, combo.key(), combo.keyboardModifiers());
                    QKeyEvent release(QEvent::KeyRelease, combo.key(), combo.keyboardModifiers());
                    QCoreApplication::sendEvent(target, &press);
                    QCoreApplication::sendEvent(target, &release);
                }
            });
        }
        const int delay = qEnvironmentVariableIsSet("OMARCHY_LOOK_DELAY_MS")
                              ? qEnvironmentVariableIntValue("OMARCHY_LOOK_DELAY_MS")
                              : 1500;
        QTimer::singleShot(800 + keys.size() * 300 + delay, &window, [&window, lookShot] {
            window.grab().save(lookShot);
            QCoreApplication::quit();
        });
    }
    return app.exec();
}
