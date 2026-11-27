#pragma once

#include <QString>

// Compares two version strings the way the release channel needs it:
// "0.7.13-beta" < "0.7.13-rc" < "0.7.13" < "0.7.14-beta".
// A leading "v" and a missing channel are accepted; numeric parts compare as
// numbers, so "0.10" is newer than "0.9".
// Returns <0, 0 or >0 like strcmp.
int compareVersions(const QString &a, const QString &b);
