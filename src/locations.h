#pragma once

#include <QString>

// What a location is, judged by its name alone: the extension lists, and the
// test that tells a URL from a path. These rules decide what the library shows
// and how it plays a thing, and they used to live inside Library — which drags
// in a thumbnail cache, a save timer and Qt's pixmaps. Kept here they need
// nothing but a string, so tests can cover them without a file system.
enum class EntryKind { Folder, Video, Audio, Playlist, Stream, Action, Category, Group };

namespace locations {

// The lower-case suffix after the last dot, or empty when there is none.
QString suffix(const QString &path);

bool isVideo(const QString &path);
bool isAudio(const QString &path);
bool isPlaylist(const QString &path);
bool isSubtitle(const QString &path);

// Anything with a scheme but file:// — a radio stream, a channel list, a podcast.
bool isUrl(const QString &location);

// What a section of the library stores this as. A URL to a song is audio, any
// other URL is a stream; everything else that is not audio is video.
EntryKind kindFor(const QString &location);

} // namespace locations
