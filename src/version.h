#pragma once

// Single source of the app version; packaging/arch/PKGBUILD and the release
// script read it too.
#define KONOS_VERSION "0.7.13"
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

// Where updates are published: this repository's releases, which also serve the
// pacman repository. The update check reads the latest release from it.
#define KONOS_RELEASES_REPO "TheDoodAbides87/konos"
