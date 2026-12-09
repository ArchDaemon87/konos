#include "prefs.h"

#include <QDir>
#include <QHash>
#include <QSettings>
#include <QStandardPaths>

static const QHash<QString, QVariant> &defaults()
{
    static const QHash<QString, QVariant> d = {
        {"ui/theme", 0},
        {"ui/accent", 0},
        {"omarchy/theme", 3},  // Omarchy build: follow the desktop theme
        {"omarchy/accent", 9}, // ...and its accent
        {"ui/language", "English"},
        {"ui/startInLibrary", true},
        {"ui/autoHideMs", 2500},
        {"ui/pauseOnMinimize", false},
        {"ui/remainingTime", false},
        {"ui/clickPause", false},
        {"ui/thumbSize", 1},
        {"ui/sidePanel", true},
        {"ui/queueRecentFolded", false},
        {"ui/miniPlayer", true},  // the player in a corner of the library while something plays
        {"ui/miniCorner", 3},     // 0 top left, 1 top right, 2 bottom left, 3 bottom right
        {"ui/libraryQueue", false}, // the queue beside the library
        {"ui/viewModes", ""},
        {"ui/controlsLeft", "default"},  // Customize Player: ids left of the seek bar
        {"ui/controlsRight", "default"}, // …and right of it
        {"ui/rightPanel", false},
        {"audio/device", ""},
        {"osd/showKeys", true},
        {"ui/rightTab", 0},
        {"startup/confirmDialogs", true},
        {"startup/restoreSession", false},
        {"updates/check", true},
        {"updates/lastCheck", 0},
        {"diag/developer", false},
        {"diag/saveLog", false},
        {"diag/logFile", QDir::homePath() + "/konos.log"},
        {"diag/logLevel", 0},
        {"privacy/history", true},
        {"privacy/positions", true},
        {"privacy/metaNetwork", false},
        {"art/fanart", false},        // Fanart.tv artwork: needs the user's own key
        {"art/fanartKey", ""},
        {"art/discogs", false},       // Discogs artwork: needs the user's own token
        {"art/discogsToken", ""},
        {"art/artistSource", ""},     // Choose Artist Image: "" all sources, or one source id
        {"art/albumSource", ""},      // Download Album Art: the same
        {"controls/seekStep", 10},
        {"controls/volumeStep", 5},
        {"controls/wheel", 0},
        {"playback/resume", 0},
        {"playback/autoNext", true},
        {"playback/speed", 1.0},
        {"playback/repeat", 0},
        {"playback/shuffle", false},
        {"video/hw", true},
        {"video/deinterlace", "off"},
        {"video/aspect", "Auto"},
        {"video/streamResolution", -1}, // adaptive streams: preferred height, -1 = best
        {"playback/subTimeline", false}, // subtitle timeline above the controls
        {"playback/waveform", false},    // audio waveform behind the seek bar
        {"playback/metadata", false},    // title and media details over the video
        {"audio/visualizer", ""},        // audio-only media: spectrum, scope, … instead of the cover
        {"audio/visualizerMode", "spectrum"}, // last visualizer style picked when toggling it on
        {"music/spinningRecord", true},  // animated vinyl record behind the album art
        {"subs/default", ""},            // track picked on open: "", "off", "track:N" or "lang:xx"
        {"audio/default", ""},           // the same for audio
        {"audio/volume", 80},
        {"audio/muted", false},
        {"subs/fuzzy", 3},             // subtitle files loaded by name: 0 off … 4 exact (VLC's fuzziness)
        {"subs/encoding", ""},         // "" automatic, or a character set for old subtitle files
        {"subs/paths", ""},            // extra folders searched for subtitles ("" = VLC's)
        {"controls/doubleClick", 0},   // 0 fullscreen, 1 play/pause, 2 nothing
        {"controls/hwheel", 0},        // sideways scrolling: 0 seek, 1 volume, 2 nothing
        {"playback/resumeRewind", 0},  // seconds to go back when resuming
        {"playback/minResume", 0},     // minutes: shorter items aren't resumed
        {"video/dropLate", true},
        {"audio/timeStretch", true},
        {"audio/replayGain", "none"},
        {"audio/output", ""},
        {"library/showHidden", false},
        {"network/directories", true}, // radio-browser.info and Apple's podcast search
        {"network/proxy", ""},
        {"network/reconnect", false},
        {"performance/threads", 0},
        {"performance/fastDecode", false},
        {"snapshot/width", 0},
        {"snapshot/naming", 0},
        {"subs/language", ""},
        {"library/videoFolders", QStringList{QStandardPaths::writableLocation(QStandardPaths::MoviesLocation)}},
        {"library/musicFolders", QStringList{QStandardPaths::writableLocation(QStandardPaths::MusicLocation)}},
        {"network/caching", 1000},
        {"performance/fileCaching", 300},
        {"performance/skipLoop", 0},
        {"performance/fastSeek", false},
        {"record/dir", QStandardPaths::writableLocation(QStandardPaths::MoviesLocation) + "/Konos Recordings"},
        {"snapshot/dir", QStandardPaths::writableLocation(QStandardPaths::PicturesLocation) + "/Konos Snapshots"},
        {"snapshot/format", "png"},
        {"advanced/args", ""},
        {"opensubtitles/apiKey", ""},
        {"opensubtitles/user", ""},
        {"opensubtitles/token", ""},   // session token only; the password is never stored
        {"opensubtitles/baseUrl", ""},
        {"opensubtitles/language", ""},
        {"music/artistMode", "artist"}, // or "albumartist"
        {"music/artistArt", "cover"},   // Artists show album covers, or "artist" pictures
        {"music/albumYearDesc", false},
    };
    return d;
}

Prefs &Prefs::instance()
{
    static Prefs p;
    return p;
}

QVariant Prefs::get(const QString &key) const
{
    if (const auto it = m_cache.constFind(key); it != m_cache.cend())
        return *it;
    const QVariant v = m_settings.value(key, defaults().value(key));
    m_cache.insert(key, v);
    return v;
}

void Prefs::set(const QString &key, const QVariant &value)
{
    if (get(key) == value)
        return;
    m_cache.insert(key, value);
    m_settings.setValue(key, value);
    emit changed(key);
}

void Prefs::reload()
{
    m_settings.sync();
    m_cache.clear();
}
