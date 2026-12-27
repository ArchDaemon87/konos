#include "locations.h"

#include <QSet>
#include <QUrl>

namespace {

const QSet<QString> kVideoExt = {"mp4", "mkv", "avi", "mov", "webm", "m4v", "wmv", "flv", "mpg",
                                 "mpeg", "ts", "m2ts", "mts", "3gp", "ogv", "vob", "divx", "asf",
                                 "rm", "rmvb", "f4v", "mxf", "y4m"};
const QSet<QString> kAudioExt = {"mp3", "flac", "ogg", "oga", "opus", "m4a", "aac", "wav", "wma",
                                 "alac", "aiff", "aif", "ape", "mka", "wv", "mpc", "ac3", "dts",
                                 "mid", "midi", "spx", "tta", "m4b", "dsf"};
const QSet<QString> kPlaylistExt = {"m3u", "m3u8", "pls", "xspf"};
const QSet<QString> kSubtitleExt = {"srt", "ass", "ssa", "sub", "vtt", "idx", "smi", "txt"};

} // namespace

namespace locations {

QString suffix(const QString &path)
{
    const int dot = path.lastIndexOf('.');
    return dot < 0 ? QString() : path.mid(dot + 1).toLower();
}

bool isVideo(const QString &path) { return kVideoExt.contains(suffix(path)); }
bool isAudio(const QString &path) { return kAudioExt.contains(suffix(path)); }
bool isPlaylist(const QString &path) { return kPlaylistExt.contains(suffix(path)); }
bool isSubtitle(const QString &path) { return kSubtitleExt.contains(suffix(path)); }

bool isUrl(const QString &location)
{
    const int colon = location.indexOf("://");
    return colon > 1 && !location.startsWith("file://");
}

EntryKind kindFor(const QString &location)
{
    if (isUrl(location))
        return isAudio(QUrl(location).path()) ? EntryKind::Audio : EntryKind::Stream;
    if (isAudio(location))
        return EntryKind::Audio;
    return EntryKind::Video;
}

} // namespace locations
