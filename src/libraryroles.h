#pragma once

// What a library row is, an album's songs anchored to it, and the few small
// questions the model, the delegate and the menus all ask about a row: how many
// items is that, how long is it, is it media, has it been watched. The roles are
// the model's vocabulary, so they are declared once, here.

#include <QModelIndex>
#include <QString>

#include "durations.h"
#include "library.h"
#include "prefs.h"
#include "musicindex.h"

// Rows of the play queue being dragged within it (their positions, comma-separated).
inline constexpr const char *kQueueRowsMime = "application/x-konos-queue-rows";

enum Roles {
    KindRole = Qt::UserRole + 1,
    PathRole,
    OrderRole,
    SizeRole,
    DateRole,
    IconRole,   // icon name, for categories and groups
    ThumbRole,  // file whose thumbnail/cover to show (groups: one of their tracks)
    DetailRole, // right-hand text in list rows ("3 songs")
    YearRole,   // music: release year (0 = unknown)
    ArtistRole, // music: artist (albums: album artist)
    AlbumRole,  // music: album
    AnchorRole, // the open album's songs: the source row they follow
};

// Sort keys. Which ones a view offers depends on what it lists.
enum SortKey { SortDefault, SortName, SortDate, SortSize, SortYear, SortArtist, SortAlbum,
               SortUnwatched, SortWatched, SortDuration, SortProgress };

// Watched state for sorting: 0 not started, 1 part watched, 2 watched.
inline int watchState(const QModelIndex &idx)
{
    const double p = library().progress(idx.data(PathRole).toString());
    return p >= 0.95 ? 2 : p > 0.01 ? 1 : 0;
}

inline qint64 lengthOf(const QModelIndex &idx)
{
    const auto kind = EntryKind(idx.data(KindRole).toInt());
    if (kind != EntryKind::Video && kind != EntryKind::Audio)
        return -1;
    const QString path = idx.data(PathRole).toString();
    if (const MusicIndex::Track *t = musicIndex().track(path); t && t->duration > 0)
        return t->duration;
    return Library::isUrl(path) ? -1 : Durations::instance().duration(path);
}

inline QString itemCount(int n) { return n == 1 ? QObject::tr("1 item") : QObject::tr("%1 items").arg(n); }

inline QString songCount(int n) { return n == 1 ? QObject::tr("1 song") : QObject::tr("%1 songs").arg(n); }

inline MusicIndex::Field musicField(const QString &view)
{
    if (view == "artists")
        return prefs().get("music/artistMode").toString() == "albumartist" ? MusicIndex::AlbumArtist
                                                                            : MusicIndex::Artist;
    return view == "genres" ? MusicIndex::Genre : MusicIndex::Album;
}

inline QString musicViewName(const QString &view)
{
    if (view == "songs")
        return QObject::tr("Songs");
    if (view == "folders")
        return QObject::tr("Folders");
    if (view == "artists")
        return QObject::tr("Artists"); // whichever tag it's grouped by
    return MusicIndex::fieldName(musicField(view));
}

// Sorting is remembered per kind of list ("music/albums", "music/artists/group", "videos"…).
inline QString sortContext(Section section, const QString &music, bool inGroup, bool inAlbum = false)
{
    if (section != Section::Music || music.isEmpty() || music == "folders")
        return QString::number(int(section));
    return "music/" + music + (inAlbum ? "/album" : inGroup ? "/group" : "");
}

inline MusicIndex::Within within(MusicIndex::Field field, const QString &key)
{
    return {field, key, true};
}


inline bool isMediaEntry(const QModelIndex &idx)
{
    const auto kind = EntryKind(idx.data(KindRole).toInt());
    return kind == EntryKind::Video || kind == EntryKind::Audio || kind == EntryKind::Stream;
}

