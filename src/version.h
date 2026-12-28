#pragma once

// Single source of the app version.
#define KONOS_VERSION "2.0.0"
#define KONOS_CHANNEL "beta.1"
#define KONOS_VERSION_LABEL KONOS_VERSION " (" KONOS_CHANNEL ")"

// The window's app id, which is also the desktop file name.
#ifndef KONOS_APP_ID
#define KONOS_APP_ID "konos"
#endif

#define KONOS_EDITION "Omarchy"

// Project and release URLs on GitHub (packaged for Omarchy via omacom/omarchy-pkgs).
#define KONOS_PROJECT_PATH "ArchDaemon87/konos"
#define KONOS_PROJECT_URL "https://github.com/" KONOS_PROJECT_PATH
#define KONOS_RELEASES_URL KONOS_PROJECT_URL "/releases"
