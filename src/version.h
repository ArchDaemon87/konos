#pragma once

// Single source of the app version; packaging/arch/PKGBUILD and the release
// script read it too.
#define KONOS_VERSION "0.7.14"
#define KONOS_CHANNEL "beta"
#define KONOS_VERSION_LABEL KONOS_VERSION " Beta"

// The window's app id, which is also the desktop file name. The Flatpak build
// sets it to the Flatpak app id (qmake CONFIG+=flatpak) so the icon, the
// taskbar and the desktop entry agree.
#ifndef KONOS_APP_ID
#define KONOS_APP_ID "konos"
#endif

// The Omarchy build (qmake CONFIG+=omarchy, used for the Arch package) also
// follows the Omarchy desktop theme when it's there.
#define KONOS_EDITION ""

// Where the project lives and where release files are published. The pacman
// repository, the AppImage and version.json are served by GitLab Pages from
// the tag pipeline; the update check reads version.json.
#define KONOS_PROJECT_PATH "thedoodabides87/konos"
#define KONOS_PROJECT_URL "https://gitlab.com/" KONOS_PROJECT_PATH
#define KONOS_RELEASES_URL KONOS_PROJECT_URL "/-/releases"
#define KONOS_DOWNLOAD_URL "https://thedoodabides87.gitlab.io/konos"
#define KONOS_UPDATE_URL KONOS_DOWNLOAD_URL "/version.json"
