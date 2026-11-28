#include "librarylocation.h"

#include <QCoreApplication>

QString sectionName(Section s)
{
    switch (s) {
    case Section::Home: return QCoreApplication::translate("Section", "Home");
    case Section::Videos: return QCoreApplication::translate("Section", "Videos");
    case Section::Music: return QCoreApplication::translate("Section", "Music");
    case Section::Network: return QCoreApplication::translate("Section", "Network");
    case Section::Playlists: return QCoreApplication::translate("Section", "Playlists");
    case Section::Recent: return QCoreApplication::translate("Section", "Recent");
    case Section::Queue: return QCoreApplication::translate("Section", "Play Queue");
    }
    return {};
}

QString sectionIcon(Section s)
{
    switch (s) {
    case Section::Home: return "home";
    case Section::Videos: return "videos";
    case Section::Music: return "music";
    case Section::Network: return "network";
    case Section::Playlists: return "playlist";
    case Section::Recent: return "recent";
    case Section::Queue: return "queue";
    }
    return {};
}

Location normalized(const Location &target)
{
    Location loc = target;
    if (loc.section == Section::Music && loc.music.isEmpty())
        loc.music = "artists";
    // A music folder (e.g. from Home) opens under Music → Folders.
    if (loc.section == Section::Music && !loc.path.isEmpty())
        loc.music = "folders";
    return loc;
}
