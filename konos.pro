# Konos (Konos Media Player) — a media player built on libVLC.
TEMPLATE = app
TARGET = konos
QT += widgets svg openglwidgets dbus network
CONFIG += c++17 release
CONFIG -= debug_and_release

# The code uses Qt 6.7+ APIs; the releases are built with 6.12 and the oldest
# tested build is 6.8 (Debian 13). Fail with one readable line instead of a
# screen of compile errors on an older Qt.
!versionAtLeast(QT_VERSION, 6.8.0) {
    error("Konos needs Qt 6.8 or newer, but this Qt is $$QT_VERSION.")
}

# libVLC (public API) + libvlccore (object variables for audio/video filters)
INCLUDEPATH += /usr/include/vlc/plugins
LIBS += -lvlc -lvlccore -ltag

# Developer-only UI scripting for screenshots: qmake CONFIG+=devhooks
devhooks: DEFINES += KONOS_DEVHOOKS
devhooks: QT += testlib
devhooks: SOURCES += src/devscript.cpp

# Release build optimization & binary hardening
QMAKE_CXXFLAGS_RELEASE += -flto=auto -ffunction-sections -fdata-sections -fstack-protector-strong
QMAKE_LFLAGS_RELEASE += -flto=auto -Wl,--gc-sections -Wl,--as-needed -Wl,-z,relro,-z,now

# OpenSubtitles API key baked into this build (else users add one in Settings):
#   OPENSUBTITLES_API_KEY=... qmake6
OS_KEY = $$(OPENSUBTITLES_API_KEY)
!isEmpty(OS_KEY): DEFINES += KONOS_OPENSUBTITLES_KEY=\\\"$$OS_KEY\\\"

# Omarchy build: also follows the Omarchy desktop theme (qmake CONFIG+=omarchy).
# The Arch package is built this way.
omarchy: DEFINES += KONOS_OMARCHY

# Flatpak build (qmake CONFIG+=flatpak, see packaging/flatpak): the app id is the
# Flatpak app id, so the window and the exported desktop file agree.
flatpak: DEFINES += KONOS_APP_ID=\\\"io.github.TheDoodAbides87.Konos\\\"

SOURCES += \
    src/main.cpp \
    src/collation.cpp \
    src/albumpanel.cpp \
    src/updatecheck.cpp \
    src/updatemanifest.cpp \
    src/versioncmp.cpp \
    src/subtitleparse.cpp \
    src/netfeeds.cpp \
    src/librarydialogs.cpp \
    src/miniplayer.cpp \
    src/shortcuts.cpp \
    src/datafile.cpp \
    src/mediadialogs.cpp \
    src/customizeplayer.cpp \
    src/profiles.cpp \
    src/onboarding.cpp \
    src/showpresets.cpp \
    src/subtitlecues.cpp \
    src/subtitletimeline.cpp \
    src/mediainfocard.cpp \
    src/appstyle.cpp \
    src/artistimages.cpp \
    src/artsources.cpp \
    src/chrome.cpp \
    src/disc.cpp \
    src/effects.cpp \
    src/filedialogs.cpp \
    src/homepage.cpp \
    src/fxpanels.cpp \
    src/library.cpp \
    src/librarydelegate.cpp \
    src/librarymenus.cpp \
    src/librarylocation.cpp \
    src/libraryview.cpp \
    src/locations.cpp \
    src/mainwindow.cpp \
    src/overlay.cpp \
    src/mainwindowui.cpp \
    src/musiceditors.cpp \
    src/mpris.cpp \
    src/playerpanel.cpp \
    src/durations.cpp \
    src/musicindex.cpp \
    src/opensubtitles.cpp \
    src/player.cpp \
    src/prefs.cpp \
    src/quicksettings.cpp \
    src/seekpreview.cpp \
    src/settingsdialog.cpp \
    src/subtitleoverlay.cpp \
    src/theme.cpp \
    src/videowidget.cpp \
    src/waveform.cpp \
    src/vlcvars.cpp \
    src/widgets.cpp

HEADERS += \
    src/collation.h \
    src/appstyle.h \
    src/albumpanel.h \
    src/updatecheck.h \
    src/updatemanifest.h \
    src/versioncmp.h \
    src/subtitleparse.h \
    src/netfeeds.h \
    src/librarydialogs.h \
    src/miniplayer.h \
    src/shortcuts.h \
    src/datafile.h \
    src/mediadialogs.h \
    src/customizeplayer.h \
    src/profiles.h \
    src/onboarding.h \
    src/showpresets.h \
    src/subtitlecues.h \
    src/subtitletimeline.h \
    src/mediainfocard.h \
    src/artistimages.h \
    src/artsources.h \
    src/chrome.h \
    src/disc.h \
    src/effects.h \
    src/filedialogs.h \
    src/homepage.h \
    src/fxpanels.h \
    src/library.h \
    src/librarydetails.h \
    src/libraryroles.h \
    src/librarylocation.h \
    src/libraryview.h \
    src/locations.h \
    src/mainwindow.h \
    src/overlay.h \
    src/musiceditors.h \
    src/mpris.h \
    src/playerpanel.h \
    src/durations.h \
    src/musicindex.h \
    src/opensubtitles.h \
    src/player.h \
    src/prefs.h \
    src/quicksettings.h \
    src/seekpreview.h \
    src/settingsdialog.h \
    src/subtitleoverlay.h \
    src/theme.h \
    src/version.h \
    src/videowidget.h \
    src/waveform.h \
    src/vlcvars.h \
    src/widgets.h

RESOURCES += resources/resources.qrc

target.path = /usr/bin
desktop.path = /usr/share/applications
desktop.files = packaging/konos.desktop
license.path = /usr/share/licenses/konos
license.files = LICENSE resources/fonts/Inter-LICENSE.txt
INSTALLS += target desktop license
# The app icon at each size (packaging/make-icon.py makes them).
for(size, $$list(16 24 32 48 64 128 256 512)) {
    eval(icon$${size}.path = /usr/share/icons/hicolor/$${size}x$${size}/apps)
    eval(icon$${size}.files = packaging/icons/$${size}x$${size}/konos.png)
    INSTALLS += icon$${size}
}
