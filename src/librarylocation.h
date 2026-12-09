#pragma once

#include <QString>

// Where the library is, and what a section is called. Pure: no widgets, no
// file system. LibraryView keeps one of these as its current place, and the
// sidebar, the breadcrumb and Home all speak in these terms.
enum class Section { Home, Videos, Music, Network, Playlists, Recent, Queue };

QString sectionName(Section s);
QString sectionIcon(Section s);

struct Location {
    Section section = Section::Home;
    QString path;     // folder within the section root
    QString playlist; // open playlist name
    QString music;    // Music view: "songs", "albums", "artists", "genres" or "folders"
    QString group;    // open album/artist/genre: "g:" + its key
    QString album;    // an album opened from an artist: "a:" + its key
    QString videos;   // Videos view: "videos" (/home/<user>/Videos) or "drives" (mounted drives)
    Location(Section s = Section::Home, const QString &p = {}, const QString &pl = {}, const QString &m = {},
             const QString &g = {}, const QString &a = {}, const QString &v = {})
        : section(s), path(p), playlist(pl), music(m), group(g), album(a), videos(v)
    {
    }
    bool operator==(const Location &o) const
    {
        return section == o.section && path == o.path && playlist == o.playlist && music == o.music &&
               group == o.group && album == o.album && videos == o.videos;
    }
};

// The place a request actually lands on. Music has no root page of its own —
// its views live in the sidebar — so Music with no view means Artists, its
// first, and a folder asked for under Music opens under Folders.
Location normalized(const Location &target);
