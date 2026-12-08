#pragma once

// Single source of the app version.
#define KONOS_VERSION "0.8.2"
#define KONOS_CHANNEL "beta"
#define KONOS_VERSION_LABEL KONOS_VERSION " Beta"

// The window's app id, which is also the desktop file name.
#ifndef KONOS_APP_ID
#define KONOS_APP_ID "konos"
#endif

#define KONOS_EDITION "Omarchy"

// Project and release URLs on GitHub (packaged for Omarchy via omacom/omarchy-pkgs).
#define KONOS_PROJECT_PATH "TheDoodAbides87/konos"
#define KONOS_PROJECT_URL "https://github.com/" KONOS_PROJECT_PATH
#define KONOS_RELEASES_URL KONOS_PROJECT_URL "/releases"
#define KONOS_DOWNLOAD_URL KONOS_PROJECT_URL "/releases/latest/download"
#define KONOS_UPDATE_URL KONOS_DOWNLOAD_URL "/version.json"
