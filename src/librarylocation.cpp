#include "librarylocation.h"

#include <QObject>

QString sectionName(Section s)
{
    switch (s) {
    case Section::Home: return QObject::tr("Home");
    case Section::Videos: return QObject::tr("Videos");
    case Section::Music: return QObject::tr("Music");
    case Section::Network: return QObject::tr("Network");
    case Section::Playlists: return QObject::tr("Playlists");
    case Section::Recent: return QObject::tr("Recent");
    case Section::Queue: return QObject::tr("Play Queue");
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
    if (loc.section == Section::Videos && loc.videos.isEmpty())
        loc.videos = "videos";
    return loc;
}
