#include "player.h"
#include "audiospectrum.h"
#include "library.h"
#include "disc.h"
#include "nativeaudio.h"
#include "prefs.h"
#include "subtitlecues.h"
#include "version.h"
#include "vlcvars.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <vector>
#include <QFileInfo>
#include <QProcess>
#include <QRegularExpression>
#include <QTime>
#include <QUrl>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <new>
#include <vlc/vlc.h>

Player::FrameBuffer::~FrameBuffer()
{
    if (data)
        ::operator delete(data, std::align_val_t{32});
}

bool Player::FrameBuffer::allocate(size_t n)
{
    if (data && bytes == n)
        return true;
    if (data) {
        ::operator delete(data, std::align_val_t{32});
        data = nullptr;
        bytes = 0;
    }
    if (n > 0) {
        data = static_cast<uchar *>(::operator new(n, std::align_val_t{32}, std::nothrow));
        if (!data)
            return false;
        std::memset(data, 0, n);
        bytes = n;
    }
    return true;
}
#include <vlc/libvlc_dialog.h>

// ---------------------------------------------------------------------------
// Logging: libVLC messages go to stderr in developer mode and/or to a log file.

namespace {
struct LogSink {
    QMutex mutex;
    QFile file;
    std::atomic<bool> developer{false};
    std::atomic<bool> toFile{false};
    std::atomic<int> minLevel{LIBVLC_ERROR};

    void configure()
    {
        QMutexLocker lock(&mutex);
        developer = prefs().flag("diag/developer");
        toFile = prefs().flag("diag/saveLog");
        static const int levels[] = {LIBVLC_ERROR, LIBVLC_WARNING, LIBVLC_NOTICE, LIBVLC_DEBUG};
        minLevel = levels[qBound(0, prefs().integer("diag/logLevel"), 3)];
        const QString path = prefs().string("diag/logFile");
        if (file.isOpen() && (file.fileName() != path || !toFile))
            file.close();
        if (toFile && !file.isOpen() && !path.isEmpty()) {
            file.setFileName(path);
            (void)file.open(QIODevice::Append | QIODevice::Text);
        }
    }
};
LogSink &logSink()
{
    static LogSink sink;
    return sink;
}
} // namespace

static void vlcLog(void *, int level, const libvlc_log_t *ctx, const char *fmt, va_list args)
{
    LogSink &sink = logSink();
    const bool dev = sink.developer;
    const bool file = sink.toFile && level >= sink.minLevel;
    if (!dev && !file)
        return;
    char buffer[2048];
    vsnprintf(buffer, sizeof buffer, fmt, args);
    const char *module = nullptr;
    const char *file_ = nullptr;
    unsigned line = 0;
    libvlc_log_get_context(ctx, &module, &file_, &line);
    static const char *names[] = {"debug", "?", "info", "warning", "error"};
    const char *levelName = names[qBound(0, level, 4)];
    if (dev)
        fprintf(stderr, "[vlc %s] %s: %s\n", levelName, module ? module : "-", buffer);
    if (file) {
        QMutexLocker lock(&sink.mutex);
        if (sink.file.isOpen()) {
            const QByteArray lineText = QDateTime::currentDateTime().toString(Qt::ISODate).toUtf8() + " [" +
                                        levelName + "] " + (module ? module : "-") + ": " + buffer + "\n";
            sink.file.write(lineText);
            sink.file.flush();
        }
    }
}

// ---------------------------------------------------------------------------

Player::Player(QObject *parent) : QObject(parent)
{
    m_volume = prefs().integer("audio/volume");
    m_muted = prefs().flag("audio/muted");
    m_rate = prefs().get("playback/speed").toFloat();
    m_deinterlace = prefs().string("video/deinterlace");

    logSink().configure();
    connect(&prefs(), &Prefs::changed, this, [](const QString &key) {
        if (key.startsWith("diag/"))
            logSink().configure();
    });

    m_effectsTimer.setSingleShot(true);
    m_effectsTimer.setInterval(40);
    connect(&m_effectsTimer, &QTimer::timeout, this, [this] {
        const auto groups = m_dirtyGroups;
        m_dirtyGroups.clear();
        for (int g : groups)
            applyEffects(Effects::Group(g));
    });
    connect(&fx(), &Effects::changed, this, [this](Effects::Group g, bool live) {
        if (!live)
            return;
        m_dirtyGroups.insert(g);
        m_effectsTimer.start();
    });
    connect(&SubtitleCues::instance(), &SubtitleCues::ready, this, [this](const QString &key) {
        if (key != m_nativeSubKey || m_nativeSubTrack < 0)
            return;
        if (SubtitleCues::instance().state(key) == SubtitleCues::Failed) {
            // Extraction failed (e.g. bitmap track or ffmpeg unavailable): fall back to libVLC.
            const int id = m_nativeSubTrack;
            m_nativeSubTrack = -1;
            m_nativeSubKey.clear();
            if (m_useNativeVideo) {
                m_forceSoftware = true;
                m_pendingSubTrack = id;
                restart();
                return;
            }
            if (m_mp)
                libvlc_video_set_spu(m_mp, id);
            checkOverlayDecoding();
            emit tracksChanged();
        } else {
            emit frameReady();
        }
    });

    m_restartTimer.setSingleShot(true);
    connect(&m_restartTimer, &QTimer::timeout, this, &Player::restart);
    m_overlayCheckTimer.setSingleShot(true);
    connect(&m_overlayCheckTimer, &QTimer::timeout, this, &Player::checkOverlayDecoding);

    // Phase 1 native audio engine (FFmpeg 9 + PipeWire).
    m_nativeAudio = new NativeAudioPlayer(this);
    m_nativeAudio->setVolume(m_volume);
    m_nativeAudio->setMuted(m_muted);
    m_nativeAudio->setRate(m_rate);
    connect(m_nativeAudio, &NativeAudioPlayer::stateChanged, this, [this](NativeAudioPlayer::State s) {
        if (!m_useNativeAudio)
            return;
        setState(static_cast<Player::State>(int(s)));
    });
    connect(m_nativeAudio, &NativeAudioPlayer::timeChanged, this, [this](qint64 ms) {
        if (!m_useNativeAudio)
            return;
        m_lastTime = ms;
        emit timeChanged(ms);
    });
    connect(m_nativeAudio, &NativeAudioPlayer::seeked, this, [this](qint64 ms) {
        if (!m_useNativeAudio)
            return;
        m_lastTime = ms;
        emit seeked(ms);
    });
    connect(m_nativeAudio, &NativeAudioPlayer::lengthChanged, this, [this](qint64 ms) {
        if (!m_useNativeAudio)
            return;
        m_length = ms;
        emit lengthChanged(ms);
    });
    connect(m_nativeAudio, &NativeAudioPlayer::endReached, this, [this] {
        if (!m_useNativeAudio)
            return;
        emit endReached();
    });
    connect(m_nativeAudio, &NativeAudioPlayer::metaChanged, this, [this] {
        if (!m_useNativeAudio)
            return;
        m_title = m_nativeAudio->title();
        m_artist = m_nativeAudio->artist();
        m_album = m_nativeAudio->album();
        m_artwork = m_nativeAudio->artworkPath();
        emit metaChanged();
    });
    connect(m_nativeAudio, &NativeAudioPlayer::errorOccurred, this, [this](const QString &msg) {
        if (!m_useNativeAudio)
            return;
        m_error = msg;
        emit errorOccurred(msg);
    });

    // Phase 2 native video engine (FFmpeg 9 + VA-API + PipeWire).
    m_nativeVideo = new NativeVideoPlayer(this);
    m_nativeVideo->setVolume(m_volume);
    m_nativeVideo->setMuted(m_muted);
    m_nativeVideo->setRate(m_rate);
    m_nativeVideo->setDeinterlace(m_deinterlace);
    m_nativeVideo->setAllow10Bit(m_allow10Bit.load(std::memory_order_relaxed));
    m_nativeVideo->setFrameCallback([this](const NativeVideoPlayer::FrameData &fd) { publishFrame(fd); });
    connect(m_nativeVideo, &NativeVideoPlayer::stateChanged, this, [this](NativeVideoPlayer::State s) {
        if (!m_useNativeVideo)
            return;
        setState(static_cast<Player::State>(int(s)));
    });
    connect(m_nativeVideo, &NativeVideoPlayer::timeChanged, this, [this](qint64 ms) {
        if (!m_useNativeVideo)
            return;
        m_lastTime = ms;
        emit timeChanged(ms);
    });
    connect(m_nativeVideo, &NativeVideoPlayer::seeked, this, [this](qint64 ms) {
        if (!m_useNativeVideo)
            return;
        m_lastTime = ms;
        emit seeked(ms);
    });
    connect(m_nativeVideo, &NativeVideoPlayer::lengthChanged, this, [this](qint64 ms) {
        if (!m_useNativeVideo)
            return;
        m_length = ms;
        emit lengthChanged(ms);
    });
    connect(m_nativeVideo, &NativeVideoPlayer::endReached, this, [this] {
        if (!m_useNativeVideo)
            return;
        emit endReached();
    });
    connect(m_nativeVideo, &NativeVideoPlayer::metaChanged, this, [this] {
        if (!m_useNativeVideo)
            return;
        m_title = m_nativeVideo->title();
        m_artist = m_nativeVideo->artist();
        m_album = m_nativeVideo->album();
        emit metaChanged();
    });
    connect(m_nativeVideo, &NativeVideoPlayer::tracksChanged, this, [this] {
        if (!m_useNativeVideo)
            return;
        // Remote extensionless audio streams (internet radio) have no video track:
        // enable the 60 FPS native visualizer when active.
        const bool hasVid = !videoTracks().isEmpty();
        const bool wantVis = !hasVid && !m_visualizer.isEmpty();
        if (m_visualActive != wantVis) {
            m_visualActive = wantVis;
            emit visualizerChanged();
        }
        emit tracksChanged();
    });
    connect(m_nativeVideo, &NativeVideoPlayer::chaptersChanged, this, [this] {
        if (!m_useNativeVideo)
            return;
        emit chaptersChanged();
    });
    connect(m_nativeVideo, &NativeVideoPlayer::subtitleOverlayUpdated, this, [this] {
        if (!m_useNativeVideo)
            return;
        emit frameReady();
    });
    connect(m_nativeVideo, &NativeVideoPlayer::errorOccurred, this, [this](const QString &msg) {
        if (!m_useNativeVideo)
            return;
        m_error = msg;
        emit errorOccurred(msg);
    });

    // Phase 5 native optical disc engine (Audio CD via libcdio, DVD via libdvdnav, Blu-ray via libbluray).
    m_nativeDisc = new NativeDiscPlayer(this);
    m_nativeDisc->setVolume(m_volume);
    m_nativeDisc->setMuted(m_muted);
    m_nativeDisc->setRate(m_rate);
    m_nativeDisc->setDeinterlace(m_deinterlace);
    m_nativeDisc->setAllow10Bit(m_allow10Bit.load(std::memory_order_relaxed));
    m_nativeDisc->setFrameCallback([this](const NativeVideoPlayer::FrameData &fd) { publishFrame(fd); });
    connect(m_nativeDisc, &NativeDiscPlayer::stateChanged, this, [this](NativeDiscPlayer::State s) {
        if (!m_useNativeDisc)
            return;
        setState(static_cast<Player::State>(int(s)));
    });
    connect(m_nativeDisc, &NativeDiscPlayer::timeChanged, this, [this](qint64 ms) {
        if (!m_useNativeDisc)
            return;
        m_lastTime = ms;
        emit timeChanged(ms);
    });
    connect(m_nativeDisc, &NativeDiscPlayer::seeked, this, [this](qint64 ms) {
        if (!m_useNativeDisc)
            return;
        m_lastTime = ms;
        emit seeked(ms);
    });
    connect(m_nativeDisc, &NativeDiscPlayer::lengthChanged, this, [this](qint64 ms) {
        if (!m_useNativeDisc)
            return;
        m_length = ms;
        emit lengthChanged(ms);
    });
    connect(m_nativeDisc, &NativeDiscPlayer::endReached, this, [this] {
        if (!m_useNativeDisc)
            return;
        emit endReached();
    });
    connect(m_nativeDisc, &NativeDiscPlayer::tracksChanged, this, [this] {
        if (!m_useNativeDisc)
            return;
        emit tracksChanged();
    });
    connect(m_nativeDisc, &NativeDiscPlayer::chaptersChanged, this, [this] {
        if (!m_useNativeDisc)
            return;
        emit chaptersChanged();
    });
    connect(m_nativeDisc, &NativeDiscPlayer::discMenuChanged, this, [this](bool inMenu) {
        if (!m_useNativeDisc)
            return;
        setInMenu(inMenu);
    });
    connect(m_nativeDisc, &NativeDiscPlayer::subtitleOverlayUpdated, this, [this] {
        if (!m_useNativeDisc)
            return;
        emit frameReady();
    });
    connect(m_nativeDisc, &NativeDiscPlayer::errorOccurred, this, [this](const QString &msg) {
        if (!m_useNativeDisc)
            return;
        m_error = msg;
        emit errorOccurred(msg);
    });

    createInstance();
}

Player::~Player()
{
    if (m_nativeDisc)
        m_nativeDisc->stop();
    if (m_nativeVideo)
        m_nativeVideo->stop();
    if (m_nativeAudio)
        m_nativeAudio->stop();
    destroyInstance();
}

QStringList Player::instanceArgs() const
{
    QStringList args = {
        "--no-video-title-show",
        "--no-snapshot-preview",
        "--no-stats",
        "--no-osd",
        "--no-disable-screensaver",
        QString("--network-caching=%1").arg(prefs().integer("network/caching")),
        QString("--file-caching=%1").arg(prefs().integer("performance/fileCaching")),
        QString("--avcodec-skiploopfilter=%1").arg(prefs().integer("performance/skipLoop")),
    };
    if (prefs().flag("performance/fastSeek"))
        args << "--input-fast-seek";
    if (const int fuzzy = qBound(0, prefs().integer("subs/fuzzy"), 4); fuzzy == 0)
        args << "--no-sub-autodetect-file";
    else
        args << "--sub-autodetect-file" << QString("--sub-autodetect-fuzzy=%1").arg(fuzzy);
    if (const QString enc = prefs().string("subs/encoding"); !enc.isEmpty())
        args << "--subsdec-encoding=" + enc;
    if (const QString paths = prefs().string("subs/paths").trimmed(); !paths.isEmpty())
        args << "--sub-autodetect-path=" + paths;
    if (!prefs().flag("video/dropLate"))
        args << "--no-drop-late-frames" << "--no-skip-frames";
    if (!prefs().flag("audio/timeStretch"))
        args << "--no-audio-time-stretch";
    if (const QString rg = prefs().string("audio/replayGain"); rg == "track" || rg == "album")
        args << "--audio-replay-gain-mode=" + rg;
    if (const QString aout = prefs().string("audio/output"); !aout.isEmpty())
        args << "--aout=" + aout;
    if (prefs().flag("network/reconnect"))
        args << "--http-reconnect";
    if (const int threads = prefs().integer("performance/threads"); threads > 0)
        args << QString("--avcodec-threads=%1").arg(threads);
    if (prefs().flag("performance/fastDecode"))
        args << "--avcodec-fast";
    const QString lang = prefs().string("subs/language").trimmed();
    if (!lang.isEmpty())
        args << "--sub-language=" + lang;
    if (!prefs().flag("privacy/metaNetwork"))
        args << "--no-metadata-network-access";
    if (prefs().flag("diag/developer"))
        args << "--verbose=2";
    args << QProcess::splitCommand(prefs().string("advanced/args"));
    return args;
}

void Player::createInstance()
{
    // VLC 3's HTTP access reads the proxy from the environment, like curl.
    // Avoid touching process environment unless the value actually changed.
    static const bool hadEnvHttp = qEnvironmentVariableIsSet("http_proxy");
    static const bool hadEnvHttps = qEnvironmentVariableIsSet("https_proxy");
    static const QByteArray envHttp = qgetenv("http_proxy"), envHttps = qgetenv("https_proxy");
    static QByteArray appliedProxy = QByteArrayLiteral("\x01"); // sentinel: unset
    const QByteArray proxy = prefs().string("network/proxy").trimmed().toUtf8();
    if (proxy != appliedProxy) {
        appliedProxy = proxy;
        if (!proxy.isEmpty()) {
            qputenv("http_proxy", proxy);
            qputenv("https_proxy", proxy);
        } else {
            if (hadEnvHttp)
                qputenv("http_proxy", envHttp);
            else
                qunsetenv("http_proxy");
            if (hadEnvHttps)
                qputenv("https_proxy", envHttps);
            else
                qunsetenv("https_proxy");
        }
    }
    const QStringList args = instanceArgs();
    QList<QByteArray> storage;
    std::vector<const char *> argv;
    for (const QString &a : args)
        storage << a.toUtf8();
    for (const QByteArray &a : storage)
        argv.push_back(a.constData());

    m_vlc = libvlc_new(int(argv.size()), argv.data());
    if (!m_vlc) {
        // Retry without user-supplied arguments in case they were invalid.
        qWarning("libVLC refused these options, starting without them: %s", qPrintable(args.join(' ')));
        m_vlc = libvlc_new(0, nullptr);
    }
    if (!m_vlc) {
        const char *err = libvlc_errmsg();
        m_error = err ? QString::fromUtf8(err) : tr("libVLC could not be initialised. Are VLC's plugins installed?");
        return;
    }
    libvlc_set_user_agent(m_vlc, "Konos", "Konos/" KONOS_VERSION);
    libvlc_set_app_id(m_vlc, "konos", KONOS_VERSION, "konos");
    libvlc_log_set(m_vlc, vlcLog, this);

    // Modules report problems such as "needs a library for AACS decoding" as
    // dialogs; surface the errors. Other dialog kinds keep VLC's defaults.
    static const libvlc_dialog_cbs dialogs = {
        [](void *data, const char *title, const char *text) {
            auto *self = static_cast<Player *>(data);
            const quint64 gen = self->m_eventGen.load(std::memory_order_acquire);
            const QString message = QString::fromUtf8(text ? text : title ? title : "");
            QMetaObject::invokeMethod(self, [self, gen, message] {
                if (self->m_eventGen.load(std::memory_order_acquire) != gen)
                    return;
                emit self->errorOccurred(message);
            }, Qt::QueuedConnection);
        },
        nullptr, // login
        nullptr, // question
        nullptr, // progress
        nullptr, // cancel
        nullptr, // update progress
    };
    libvlc_dialog_set_callbacks(m_vlc, &dialogs, this);

    m_mp = libvlc_media_player_new(m_vlc);
    if (!m_mp) {
        m_error = tr("Could not create the media player.");
        return;
    }
    libvlc_video_set_callbacks(m_mp, vmemLock, vmemUnlock, vmemDisplay, this);
    libvlc_video_set_format_callbacks(m_mp, vmemSetup, vmemCleanup);
    libvlc_video_set_key_input(m_mp, false);
    libvlc_video_set_mouse_input(m_mp, false);
    attachEvents();

    libvlc_audio_set_volume(m_mp, m_volume);
    libvlc_audio_set_mute(m_mp, m_muted);
    libvlc_media_player_set_rate(m_mp, m_rate);
    m_eqSynced = false;
    applyAll();
}

void Player::destroyInstance()
{
    m_restartTimer.stop();
    m_overlayCheckTimer.stop();
    m_eventGen.fetch_add(1, std::memory_order_release);
    if (m_renderer) { // it belongs to this instance
        libvlc_renderer_item_release(m_renderer);
        m_renderer = nullptr;
        m_rendererName.clear();
    }
    if (m_mp) {
        libvlc_media_player_stop(m_mp);
        libvlc_media_player_release(m_mp);
        m_mp = nullptr;
    }
    m_eventGen.fetch_add(1, std::memory_order_release);
    setVmemMedia(nullptr);
    if (m_media) {
        detachMediaEvents(m_media);
        libvlc_media_parse_stop(m_media);
        libvlc_media_release(m_media);
        m_media = nullptr;
    }
    if (m_vlc) {
        libvlc_dialog_set_callbacks(m_vlc, nullptr, nullptr);
        libvlc_log_unset(m_vlc);
        libvlc_release(m_vlc);
        m_vlc = nullptr;
    }
}

void Player::reinitialize()
{
    const QString location = m_location;
    const bool wasActive = m_state == Playing || m_state == Opening || m_state == Buffering || m_state == Paused;
    const bool disc = isDisc();
    const bool videoDisc = disc && !location.startsWith(QLatin1String("cdda://"));
    const qint64 at = videoDisc ? 0 : time();
    const bool paused = m_state == Paused;
    const bool hasLiveTracks = !m_deferredPlay && m_state != Opening && m_state != Idle;
    const int savedAudio = hasLiveTracks ? audioTrack() : m_pendingAudioTrack;
    const int savedSub = hasLiveTracks ? subtitleTrack() : m_pendingSubTrack;
    const int savedTitle = (disc && !m_inMenu && hasLiveTracks) ? currentTitle() : m_pendingTitle;
    const int savedChapter = (disc && !m_inMenu && hasLiveTracks) ? currentChapter() : m_pendingChapter;
    destroyInstance();
    createInstance();
    if (wasActive && !location.isEmpty()) {
        if (!m_mp) {
            setState(Error);
            return;
        }
        m_pendingAudioTrack = savedAudio;
        m_pendingSubTrack = savedSub;
        m_pendingTitle = savedTitle;
        m_pendingChapter = savedChapter;
        open(location, at, paused);
    }
}

void Player::attachEvents()
{
    libvlc_event_manager_t *em = libvlc_media_player_event_manager(m_mp);
    const libvlc_event_type_t events[] = {
        libvlc_MediaPlayerOpening,     libvlc_MediaPlayerBuffering,  libvlc_MediaPlayerPlaying,
        libvlc_MediaPlayerPaused,      libvlc_MediaPlayerStopped,    libvlc_MediaPlayerEndReached,
        libvlc_MediaPlayerEncounteredError, libvlc_MediaPlayerTimeChanged, libvlc_MediaPlayerLengthChanged,
        libvlc_MediaPlayerVout,        libvlc_MediaPlayerESAdded,    libvlc_MediaPlayerESDeleted,
        libvlc_MediaPlayerESSelected,  libvlc_MediaPlayerTitleChanged, libvlc_MediaPlayerChapterChanged,
    };
    for (auto e : events)
        libvlc_event_attach(em, e, handleEvent, this);
}

void Player::attachMediaEvents(libvlc_media_t *media)
{
    libvlc_event_manager_t *em = libvlc_media_event_manager(media);
    libvlc_event_attach(em, libvlc_MediaMetaChanged, handleEvent, this);
    libvlc_event_attach(em, libvlc_MediaParsedChanged, handleEvent, this);
}

void Player::detachMediaEvents(libvlc_media_t *media)
{
    if (!media)
        return;
    libvlc_event_manager_t *em = libvlc_media_event_manager(media);
    libvlc_event_detach(em, libvlc_MediaMetaChanged, handleEvent, this);
    libvlc_event_detach(em, libvlc_MediaParsedChanged, handleEvent, this);
}

void Player::setVmemMedia(libvlc_media_t *media)
{
    libvlc_media_t *old = nullptr;
    if (media)
        libvlc_media_retain(media);
    {
        QMutexLocker lock(&m_vmemMediaMutex);
        old = m_vmemMedia;
        m_vmemMedia = media;
    }
    if (old)
        libvlc_media_release(old);
}

// Called on libVLC threads. Never call back into libVLC here; hop to the GUI thread.
void Player::handleEvent(const libvlc_event_t *event, void *opaque)
{
    auto *self = static_cast<Player *>(opaque);
    const int type = event->type;
    const quint64 gen = self->m_eventGen.load(std::memory_order_acquire);
    switch (type) {
    case libvlc_MediaPlayerTimeChanged: {
        const qint64 t = event->u.media_player_time_changed.new_time;
        QMetaObject::invokeMethod(self, [self, gen, t] {
            if (gen != self->m_eventGen.load(std::memory_order_acquire))
                return;
            self->m_lastTime = t;
            emit self->timeChanged(t);
        }, Qt::QueuedConnection);
        return;
    }
    case libvlc_MediaPlayerLengthChanged: {
        const qint64 l = event->u.media_player_length_changed.new_length;
        QMetaObject::invokeMethod(self, [self, gen, l] {
            if (gen != self->m_eventGen.load(std::memory_order_acquire))
                return;
            self->m_length = l;
            emit self->lengthChanged(l);
        }, Qt::QueuedConnection);
        return;
    }
    case libvlc_MediaPlayerBuffering:
        return; // too chatty; Playing/Paused cover the useful transitions
    case libvlc_MediaPlayerESSelected:
        // Remembered for vmemSetup, which must not call back into the player
        // (libvlc_video_get_track waits on the lock that stop() holds).
        if (event->u.media_player_es_changed.i_type == libvlc_track_video)
            self->m_videoEs.store(event->u.media_player_es_changed.i_id);
        break;
    case libvlc_MediaPlayerEncounteredError: {
        // libvlc_errmsg() is thread-local: capture it on the libVLC callback thread.
        const char *rawErr = libvlc_errmsg();
        const QString errMsg = rawErr ? QString::fromUtf8(rawErr) : QString();
        QMetaObject::invokeMethod(self, [self, gen, errMsg] {
            if (gen != self->m_eventGen.load(std::memory_order_acquire))
                return;
            self->setInMenu(false);
            self->setState(Error);
            emit self->errorOccurred(errMsg.isEmpty() ? tr("Couldn't open “%1”.").arg(self->title()) : errMsg);
        }, Qt::QueuedConnection);
        return;
    }
    default:
        break;
    }

    QMetaObject::invokeMethod(self, [self, gen, type] {
        if (gen != self->m_eventGen.load(std::memory_order_acquire))
            return;
        switch (type) {
        case libvlc_MediaPlayerOpening:
            self->setState(Opening);
            break;
        case libvlc_MediaPlayerPlaying:
            self->setState(Playing);
            self->restoreSessionState();
            break;
        case libvlc_MediaPlayerPaused:
            self->setState(Paused);
            break;
        case libvlc_MediaPlayerStopped:
            self->setInMenu(false);
            // libVLC emits Stopped immediately after EndReached during normal EOF teardown;
            // keep Ended so MainWindow::onEndReached() advances to the next track.
            // Explicit Player::stop() sets Stopped directly.
            if (self->m_state != Ended)
                self->setState(Stopped);
            break;
        case libvlc_MediaPlayerEndReached:
            self->setInMenu(false);
            self->setState(Ended);
            emit self->endReached();
            break;
        case libvlc_MediaPlayerVout: {
            // The video output now exists; push effect settings onto it and sync SAR.
            self->applyAll();
            self->refreshDisplaySize();
            if (self->m_visualActive && self->hasVideo()) {
                self->m_visualActive = false;
                emit self->visualizerChanged();
            }
            emit self->videoSizeChanged(self->videoSize());
            emit self->tracksChanged();
            break;
        }
        case libvlc_MediaPlayerTitleChanged: {
            if (!self->m_mp)
                break;
            // DVD menus are their own "title" flagged as a menu.
            libvlc_title_description_t **titles = nullptr;
            const int n = libvlc_media_player_get_full_title_descriptions(self->m_mp, &titles);
            const int cur = libvlc_media_player_get_title(self->m_mp);
            const bool menu = cur >= 0 && cur < n && (titles[cur]->i_flags & libvlc_title_menu);
            if (n > 0)
                libvlc_title_descriptions_release(titles, unsigned(n));
            self->setInMenu(menu);
            self->refreshDisplaySize();
            emit self->chaptersChanged();
            break;
        }
        case libvlc_MediaPlayerChapterChanged:
            emit self->chaptersChanged();
            break;
        case libvlc_MediaPlayerESAdded:
        case libvlc_MediaPlayerESDeleted:
        case libvlc_MediaPlayerESSelected:
            self->checkOverlayDecoding();
            if (type == libvlc_MediaPlayerESSelected)
                self->refreshDisplaySize();
            emit self->tracksChanged();
            break;
        case libvlc_MediaMetaChanged:
        case libvlc_MediaParsedChanged:
            self->readMeta();
            break;
        }
    }, Qt::QueuedConnection);
}

void Player::setState(State state)
{
    if (state == m_state)
        return;
    m_state = state;
    emit stateChanged(state);
}

void Player::setInMenu(bool inMenu)
{
    if (inMenu == m_inMenu)
        return;
    m_inMenu = inMenu;
    emit discMenuChanged(inMenu);
}

void Player::refreshDisplaySize()
{
    if (!m_mp || !m_media)
        return;
    libvlc_media_track_t **tracks = nullptr;
    const unsigned n = libvlc_media_tracks_get(m_media, &tracks);
    if (!n)
        return;
    const int current = libvlc_video_get_track(m_mp);
    const libvlc_media_track_t *chosen = nullptr;
    for (unsigned i = 0; i < n; ++i) {
        const libvlc_media_track_t *t = tracks[i];
        if (t->i_type != libvlc_track_video || !t->video->i_width || !t->video->i_height)
            continue;
        if (!chosen)
            chosen = t;
        if (current >= 0 && t->i_id == current) {
            chosen = t;
            break;
        }
    }
    unsigned dw = 0, dh = 0;
    if (chosen) {
        dw = chosen->video->i_width;
        dh = chosen->video->i_height;
        if (chosen->video->i_sar_num && chosen->video->i_sar_den && chosen->video->i_sar_num != chosen->video->i_sar_den)
            dw = unsigned(double(dw) * chosen->video->i_sar_num / chosen->video->i_sar_den + 0.5);
        if (chosen->video->i_orientation >= libvlc_video_orient_left_top)
            std::swap(dw, dh);
    }
    libvlc_media_tracks_release(tracks, n);
    if (!dw || !dh)
        return;
    bool changed = false;
    {
        QMutexLocker lock(&m_frameMutex);
        if (m_width > 0 && m_height > 0 && (m_displayWidth != dw || m_displayHeight != dh)) {
            m_displayWidth = dw;
            m_displayHeight = dh;
            changed = true;
        }
    }
    if (changed) {
        emit videoSizeChanged(QSize(int(dw), int(dh)));
        emit frameReady();
    }
}

void Player::readMeta()
{
    if (!m_media)
        return;
    auto meta = [this](libvlc_meta_t m) {
        char *v = libvlc_media_get_meta(m_media, m);
        QString s = v ? QString::fromUtf8(v) : QString();
        libvlc_free(v);
        return s;
    };
    const QString nextTitle = meta(libvlc_meta_Title);
    const QString nextArtist = meta(libvlc_meta_Artist);
    const QString nextAlbum = meta(libvlc_meta_Album);
    const QString art = meta(libvlc_meta_ArtworkURL);
    const QString nextArtwork = art.startsWith("file://") ? QUrl(art).toLocalFile() : QString();
    const bool changed = nextTitle != m_title || nextArtist != m_artist || nextAlbum != m_album ||
                         nextArtwork != m_artwork;
    m_title = nextTitle;
    m_artist = nextArtist;
    m_album = nextAlbum;
    m_artwork = nextArtwork;
    if (m_length <= 0) {
        const qint64 dur = libvlc_media_get_duration(m_media);
        if (dur > 0) {
            m_length = dur;
            emit lengthChanged(m_length);
        }
    }
    if (changed)
        emit metaChanged();
}

QString Player::title() const
{
    // libVLC falls back to the file name for Title; prefer it if it looks real.
    if (Disc::isDiscLocation(m_location)) {
        // libVLC names a disc after its device node ("sr0"); use the volume label.
        const QString node = QUrl(m_location).path().section('/', -1);
        return m_title.isEmpty() || m_title == node || m_title.startsWith(node + "#") ? Disc::displayName(m_location)
                                                                                     : m_title;
    }
    if (!m_title.isEmpty())
        return m_title;
    if (m_location.isEmpty())
        return {};
    const QUrl url(m_location);
    if (url.isValid() && !url.scheme().isEmpty() && url.scheme() != "file")
        return m_location;
    return QFileInfo(url.isLocalFile() ? url.toLocalFile() : m_location).fileName();
}

bool Player::hasVideo() const
{
    QMutexLocker lock(&m_frameMutex);
    return m_width > 0 && m_height > 0;
}

// ---------------------------------------------------------------------------
// Transport

bool Player::isHwDecoding() const
{
    if (m_useNativeDisc && m_nativeDisc)
        return m_nativeDisc->isHwDecoding();
    if (m_useNativeVideo && m_nativeVideo)
        return m_nativeVideo->isHwDecoding();
    return m_hwDecode;
}

void Player::setAllow10Bit(bool allow)
{
    m_allow10Bit.store(allow, std::memory_order_relaxed);
    if (m_nativeVideo)
        m_nativeVideo->setAllow10Bit(allow);
    if (m_nativeDisc)
        m_nativeDisc->setAllow10Bit(allow);
}

bool Player::canUseNativeAudio(const QString &location) const
{
    if (location.isEmpty() || m_recording || m_renderer)
        return false;
    if (Disc::isDiscLocation(location))
        return false;
    const QUrl url(location);
    const bool isUrl = url.isValid() && url.scheme().size() > 1;
    if (isUrl && !url.isLocalFile()) {
        const QString scheme = url.scheme().toLower();
        return (scheme == QLatin1String("http") || scheme == QLatin1String("https")) &&
               Library::isAudioFile(url.path());
    }
    const QString localPath = (isUrl && url.isLocalFile()) ? url.toLocalFile() : location;
    return Library::isAudioFile(localPath) && QFileInfo::exists(localPath);
}

bool Player::canUseNativeVideo(const QString &location) const
{
    if (location.isEmpty() || m_renderer || m_forceSoftware)
        return false;
    if (Disc::isDiscLocation(location) || m_mediaOptions.contains(location))
        return false;
    // External audio dubs stay on libVLC until Phase 5 cleanup; external subtitles work natively.
    for (const QString &s : m_slaves) {
        if (s.startsWith(QLatin1String("audio:")))
            return false;
    }
    const QUrl url(location);
    const bool isUrl = url.isValid() && url.scheme().size() > 1;
    if (isUrl && !url.isLocalFile()) {
        const QString scheme = url.scheme().toLower();
        return scheme == QLatin1String("http") || scheme == QLatin1String("https") ||
               scheme == QLatin1String("rtsp") || scheme == QLatin1String("rtsps") ||
               scheme == QLatin1String("rtp") || scheme == QLatin1String("udp") ||
               scheme == QLatin1String("mms") || scheme == QLatin1String("mmsh");
    }
    const QString localPath = (isUrl && url.isLocalFile()) ? url.toLocalFile() : location;
    if (!QFileInfo::exists(localPath))
        return false;
    return Library::isVideoFile(localPath) || (m_recording && Library::isAudioFile(localPath));
}

bool Player::canUseNativeDisc(const QString &location) const
{
    if (location.isEmpty() || m_renderer || m_recording)
        return false;
    return NativeDiscPlayer::canHandle(location);
}

void Player::discoverNativeExternalSubs(const QString &location)
{
    const int fuzzy = qBound(0, prefs().integer("subs/fuzzy"), 4);
    if (fuzzy == 0)
        return;
    const QUrl url(location);
    const bool isUrl = url.isValid() && url.scheme().size() > 1;
    if (isUrl && !url.isLocalFile())
        return;
    const QString localPath = (isUrl && url.isLocalFile()) ? url.toLocalFile() : location;
    const QFileInfo fi(localPath);
    if (!fi.exists())
        return;
    const QString base = fi.completeBaseName();
    if (base.isEmpty())
        return;
    static const QStringList kSubExts = {QStringLiteral("*.srt"), QStringLiteral("*.vtt"), QStringLiteral("*.ass"),
                                         QStringLiteral("*.ssa"), QStringLiteral("*.sub")};
    const QDir dir = fi.absoluteDir();
    for (const QFileInfo &sub : dir.entryInfoList(kSubExts, QDir::Files | QDir::Readable, QDir::Name)) {
        const QString subBase = sub.completeBaseName();
        const bool match = (fuzzy >= 4) || subBase.compare(base, Qt::CaseInsensitive) == 0 ||
                           subBase.startsWith(base + QLatin1Char('.'), Qt::CaseInsensitive) ||
                           subBase.startsWith(base + QLatin1Char('_'), Qt::CaseInsensitive) ||
                           subBase.startsWith(base + QLatin1Char('-'), Qt::CaseInsensitive);
        if (match && !m_nativeExternalSubs.contains(sub.absoluteFilePath()))
            m_nativeExternalSubs.append(sub.absoluteFilePath());
    }
}

void Player::setPcmTap(PipeWireOut::PcmTap tap)
{
    if (m_nativeAudio)
        m_nativeAudio->setPcmTap(tap);
    if (m_nativeVideo)
        m_nativeVideo->setPcmTap(tap);
    if (m_nativeDisc)
        m_nativeDisc->setPcmTap(std::move(tap));
}

void Player::open(const QString &location, qint64 startMs, bool startPaused)
{
    if (!m_mp)
        return;

    const bool newItem = location != m_location;
    if (newItem) {
        m_slaves.clear();
        m_nativeExternalSubs.clear();
        m_subDelay = 0;
        m_subSpeed = 1.0f;
        m_subDuration = 0.0f;
        m_audioDelay = 0;
        m_pendingAudioTrack = m_pendingSubTrack = -2;
        m_pendingTitle = m_pendingChapter = -1;
        m_forceSoftware = false;
    }

    if (canUseNativeDisc(location)) {
        m_restartTimer.stop();
        m_overlayCheckTimer.stop();
        if (m_useNativeAudio) {
            m_useNativeAudio = false;
            m_nativeAudio->stop();
        } else if (m_useNativeVideo) {
            m_useNativeVideo = false;
            m_nativeVideo->stop();
        } else if (!m_useNativeDisc) {
            m_eventGen.fetch_add(1, std::memory_order_release);
            libvlc_media_player_stop(m_mp);
            m_eventGen.fetch_add(1, std::memory_order_release);
        }
        m_useNativeDisc = true;
        clearVideoFrame();
        m_deferredPlay = false;
        m_sessionRestored = false;
        m_nativeSubTrack = -1;
        m_nativeOverlaySubTrack = -1;
        m_nativeSubKey.clear();
        m_location = location;
        m_title.clear();
        m_artist.clear();
        m_album.clear();
        m_artwork.clear();
        m_length = 0;
        m_lastTime = startMs;
        setInMenu(false);

        const bool isCdda = location.startsWith(QLatin1String("cdda://"));
        const bool prevVisualActive = m_visualActive;
        m_visualActive = isCdda && !m_visualizer.isEmpty();
        m_nativeDisc->setVolume(m_volume);
        m_nativeDisc->setMuted(m_muted);
        m_nativeDisc->setRate(m_rate);
        m_nativeDisc->setAudioDelay(m_audioDelay);
        m_nativeDisc->setDeinterlace(m_deinterlace);
        m_nativeDisc->setAllow10Bit(m_allow10Bit.load(std::memory_order_relaxed));
        emit mediaChanged();
        if (prevVisualActive != m_visualActive)
            emit visualizerChanged();
        m_nativeDisc->open(location, isCdda ? startMs : 0, startPaused);
        return;
    }

    if (canUseNativeAudio(location)) {
        m_restartTimer.stop();
        m_overlayCheckTimer.stop();
        if (m_useNativeDisc) {
            m_useNativeDisc = false;
            m_nativeDisc->stop();
            clearVideoFrame();
        } else if (m_useNativeVideo) {
            m_useNativeVideo = false;
            m_nativeVideo->stop();
            clearVideoFrame();
        } else if (!m_useNativeAudio) {
            m_eventGen.fetch_add(1, std::memory_order_release);
            libvlc_media_player_stop(m_mp);
            m_eventGen.fetch_add(1, std::memory_order_release);
            clearVideoFrame();
        }
        m_useNativeAudio = true;
        m_deferredPlay = false;
        m_sessionRestored = false;
        m_nativeSubTrack = -1;
        m_nativeOverlaySubTrack = -1;
        m_nativeSubKey.clear();
        m_location = location;
        m_title.clear();
        m_artist.clear();
        m_album.clear();
        m_artwork.clear();
        m_length = 0;
        m_lastTime = startMs;
        setInMenu(false);

        const bool prevVisualActive = m_visualActive;
        m_visualActive = !m_visualizer.isEmpty();
        m_nativeAudio->setVolume(m_volume);
        m_nativeAudio->setMuted(m_muted);
        m_nativeAudio->setRate(m_rate);
        emit mediaChanged();
        if (prevVisualActive != m_visualActive)
            emit visualizerChanged();
        m_nativeAudio->open(location, startMs, startPaused);
        return;
    }

    if (canUseNativeVideo(location)) {
        m_restartTimer.stop();
        m_overlayCheckTimer.stop();
        if (m_useNativeDisc) {
            m_useNativeDisc = false;
            m_nativeDisc->stop();
        } else if (m_useNativeAudio) {
            m_useNativeAudio = false;
            m_nativeAudio->stop();
        } else if (!m_useNativeVideo) {
            m_eventGen.fetch_add(1, std::memory_order_release);
            libvlc_media_player_stop(m_mp);
            m_eventGen.fetch_add(1, std::memory_order_release);
        }
        m_useNativeVideo = true;
        clearVideoFrame();
        if (newItem)
            discoverNativeExternalSubs(location);
        m_deferredPlay = false;
        m_sessionRestored = false;
        m_nativeSubTrack = -1;
        m_nativeOverlaySubTrack = -1;
        m_nativeSubKey.clear();
        m_location = location;
        m_title.clear();
        m_artist.clear();
        m_album.clear();
        m_artwork.clear();
        m_length = 0;
        m_lastTime = startMs;
        setInMenu(false);

        const bool prevVisualActive = m_visualActive;
        m_visualActive = false;
        m_nativeVideo->setVolume(m_volume);
        m_nativeVideo->setMuted(m_muted);
        m_nativeVideo->setRate(m_rate);
        m_nativeVideo->setAudioDelay(m_audioDelay);
        m_nativeVideo->setDeinterlace(m_deinterlace);
        m_nativeVideo->setAllow10Bit(m_allow10Bit.load(std::memory_order_relaxed));
        if (m_recording) {
            const QString recDir = prefs().string("record/dir");
            QDir().mkpath(recDir);
            m_recordPath = recDir + QLatin1Char('/') + QFileInfo(title()).completeBaseName() + QLatin1Char(' ') +
                           QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd hh.mm.ss")) +
                           QStringLiteral(".ts");
            m_nativeVideo->setRecording(true, m_recordPath);
        } else {
            m_nativeVideo->setRecording(false);
        }
        emit mediaChanged();
        if (prevVisualActive != m_visualActive)
            emit visualizerChanged();
        m_nativeVideo->open(location, startMs, startPaused);
        return;
    }

    if (m_useNativeDisc) {
        m_useNativeDisc = false;
        m_nativeDisc->stop();
        clearVideoFrame();
    }
    if (m_useNativeAudio) {
        m_useNativeAudio = false;
        m_nativeAudio->stop();
    }
    if (m_useNativeVideo) {
        m_useNativeVideo = false;
        m_nativeVideo->stop();
        clearVideoFrame();
    }

    QString mrl = location;
    int cdTrack = 0;
    if (location.startsWith("cdda://") && location.contains('#')) {
        cdTrack = location.section('#', -1).toInt();
        mrl = location.section('#', 0, 0);
    }

    const QUrl url(location);
    const bool isUrl = url.isValid() && url.scheme().size() > 1;
    libvlc_media_t *nextMedia = nullptr;
    if (Disc::isDiscLocation(location))
        nextMedia = libvlc_media_new_location(m_vlc, mrl.toUtf8().constData());
    else if (isUrl && url.isLocalFile())
        nextMedia = libvlc_media_new_path(m_vlc, url.toLocalFile().toUtf8().constData());
    else if (isUrl)
        nextMedia = libvlc_media_new_location(m_vlc, location.toUtf8().constData());
    else
        nextMedia = libvlc_media_new_path(m_vlc, location.toUtf8().constData());
    if (!nextMedia) {
        emit errorOccurred(tr("Could not open “%1”.").arg(location));
        return;
    }

    m_restartTimer.stop();
    m_overlayCheckTimer.stop();
    if (startPaused)
        libvlc_media_player_stop(m_mp);
    m_eventGen.fetch_add(1, std::memory_order_release);
    m_videoEs.store(-1);
    m_deferredPlay = false;
    m_sessionRestored = false;
    m_nativeSubTrack = -1;
    m_nativeOverlaySubTrack = -1;
    m_nativeSubKey.clear();
    m_location = location;
    m_title.clear();
    m_artist.clear();
    m_album.clear();
    m_artwork.clear();
    m_length = 0;
    m_lastTime = startMs;
    setInMenu(false);

    if (m_media) {
        detachMediaEvents(m_media);
        libvlc_media_parse_stop(m_media);
        libvlc_media_release(m_media);
    }
    m_media = nextMedia;
    for (const QString &o : m_mediaOptions.value(location))
        libvlc_media_add_option(m_media, o.toUtf8().constData());

    // With memory output, VLC's automatic choice ("any") ends up refusing VA-API;
    // naming the DRM variant decodes on the GPU and copies frames back. Where
    // VA-API is missing it falls back to software decoding on its own.
    // VLC 3 can't blend subtitles or DVD menu highlights onto VA-API frames
    // in memory output mode, so discs and media with active subtitles decode
    // in software. Video color adjustments run in Konos's OpenGL shader and
    // keep hardware decoding active.
    m_hwDecode = prefs().flag("video/hw") && !Disc::isDiscLocation(location) && !m_forceSoftware;
    libvlc_media_add_option(m_media, m_hwDecode ? ":avcodec-hw=vaapi_drm" : ":avcodec-hw=none");
    if (cdTrack > 0)
        libvlc_media_add_option(m_media, QString(":cdda-track=%1").arg(cdTrack).toUtf8().constData());
    // Never pass :start-time to optical video discs (dvdnav/bluray): VLC pushes an
    // INPUT_CONTROL_SET_TIME seek during VM/menu boot, which breaks disc nav.
    // Audio CDs (cdda://) have no disc VM and need :start-time to resume.
    const bool isCdda = location.startsWith(QLatin1String("cdda://"));
    const bool videoDisc = Disc::isDiscLocation(location) && !isCdda;
    if (startMs > 0 && !videoDisc)
        libvlc_media_add_option(m_media,
                                QString(":start-time=%1").arg(startMs / 1000.0, 0, 'f', 3).toUtf8().constData());
    // Adaptive streams (YouTube-style, DASH/HLS): the quality to pick.
    if (const int res = prefs().integer("video/streamResolution"); res > 0 && isUrl && !url.isLocalFile())
        libvlc_media_add_option(m_media, QString(":preferred-resolution=%1").arg(res).toUtf8().constData());
    const bool prevVisualActive = m_visualActive;
    for (const QString &slave : m_slaves) // "audio:" marks extra audio tracks
        if (slave.startsWith("audio:"))
            libvlc_media_slaves_add(m_media, libvlc_media_slave_type_audio, 4, slave.mid(6).toUtf8().constData());
        else
            libvlc_media_slaves_add(m_media, libvlc_media_slave_type_subtitle, 4, slave.toUtf8().constData());

    if (m_recording) {
        QDir().mkpath(prefs().string("record/dir"));
        m_recordPath = prefs().string("record/dir") + "/" +
                       QFileInfo(title()).completeBaseName() + " " +
                       QDateTime::currentDateTime().toString("yyyy-MM-dd hh.mm.ss") + ".ts";
        QString escaped = m_recordPath;
        escaped.replace('\\', "\\\\").replace('\'', "\\'").replace('}', "\\}");
        const QString sout = QString(":sout=#duplicate{dst=display,dst=std{access=file,mux=ts,dst='%1'}}")
                                 .arg(escaped);
        libvlc_media_add_option(m_media, sout.toUtf8().constData());
        libvlc_media_add_option(m_media, ":sout-keep");
    }

    setVmemMedia(m_media);
    libvlc_media_player_set_media(m_mp, m_media);
    // Evaluate after set_media() tears down any previous video output (vmemCleanup)
    // so switching from video -> extensionless radio stream sees hasVideo() == false.
    m_visualActive = !m_visualizer.isEmpty() && isAudioOnlyMedia(location);
    // Bump eventGen AFTER set_media() joins any previous input thread so stale
    // EndReached/TimeChanged/ESSelected events from the dying media are dropped.
    m_eventGen.fetch_add(1, std::memory_order_release);
    m_videoEs.store(-1);
    attachMediaEvents(m_media);
    applyAll();
    // Optical video discs get their display name from udev and their tracks from
    // playback itself; skip libVLC's concurrent preparser to avoid probing /dev/sr* twice.
    if (!videoDisc)
        libvlc_media_parse_with_options(m_media,
                                        libvlc_media_parse_flag_t(libvlc_media_parse_local | libvlc_media_fetch_local),
                                        5000);
    if (const QString dev = prefs().string("audio/device"); !dev.isEmpty())
        libvlc_audio_output_device_set(m_mp, nullptr, dev.toUtf8().constData());
    if (prevVisualActive != m_visualActive)
        emit visualizerChanged();
    if (startPaused) {
        // Defer libvlc_media_player_play() until the user actually resumes:
        // calling play() and pausing asynchronously lets audible audio leak out
        // on startup before libVLC processes the pause request.
        m_deferredPlay = true;
        m_lastTime = qMax<qint64>(0, startMs);
        setState(Paused);
        emit mediaChanged();
        readMeta();
        emit timeChanged(m_lastTime);
        return;
    }
    if (libvlc_media_player_play(m_mp) != 0) {
        const char *err = libvlc_errmsg();
        m_error = err ? QString::fromUtf8(err) : tr("Could not open “%1”.").arg(location);
        setState(Error);
        emit mediaChanged();
        emit errorOccurred(m_error);
        return;
    }
    libvlc_media_player_set_rate(m_mp, m_rate);
    emit mediaChanged();
    readMeta();
}

void Player::restoreSessionState()
{
    if (!m_mp || m_sessionRestored)
        return;
    m_sessionRestored = true;
    libvlc_audio_set_volume(m_mp, m_volume);
    libvlc_audio_set_mute(m_mp, m_muted);
    libvlc_media_player_set_rate(m_mp, m_rate);
    if (m_audioDelay)
        libvlc_audio_set_delay(m_mp, m_audioDelay * 1000);
    if (m_subDelay)
        libvlc_video_set_spu_delay(m_mp, m_subDelay * 1000);
    if (std::abs(m_subSpeed - 1.0f) > 0.001f)
        setSubtitleSpeed(m_subSpeed);
    if (m_pendingTitle >= 0) {
        libvlc_media_player_set_title(m_mp, m_pendingTitle);
        m_pendingTitle = -1;
    }
    if (m_pendingChapter >= 0) {
        libvlc_media_player_set_chapter(m_mp, m_pendingChapter);
        m_pendingChapter = -1;
    }
    if (m_pendingAudioTrack != -2) {
        libvlc_audio_set_track(m_mp, m_pendingAudioTrack);
        m_pendingAudioTrack = -2;
    }
    if (m_pendingSubTrack != -2) {
        const int sub = m_pendingSubTrack;
        m_pendingSubTrack = -2;
        setSubtitleTrack(sub);
    }
    applyAll();
}

// GPU frames in memory-output mode can't have VLC-blended subtitles/menu
// highlights. Text subtitles render natively in VideoWidget to keep VA-API on;
// bitmap tracks and styled ASS tracks fall back to software decoding.
bool Player::needsSoftwareDecoding() const
{
    return m_mp && libvlc_video_get_spu(m_mp) >= 0;
}

bool Player::tryActivateNativeSubtitle(int id)
{
    if (id < 0 || m_location.isEmpty() || Disc::isDiscLocation(m_location))
        return false;
    if (!m_useNativeVideo && (!m_mp || !m_hwDecode))
        return false;

    const auto subs = subtitleTrackList();
    int embeddedIndex = 0;
    const SubtitleTrack *chosen = nullptr;
    for (const SubtitleTrack &t : subs) {
        if (t.id == id) {
            chosen = &t;
            break;
        }
        if (!t.external)
            ++embeddedIndex;
    }
    if (!chosen)
        return false;

    // Bitmap subtitle tracks (Blu-ray PGS, DVD VobSub, DVB, etc.) and styled ASS/SSA
    // tracks run natively via NativeSubtitleRenderer (libass + RGBA overlay) on the
    // native video engine while keeping VA-API hardware decoding active.
    bool isBitmap = false;
    bool isStyledAss = chosen->external && (chosen->file.endsWith(".ass", Qt::CaseInsensitive) ||
                                            chosen->file.endsWith(".ssa", Qt::CaseInsensitive));
    if (m_useNativeVideo && !chosen->external) {
        for (const NativeVideoPlayer::StreamTrack &st : m_nativeVideo->tracks()) {
            if (st.type == 2 && st.id == id) {
                isBitmap = st.isBitmapSubtitle;
                if (st.codec == QLatin1String("ASS") || st.codec == QLatin1String("SSA"))
                    isStyledAss = true;
                embeddedIndex = st.subtitleIndex >= 0 ? st.subtitleIndex : embeddedIndex;
                break;
            }
        }
    } else if (!m_useNativeVideo) {
        for (const TrackInfo &ti : trackInfo()) {
            if (ti.id != id)
                continue;
            char cc[5] = {};
            memcpy(cc, &ti.fourcc, 4);
            const QByteArray fourcc(cc, 4);
            if (fourcc == "bdpg" || fourcc == "spu " || fourcc == "dvbs" || fourcc == "xsub" || fourcc == "ogt " ||
                fourcc == "cvd ")
                return false;
            if (fourcc == "ssa ")
                isStyledAss = true;
            break;
        }
    }

    if (m_useNativeVideo && (isBitmap || (isStyledAss && fx().data().subEmbeddedStyle && NativeSubtitleRenderer::hasLibass()))) {
        m_nativeSubTrack = -1;
        m_nativeSubKey.clear();
        if (chosen->external) {
            if (!m_nativeVideo->loadExternalAssSubtitle(chosen->file))
                return false;
        } else {
            m_nativeVideo->setSubtitleTrack(id);
        }
        m_nativeOverlaySubTrack = id;
        emit frameReady();
        return true;
    }

    if (isBitmap || (isStyledAss && fx().data().subEmbeddedStyle))
        return false;

    const QString key = chosen->external ? chosen->file : SubtitleCues::embeddedKey(m_location, embeddedIndex);
    if (key.isEmpty())
        return false;
    const auto st = SubtitleCues::instance().state(key);
    if (st == SubtitleCues::Failed)
        return false;

    if (m_useNativeVideo) {
        m_nativeOverlaySubTrack = -1;
        m_nativeVideo->clearSubtitleOverlay();
    }
    m_nativeSubTrack = id;
    m_nativeSubKey = key;
    if (!m_useNativeVideo && m_mp)
        libvlc_video_set_spu(m_mp, -1); // prevent VLC from disabling VA-API or drawing duplicates
    emit frameReady();
    return true;
}

void Player::checkOverlayDecoding()
{
    if (!m_hwDecode || m_forceSoftware || !m_mp || !needsSoftwareDecoding())
        return;
    const int spu = libvlc_video_get_spu(m_mp);
    if (spu >= 0 && tryActivateNativeSubtitle(spu)) {
        emit tracksChanged();
        return;
    }
    // Reopen in place with software decoding (bitmap subs or styled ASS).
    m_forceSoftware = true;
    m_restartTimer.start(0);
}

QString Player::subtitleTextAt(const QList<SubtitleCue> &cues, qint64 timeMs, qint64 delayMs, float durationFactor)
{
    if (cues.isEmpty())
        return {};
    const qint64 t = timeMs - delayMs;
    auto it = std::upper_bound(cues.cbegin(), cues.cend(), t,
                               [](qint64 val, const SubtitleCue &c) { return val < c.start; });
    QStringList active;
    int checked = 0;
    while (it != cues.cbegin() && checked < 64) {
        --it;
        ++checked;
        const qint64 end = durationFactor > 0.0f ? it->start + qint64(double(it->end - it->start) * durationFactor)
                                                 : it->end;
        if (t >= it->start && t < end && !it->text.isEmpty())
            active.prepend(it->text);
        else if (t - it->start > 120000)
            break;
    }
    return active.join(QChar('\n'));
}

QString Player::activeSubtitleText(qint64 timeMs) const
{
    if (m_nativeSubTrack < 0 || m_nativeSubKey.isEmpty())
        return {};
    const qint64 scaled = (m_subSpeed > 0.0f && std::abs(m_subSpeed - 1.0f) > 0.001f)
                              ? qint64(double(timeMs) * double(m_subSpeed))
                              : timeMs;
    return subtitleTextAt(SubtitleCues::instance().cues(m_nativeSubKey), scaled, m_subDelay, m_subDuration);
}

NativeSubtitleRenderer::Overlay Player::renderSubtitleOverlay(qint64 timeMs, QSize targetPx) const
{
    if (!hasSubtitleOverlay())
        return {};
    const qint64 scaled = (m_subSpeed > 0.0f && std::abs(m_subSpeed - 1.0f) > 0.001f)
                              ? qint64(double(timeMs) * double(m_subSpeed))
                              : timeMs;
    const qint64 adjusted = std::max<qint64>(0, scaled - m_subDelay);
    if (m_useNativeDisc && m_nativeDisc)
        return m_nativeDisc->renderSubtitleOverlay(adjusted, targetPx);
    if (m_useNativeVideo && m_nativeVideo)
        return m_nativeVideo->renderSubtitleOverlay(adjusted, targetPx);
    return {};
}

void Player::setRenderer(libvlc_renderer_item_t *item)
{
    if (!m_mp || item == m_renderer)
        return;
    if (m_renderer)
        libvlc_renderer_item_release(m_renderer);
    m_renderer = item ? libvlc_renderer_item_hold(item) : nullptr;
    m_rendererName = item ? QString::fromUtf8(libvlc_renderer_item_name(item)) : QString();
    libvlc_media_player_set_renderer(m_mp, m_renderer);
    restart();
}

void Player::restart()
{
    if (m_location.isEmpty())
        return;
    if (m_useNativeAudio || m_useNativeVideo || m_useNativeDisc) {
        const bool videoDisc = m_useNativeDisc && !m_location.startsWith(QLatin1String("cdda://"));
        const qint64 at = videoDisc ? 0 : time();
        const bool paused = m_state == Paused;
        open(m_location, at, paused);
        return;
    }
    if (!m_mp)
        return;
    const bool disc = isDisc();
    const bool videoDisc = disc && !m_location.startsWith(QLatin1String("cdda://"));
    const qint64 at = videoDisc ? 0 : time();
    if (!m_deferredPlay && m_state != Opening && m_state != Idle) {
        m_pendingAudioTrack = audioTrack();
        m_pendingSubTrack = subtitleTrack();
        m_pendingTitle = (disc && !m_inMenu) ? currentTitle() : -1;
        m_pendingChapter = (disc && !m_inMenu) ? currentChapter() : -1;
    }
    const bool paused = m_state == Paused;
    libvlc_media_player_stop(m_mp);
    open(m_location, at, paused);
}

void Player::play()
{
    if (m_useNativeAudio) {
        m_nativeAudio->play();
        return;
    }
    if (m_useNativeVideo) {
        m_nativeVideo->play();
        return;
    }
    if (m_useNativeDisc) {
        m_nativeDisc->play();
        return;
    }
    if (!m_mp)
        return;
    if (m_deferredPlay) {
        m_deferredPlay = false;
        if (!m_location.isEmpty())
            open(m_location, m_lastTime, false);
        return;
    }
    if (m_state == Ended || m_state == Stopped || m_state == Error) {
        if (!m_location.isEmpty())
            open(m_location, 0);
        return;
    }
    libvlc_media_player_set_pause(m_mp, 0);
}

void Player::pause()
{
    if (m_useNativeAudio) {
        m_nativeAudio->pause();
        return;
    }
    if (m_useNativeVideo) {
        m_nativeVideo->pause();
        return;
    }
    if (m_useNativeDisc) {
        m_nativeDisc->pause();
        return;
    }
    if (m_deferredPlay)
        return;
    if (m_mp && libvlc_media_player_can_pause(m_mp))
        libvlc_media_player_set_pause(m_mp, 1);
}

void Player::togglePause()
{
    if (m_state == Playing || m_state == Opening || m_state == Buffering)
        pause();
    else
        play();
}

void Player::stop()
{
    m_restartTimer.stop();
    m_overlayCheckTimer.stop();
    m_deferredPlay = false;
    m_nativeSubTrack = -1;
    m_nativeOverlaySubTrack = -1;
    m_nativeSubKey.clear();
    if (m_useNativeAudio) {
        m_nativeAudio->stop();
        setInMenu(false);
        setState(Stopped);
        return;
    }
    if (m_useNativeVideo) {
        m_nativeVideo->stop();
        clearVideoFrame();
        setInMenu(false);
        setState(Stopped);
        return;
    }
    if (m_useNativeDisc) {
        m_nativeDisc->stop();
        clearVideoFrame();
        setInMenu(false);
        setState(Stopped);
        return;
    }
    if (!m_mp)
        return;
    m_eventGen.fetch_add(1, std::memory_order_release);
    libvlc_media_player_stop(m_mp);
    m_eventGen.fetch_add(1, std::memory_order_release);
    setInMenu(false);
    setState(Stopped);
}

qint64 Player::time() const
{
    if (m_useNativeAudio)
        return m_nativeAudio->time();
    if (m_useNativeVideo)
        return m_nativeVideo->time();
    if (m_useNativeDisc)
        return m_nativeDisc->time();
    if (!m_mp)
        return 0;
    if (m_deferredPlay)
        return m_lastTime;
    const qint64 t = libvlc_media_player_get_time(m_mp);
    return t >= 0 ? t : m_lastTime;
}

float Player::position() const
{
    if (m_useNativeAudio)
        return m_length > 0 ? float(m_nativeAudio->time()) / float(m_length) : 0.0f;
    if (m_useNativeVideo)
        return m_length > 0 ? float(m_nativeVideo->time()) / float(m_length) : 0.0f;
    if (m_useNativeDisc)
        return m_length > 0 ? float(m_nativeDisc->time()) / float(m_length) : 0.0f;
    if (m_deferredPlay)
        return m_length > 0 ? float(m_lastTime) / float(m_length) : 0.0f;
    return m_mp ? libvlc_media_player_get_position(m_mp) : 0.0f;
}

bool Player::isSeekable() const
{
    if (m_useNativeAudio)
        return m_nativeAudio->isSeekable() || (m_state == Paused && m_length > 0);
    if (m_useNativeVideo)
        return m_nativeVideo->isSeekable() || (m_state == Paused && m_length > 0);
    if (m_useNativeDisc)
        return m_nativeDisc->isSeekable() || (m_state == Paused && m_length > 0);
    if (m_deferredPlay)
        return m_length > 0;
    return m_mp && libvlc_media_player_is_seekable(m_mp);
}

void Player::seek(qint64 ms)
{
    if (m_useNativeAudio || m_useNativeVideo || m_useNativeDisc) {
        if (m_state == Ended || m_state == Stopped) {
            if (!m_location.isEmpty())
                open(m_location, qMax<qint64>(0, ms));
            return;
        }
        const qint64 maxMs = m_length > 250 ? m_length - 250 : m_length > 0 ? m_length - 1 : qMax<qint64>(0, ms);
        ms = qBound<qint64>(0, ms, maxMs);
        m_lastTime = ms;
        if (m_useNativeAudio)
            m_nativeAudio->seek(ms);
        else if (m_useNativeVideo)
            m_nativeVideo->seek(ms);
        else
            m_nativeDisc->seek(ms);
        return;
    }
    if (!m_mp)
        return;
    if (m_deferredPlay) {
        const qint64 maxMs = m_length > 250 ? m_length - 250 : m_length > 0 ? m_length - 1 : qMax<qint64>(0, ms);
        ms = qBound<qint64>(0, ms, maxMs);
        m_lastTime = ms;
        emit timeChanged(ms);
        emit seeked(ms);
        return;
    }
    if (m_state == Ended || m_state == Stopped) {
        if (!m_location.isEmpty())
            open(m_location, qMax<qint64>(0, ms));
        return;
    }
    const qint64 maxMs = m_length > 250 ? m_length - 250 : m_length > 0 ? m_length - 1 : qMax<qint64>(0, ms);
    ms = qBound<qint64>(0, ms, maxMs);
    libvlc_media_player_set_time(m_mp, ms);
    m_lastTime = ms;
    emit timeChanged(ms);
    emit seeked(ms);
}

void Player::seekRelative(qint64 deltaMs)
{
    seek(time() + deltaMs);
}

void Player::setVolume(int volume)
{
    volume = qBound(0, volume, 125);
    m_volume = volume;
    if (m_nativeAudio)
        m_nativeAudio->setVolume(volume);
    if (m_nativeVideo)
        m_nativeVideo->setVolume(volume);
    if (m_nativeDisc)
        m_nativeDisc->setVolume(volume);
    if (m_mp)
        libvlc_audio_set_volume(m_mp, volume);
    prefs().set("audio/volume", volume);
    emit volumeChanged(volume);
    if (m_muted && volume > 0)
        setMuted(false);
}

void Player::setMuted(bool muted)
{
    m_muted = muted;
    if (m_nativeAudio)
        m_nativeAudio->setMuted(muted);
    if (m_nativeVideo)
        m_nativeVideo->setMuted(muted);
    if (m_nativeDisc)
        m_nativeDisc->setMuted(muted);
    if (m_mp)
        libvlc_audio_set_mute(m_mp, muted);
    prefs().set("audio/muted", muted);
    emit mutedChanged(muted);
}

void Player::setRate(float rate)
{
    m_rate = qBound(0.25f, rate, 4.0f);
    if (m_nativeAudio)
        m_nativeAudio->setRate(m_rate);
    if (m_nativeVideo)
        m_nativeVideo->setRate(m_rate);
    if (m_nativeDisc)
        m_nativeDisc->setRate(m_rate);
    if (m_mp)
        libvlc_media_player_set_rate(m_mp, m_rate);
    emit rateChanged(m_rate);
}

// ---------------------------------------------------------------------------
// Tracks

namespace {
constexpr int kNativeExtSubBase = 10000;
}

static QList<Player::Track> toTracks(libvlc_track_description_t *list)
{
    QList<Player::Track> out;
    for (auto *t = list; t; t = t->p_next)
        out.append({t->i_id, QString::fromUtf8(t->psz_name ? t->psz_name : "")});
    if (list)
        libvlc_track_description_list_release(list);
    return out;
}

QList<Player::Track> Player::audioTracks() const
{
    if (m_useNativeVideo || m_useNativeDisc) {
        const auto list = m_useNativeDisc ? m_nativeDisc->tracks() : m_nativeVideo->tracks();
        QList<Track> out;
        for (const auto &t : list) {
            if (t.type == 0) {
                if (out.isEmpty())
                    out.append({-1, tr("None")});
                out.append({t.id, t.name});
            }
        }
        return out;
    }
    return m_mp ? toTracks(libvlc_audio_get_track_description(m_mp)) : QList<Track>{};
}

QList<Player::Track> Player::subtitleTracks() const
{
    if (m_useNativeVideo || m_useNativeDisc) {
        QList<Track> out;
        const auto list = subtitleTrackList();
        if (!list.isEmpty()) {
            out.append({-1, tr("None")});
            for (const SubtitleTrack &st : list)
                out.append({st.id, st.name});
        }
        return out;
    }
    return m_mp ? toTracks(libvlc_video_get_spu_description(m_mp)) : QList<Track>{};
}

QList<Player::SubtitleTrack> Player::subtitleTrackList() const
{
    if (m_useNativeVideo || m_useNativeDisc) {
        const auto list = m_useNativeDisc ? m_nativeDisc->tracks() : m_nativeVideo->tracks();
        QList<SubtitleTrack> out;
        for (const auto &t : list) {
            if (t.type == 2)
                out.append({t.id, t.name, false, {}});
        }
        if (m_useNativeVideo) {
            for (int i = 0; i < m_nativeExternalSubs.size(); ++i) {
                const QString &file = m_nativeExternalSubs.at(i);
                out.append({kNativeExtSubBase + i, QFileInfo(file).fileName(), true, file});
            }
        }
        return out;
    }
    QList<SubtitleTrack> out;
    for (const Track &t : subtitleTracks())
        if (t.id >= 0)
            out.append({t.id, t.name, false, {}});
    if (!m_mp || out.isEmpty())
        return out;
    // libVLC lists subtitle files as the media's "slaves", and their tracks
    // come after the file's own, in the same order.
    QStringList files;
    if (libvlc_media_t *media = libvlc_media_player_get_media(m_mp)) {
        libvlc_media_slave_t **slaves = nullptr;
        const unsigned n = libvlc_media_slaves_get(media, &slaves);
        for (unsigned i = 0; i < n; ++i)
            if (slaves[i]->i_type == libvlc_media_slave_type_subtitle)
                files << QUrl(QString::fromUtf8(slaves[i]->psz_uri)).toLocalFile();
        if (n)
            libvlc_media_slaves_release(slaves, n);
        libvlc_media_release(media);
    }
    const int k = int(qMin(files.size(), out.size()));
    static const QRegularExpression lang(R"(\[([^\]]+)\]\s*$)");
    for (int i = 0; i < k; ++i) {
        SubtitleTrack &t = out[out.size() - k + i];
        t.external = true;
        t.file = files.at(i);
        const QRegularExpressionMatch m = lang.match(t.name);
        t.name = QFileInfo(files.at(i)).fileName() + (m.hasMatch() ? " [" + m.captured(1) + "]" : QString());
    }
    return out;
}

QList<Player::TrackInfo> Player::trackInfo() const
{
    QList<TrackInfo> out;
    if (m_useNativeAudio) {
        const NativeAudioPlayer::TrackMeta tm = m_nativeAudio->trackMeta();
        if (!tm.codec.isEmpty() || tm.channels > 0 || tm.sampleRate > 0) {
            TrackInfo info;
            info.type = TrackInfo::Audio;
            info.id = 0;
            info.codec = tm.codec;
            info.language = tm.language;
            info.description = tm.description;
            info.channels = tm.channels;
            info.sampleRate = tm.sampleRate;
            info.bitrate = tm.bitrate;
            out.append(info);
        }
        return out;
    }
    if (m_useNativeVideo || m_useNativeDisc) {
        const auto list = m_useNativeDisc ? m_nativeDisc->tracks() : m_nativeVideo->tracks();
        for (const auto &t : list) {
            TrackInfo info;
            info.id = t.id;
            info.language = t.language;
            info.codec = t.codec;
            info.description = t.description;
            info.width = t.width;
            info.height = t.height;
            info.fps = t.fps;
            info.channels = t.channels;
            info.sampleRate = t.sampleRate;
            info.bitrate = t.bitrate;
            info.type = t.type == 0 ? TrackInfo::Audio
                        : t.type == 1 ? TrackInfo::Video
                        : t.type == 2 ? TrackInfo::Subtitle
                                      : TrackInfo::Other;
            out.append(info);
        }
        return out;
    }
    if (!m_mp)
        return out;
    libvlc_media_t *media = libvlc_media_player_get_media(m_mp);
    if (!media)
        return out;
    libvlc_media_track_t **tracks = nullptr;
    const unsigned n = libvlc_media_tracks_get(media, &tracks);
    for (unsigned i = 0; i < n; ++i) {
        const libvlc_media_track_t *t = tracks[i];
        TrackInfo info;
        info.id = t->i_id;
        info.language = QString::fromUtf8(t->psz_language ? t->psz_language : "").trimmed();
        info.description = QString::fromUtf8(t->psz_description ? t->psz_description : "");
        info.bitrate = t->i_bitrate;
        info.fourcc = t->i_codec;
        const char *codec = libvlc_media_get_codec_description(t->i_type, t->i_codec);
        info.codec = QString::fromUtf8(codec ? codec : "");
        if (info.codec.isEmpty()) { // fourcc as text
            char fourcc[5] = {};
            memcpy(fourcc, &t->i_codec, 4);
            info.codec = QString::fromLatin1(fourcc).trimmed().toUpper();
        }
        switch (t->i_type) {
        case libvlc_track_audio:
            info.type = TrackInfo::Audio;
            info.channels = int(t->audio->i_channels);
            info.sampleRate = int(t->audio->i_rate);
            break;
        case libvlc_track_video:
            info.type = TrackInfo::Video;
            info.width = int(t->video->i_width);
            info.height = int(t->video->i_height);
            if (t->video->i_frame_rate_den)
                info.fps = double(t->video->i_frame_rate_num) / t->video->i_frame_rate_den;
            break;
        case libvlc_track_text:
            info.type = TrackInfo::Subtitle;
            break;
        default:
            break;
        }
        out << info;
    }
    if (n)
        libvlc_media_tracks_release(tracks, n);
    libvlc_media_release(media);
    return out;
}

void Player::setSubtitleMargin(int px)
{
    if (!m_mp)
        return;
    if (isNativeSubtitleActive()) {
        emit frameReady();
        return;
    }
    VlcVars::setInt(m_mp, "sub-margin", px);
    const auto vouts = VlcVars::findObjects(m_mp, "video output");
    for (void *v : vouts)
        VlcVars::setInt(v, "sub-margin", px);
    VlcVars::release(vouts);
}

bool Player::isAudioOnlyMedia(const QString &location) const
{
    if (location.isEmpty())
        return false;
    if (location.startsWith(QLatin1String("cdda://")))
        return true;
    if (Disc::isDiscLocation(location))
        return false;
    const QUrl url(location);
    const QString path = Library::isUrl(location) ? url.path() : location;
    if (Library::isAudioFile(path))
        return true;
    if (Library::isVideoFile(path))
        return false;
    return !hasVideo();
}

void Player::setVisualizer(const QString &mode)
{
    m_visualizer = AudioSpectrum::normalizeMode(mode);
    if (hasMedia() && !m_location.isEmpty()) {
        m_visualActive = !m_visualizer.isEmpty() && isAudioOnlyMedia(m_location);
    } else {
        m_visualActive = false;
    }
    emit visualizerChanged();
}

QList<Player::AudioDevice> Player::audioDevices() const
{
    QList<AudioDevice> out;
    if (m_useNativeAudio || m_useNativeVideo || m_useNativeDisc) {
        out.append({QString(), tr("Automatic")});
        for (const auto &[id, name] : PipeWireOut::listDevices())
            out.append({id, name});
        return out;
    }
    if (!m_mp)
        return out;
    libvlc_audio_output_device_t *list = libvlc_audio_output_device_enum(m_mp);
    for (auto *d = list; d; d = d->p_next)
        out.append({QString::fromUtf8(d->psz_device ? d->psz_device : ""),
                    QString::fromUtf8(d->psz_description ? d->psz_description : "")});
    if (list)
        libvlc_audio_output_device_list_release(list);
    return out;
}

QString Player::audioDevice() const
{
    if (m_useNativeAudio)
        return m_nativeAudio->audioDevice();
    if (m_useNativeVideo)
        return m_nativeVideo->audioDevice();
    if (m_useNativeDisc)
        return m_nativeDisc->audioDevice();
    if (!m_mp)
        return {};
    char *id = libvlc_audio_output_device_get(m_mp);
    const QString out = QString::fromUtf8(id ? id : "");
    libvlc_free(id);
    return out;
}

void Player::setAudioDevice(const QString &id)
{
    prefs().set("audio/device", id);
    if (m_nativeAudio)
        m_nativeAudio->setAudioDevice(id);
    if (m_nativeVideo)
        m_nativeVideo->setAudioDevice(id);
    if (m_nativeDisc)
        m_nativeDisc->setAudioDevice(id);
    if (m_mp)
        libvlc_audio_output_device_set(m_mp, nullptr, id.toUtf8().constData());
}

QList<Player::Track> Player::videoTracks() const
{
    if (m_useNativeVideo || m_useNativeDisc) {
        const auto list = m_useNativeDisc ? m_nativeDisc->tracks() : m_nativeVideo->tracks();
        QList<Track> out;
        for (const auto &t : list) {
            if (t.type == 1) {
                if (out.isEmpty())
                    out.append({-1, tr("None")});
                out.append({t.id, t.name});
            }
        }
        return out;
    }
    return m_mp ? toTracks(libvlc_video_get_track_description(m_mp)) : QList<Track>{};
}

int Player::audioTrack() const
{
    if (m_useNativeVideo)
        return m_nativeVideo->audioTrack();
    if (m_useNativeDisc)
        return m_nativeDisc->audioTrack();
    return m_mp ? libvlc_audio_get_track(m_mp) : -1;
}
int Player::subtitleTrack() const
{
    if (m_useNativeDisc)
        return m_nativeDisc->subtitleTrack();
    if (m_nativeOverlaySubTrack >= 0)
        return m_nativeOverlaySubTrack;
    if (m_nativeSubTrack >= 0)
        return m_nativeSubTrack;
    if (m_useNativeVideo)
        return -1;
    return m_mp ? libvlc_video_get_spu(m_mp) : -1;
}
int Player::videoTrack() const
{
    if (m_useNativeVideo)
        return m_nativeVideo->videoTrack();
    if (m_useNativeDisc)
        return m_nativeDisc->videoTrack();
    return m_mp ? libvlc_video_get_track(m_mp) : -1;
}

void Player::setAudioTrack(int id)
{
    if (m_useNativeVideo) {
        m_nativeVideo->setAudioTrack(id);
        return;
    }
    if (m_useNativeDisc) {
        m_nativeDisc->setAudioTrack(id);
        return;
    }
    if (m_mp)
        libvlc_audio_set_track(m_mp, id);
    emit tracksChanged();
}

// ---------------------------------------------------------------------------
// Discs, titles and chapters

bool Player::isDisc() const { return Disc::isDiscLocation(m_location); }

void Player::navigate(Nav nav)
{
    if (m_useNativeDisc) {
        m_nativeDisc->navigate(static_cast<NativeDiscPlayer::Nav>(int(nav)));
        return;
    }
    static const unsigned modes[] = {libvlc_navigate_activate, libvlc_navigate_up, libvlc_navigate_down,
                                     libvlc_navigate_left, libvlc_navigate_right};
    if (m_mp)
        libvlc_media_player_navigate(m_mp, modes[int(nav)]);
}

bool Player::discMenu()
{
    if (m_useNativeDisc)
        return m_nativeDisc->discMenu();
    if (!m_mp)
        return false;
    libvlc_title_description_t **titles = nullptr;
    const int n = libvlc_media_player_get_full_title_descriptions(m_mp, &titles);
    int menu = -1;
    for (int i = 0; i < n && menu < 0; ++i)
        if (titles[i]->i_flags & libvlc_title_menu)
            menu = i;
    if (n > 0)
        libvlc_title_descriptions_release(titles, unsigned(n));
    if (menu >= 0)
        libvlc_media_player_set_title(m_mp, menu);
    else if (isDisc())
        libvlc_media_player_navigate(m_mp, libvlc_navigate_popup);
    return menu >= 0 || isDisc();
}

void Player::pointerOnVideo(QPointF framePos, bool click)
{
    if (!m_inMenu)
        return;
    unsigned fw, fh, sw, sh;
    {
        QMutexLocker lock(&m_frameMutex);
        fw = m_displayWidth;
        fh = m_displayHeight;
        sw = m_width;
        sh = m_height;
    }
    if (!fw || !fh)
        return;
    // dvdnav expects coordinates in the decoded picture, before aspect correction.
    const double dx = framePos.x() * double(sw) / double(fw);
    const double dy = framePos.y() * double(sh) / double(fh);
    if (m_useNativeDisc) {
        m_nativeDisc->pointerOnVideo(QPointF(dx, dy), click);
        return;
    }
    if (!m_mp)
        return;
    const int x = int(dx);
    const int y = int(dy);
    const QList<void *> vouts = VlcVars::findObjects(m_mp, "video output");
    for (void *vout : vouts) {
        VlcVars::setCoords(vout, "mouse-moved", x, y);
        if (click)
            VlcVars::setCoords(vout, "mouse-clicked", x, y);
    }
    VlcVars::release(vouts);
}

QList<Player::Track> Player::titles() const
{
    QList<Track> out;
    if (m_useNativeDisc) {
        for (const auto &t : m_nativeDisc->titles())
            out.append({t.id, t.name});
        return out;
    }
    if (!m_mp)
        return out;
    libvlc_title_description_t **titles = nullptr;
    const int n = libvlc_media_player_get_full_title_descriptions(m_mp, &titles);
    for (int i = 0; i < n; ++i) {
        const auto *t = titles[i];
        QString name = QString::fromUtf8(t->psz_name ? t->psz_name : "");
        if (t->i_flags & libvlc_title_menu)
            name = tr("Disc Menu");
        else if (name.isEmpty())
            name = tr("Title %1").arg(i);
        if (t->i_duration > 0)
            name += QString("\t%1").arg(QTime(0, 0).addMSecs(int(t->i_duration)).toString(
                t->i_duration >= 3600000 ? "h:mm:ss" : "m:ss"));
        out.append({i, name});
    }
    if (n > 0)
        libvlc_title_descriptions_release(titles, unsigned(n));
    return out;
}

int Player::currentTitle() const
{
    if (m_useNativeDisc)
        return m_nativeDisc->currentTitle();
    return m_mp ? libvlc_media_player_get_title(m_mp) : -1;
}

void Player::setTitle(int index)
{
    if (m_useNativeDisc) {
        m_nativeDisc->setTitle(index);
        return;
    }
    if (m_mp)
        libvlc_media_player_set_title(m_mp, index);
}

QList<Player::Track> Player::chapters() const
{
    QList<Track> out;
    if (m_useNativeVideo || m_useNativeDisc) {
        const auto list = m_useNativeDisc ? m_nativeDisc->chapters() : m_nativeVideo->chapters();
        for (const auto &c : list) {
            QString name = c.name;
            if (!m_inMenu && c.startMs >= 0) {
                name += QString("\t%1").arg(
                    QTime(0, 0).addMSecs(int(c.startMs)).toString(c.startMs >= 3600000 ? "h:mm:ss" : "m:ss"));
            }
            out.append({c.id, name});
        }
        return out;
    }
    if (!m_mp)
        return out;
    libvlc_chapter_description_t **chapters = nullptr;
    const int n = libvlc_media_player_get_full_chapter_descriptions(m_mp, -1, &chapters);
    for (int i = 0; i < n; ++i) {
        const auto *c = chapters[i];
        QString name = QString::fromUtf8(c->psz_name ? c->psz_name : "");
        if (name.isEmpty())
            name = tr("Chapter %1").arg(i + 1);
        const qint64 at = c->i_time_offset;
        if (!m_inMenu && at >= 0) // a DVD menu's "chapters" are its sub-menus, which have no times
            name += QString("\t%1").arg(QTime(0, 0).addMSecs(int(at)).toString(at >= 3600000 ? "h:mm:ss" : "m:ss"));
        out.append({i, name});
    }
    if (n > 0)
        libvlc_chapter_descriptions_release(chapters, unsigned(n));
    return out;
}

QList<Player::Chapter> Player::chapterList() const
{
    QList<Chapter> out;
    if (m_useNativeVideo || m_useNativeDisc) {
        if (m_inMenu)
            return out;
        const auto list = m_useNativeDisc ? m_nativeDisc->chapters() : m_nativeVideo->chapters();
        for (const auto &c : list)
            out.append({c.id, c.name, c.startMs});
        return out;
    }
    if (!m_mp || m_inMenu)
        return out;
    libvlc_chapter_description_t **chapters = nullptr;
    const int n = libvlc_media_player_get_full_chapter_descriptions(m_mp, -1, &chapters);
    for (int i = 0; i < n; ++i) {
        QString name = QString::fromUtf8(chapters[i]->psz_name ? chapters[i]->psz_name : "").trimmed();
        if (name.isEmpty())
            name = tr("Chapter %1").arg(i + 1);
        out.append({i, name, chapters[i]->i_time_offset});
    }
    if (n > 0)
        libvlc_chapter_descriptions_release(chapters, unsigned(n));
    return out;
}

int Player::currentChapter() const
{
    if (m_useNativeVideo)
        return m_nativeVideo->currentChapter();
    if (m_useNativeDisc)
        return m_nativeDisc->currentChapter();
    return m_mp ? libvlc_media_player_get_chapter(m_mp) : -1;
}

void Player::setChapter(int index)
{
    if (m_useNativeVideo) {
        m_nativeVideo->setChapter(index);
        return;
    }
    if (m_useNativeDisc) {
        m_nativeDisc->setChapter(index);
        return;
    }
    if (m_mp)
        libvlc_media_player_set_chapter(m_mp, index);
}

bool Player::nextChapter()
{
    if (m_useNativeVideo || m_useNativeDisc) {
        const auto list = m_useNativeDisc ? m_nativeDisc->chapters() : m_nativeVideo->chapters();
        const int cur = m_useNativeDisc ? m_nativeDisc->currentChapter() : m_nativeVideo->currentChapter();
        if (list.size() < 2 || cur + 1 >= list.size())
            return false;
        if (m_useNativeDisc)
            m_nativeDisc->setChapter(cur + 1);
        else
            m_nativeVideo->setChapter(cur + 1);
        return true;
    }
    if (!m_mp || libvlc_media_player_get_chapter_count(m_mp) < 2 ||
        libvlc_media_player_get_chapter(m_mp) + 1 >= libvlc_media_player_get_chapter_count(m_mp))
        return false;
    libvlc_media_player_next_chapter(m_mp);
    return true;
}

bool Player::previousChapter()
{
    if (m_useNativeVideo || m_useNativeDisc) {
        const auto list = m_useNativeDisc ? m_nativeDisc->chapters() : m_nativeVideo->chapters();
        const int cur = m_useNativeDisc ? m_nativeDisc->currentChapter() : m_nativeVideo->currentChapter();
        if (list.size() < 2 || cur <= 0)
            return false;
        if (m_useNativeDisc)
            m_nativeDisc->setChapter(cur - 1);
        else
            m_nativeVideo->setChapter(cur - 1);
        return true;
    }
    if (!m_mp || libvlc_media_player_get_chapter_count(m_mp) < 2 || libvlc_media_player_get_chapter(m_mp) <= 0)
        return false;
    libvlc_media_player_previous_chapter(m_mp);
    return true;
}

void Player::setSubtitleTrack(int id)
{
    if (m_useNativeDisc) {
        m_nativeDisc->setSubtitleTrack(id);
        return;
    }
    const bool wasNative = isNativeSubtitleActive();
    m_nativeSubTrack = -1;
    m_nativeOverlaySubTrack = -1;
    m_nativeSubKey.clear();
    if (m_useNativeVideo && id < 0)
        m_nativeVideo->clearSubtitleOverlay();
    if (id >= 0 && tryActivateNativeSubtitle(id)) {
        emit tracksChanged();
        return;
    }
    if (m_useNativeVideo) {
        if (id >= 0) {
            // Fallback to libVLC only if libass is unavailable or activation failed.
            m_forceSoftware = true;
            m_pendingSubTrack = id;
            restart();
            return;
        }
        if (wasNative)
            emit frameReady();
        emit tracksChanged();
        return;
    }
    if (m_mp)
        libvlc_video_set_spu(m_mp, id);
    checkOverlayDecoding();
    if (wasNative)
        emit frameReady();
    emit tracksChanged();
}

void Player::setVideoTrack(int id)
{
    if (m_useNativeVideo) {
        m_nativeVideo->setVideoTrack(id);
        return;
    }
    if (m_useNativeDisc) {
        m_nativeDisc->setVideoTrack(id);
        return;
    }
    if (m_mp)
        libvlc_video_set_track(m_mp, id);
    emit tracksChanged();
}

bool Player::addSubtitleFile(const QString &path)
{
    if (m_useNativeVideo) {
        if (!QFileInfo::exists(path))
            return false;
        const QString abs = QFileInfo(path).absoluteFilePath();
        int idx = m_nativeExternalSubs.indexOf(abs);
        if (idx < 0) {
            idx = m_nativeExternalSubs.size();
            m_nativeExternalSubs.append(abs);
        }
        const QString uri = QUrl::fromLocalFile(abs).toString(QUrl::FullyEncoded);
        if (!m_slaves.contains(uri))
            m_slaves << uri;
        setSubtitleTrack(kNativeExtSubBase + idx);
        return true;
    }
    if (!m_mp)
        return false;
    const QString uri = QUrl::fromLocalFile(path).toString(QUrl::FullyEncoded);
    if (libvlc_media_player_add_slave(m_mp, libvlc_media_slave_type_subtitle, uri.toUtf8().constData(), true) != 0)
        return false;
    // Clear any prior native subtitle so the newly added slave takes over cleanly.
    const bool wasNative = isNativeSubtitleActive();
    m_nativeSubTrack = -1;
    m_nativeSubKey.clear();
    if (!m_slaves.contains(uri))
        m_slaves << uri;
    m_overlayCheckTimer.start(100);
    if (wasNative)
        emit frameReady();
    return true;
}

bool Player::addAudioFile(const QString &path)
{
    if (m_useNativeVideo) {
        if (!QFileInfo::exists(path))
            return false;
        const QString uri = QUrl::fromLocalFile(QFileInfo(path).absoluteFilePath()).toString(QUrl::FullyEncoded);
        const QString entry = "audio:" + uri;
        if (!m_slaves.contains(entry))
            m_slaves << entry;
        restart();
        return true;
    }
    if (!m_mp)
        return false;
    const QString uri = QUrl::fromLocalFile(path).toString(QUrl::FullyEncoded);
    if (libvlc_media_player_add_slave(m_mp, libvlc_media_slave_type_audio, uri.toUtf8().constData(), true) != 0)
        return false;
    const QString entry = "audio:" + uri;
    if (!m_slaves.contains(entry))
        m_slaves << entry;
    return true;
}

void Player::setAudioDelay(qint64 ms)
{
    m_audioDelay = ms;
    if (m_nativeVideo)
        m_nativeVideo->setAudioDelay(ms);
    if (m_nativeDisc)
        m_nativeDisc->setAudioDelay(ms);
    if (m_mp)
        libvlc_audio_set_delay(m_mp, ms * 1000);
}

void Player::setSubtitleDelay(qint64 ms)
{
    m_subDelay = ms;
    if (isNativeSubtitleActive()) {
        emit frameReady();
        return;
    }
    if (m_mp)
        libvlc_video_set_spu_delay(m_mp, ms * 1000);
}

void Player::setSubtitleSpeed(float factor)
{
    m_subSpeed = factor;
    if (isNativeSubtitleActive())
        emit frameReady();
    const auto inputs = VlcVars::findObjects(m_mp, "input");
    for (void *in : inputs)
        VlcVars::setIfExists(in, "sub-fps", factor);
    VlcVars::release(inputs);
}

void Player::setSubtitleDurationFactor(float factor)
{
    m_subDuration = factor;
    if (isNativeSubtitleActive()) {
        emit frameReady();
        return;
    }
    if (!m_mp)
        return;
    applySubtitleFilter(m_mp);
    const auto vouts = VlcVars::findObjects(m_mp, "video output");
    for (void *v : vouts)
        applySubtitleFilter(v);
    VlcVars::release(vouts);
}

int Player::stereoMode() const
{
    if (m_useNativeAudio)
        return m_nativeAudio->stereoMode();
    if (m_useNativeVideo)
        return m_nativeVideo->stereoMode();
    if (m_useNativeDisc)
        return m_nativeDisc->stereoMode();
    return m_mp ? libvlc_audio_get_channel(m_mp) : 0;
}

void Player::setStereoMode(int mode)
{
    if (m_nativeAudio)
        m_nativeAudio->setStereoMode(mode);
    if (m_nativeVideo)
        m_nativeVideo->setStereoMode(mode);
    if (m_nativeDisc)
        m_nativeDisc->setStereoMode(mode);
    if (m_mp)
        libvlc_audio_set_channel(m_mp, mode);
}

void Player::applyDeinterlace()
{
    if (!m_mp)
        return;
    if (m_deinterlace == "auto") {
        // VLC's automatic deinterlace (-1) engages Yadif only when decoded
        // frames are flagged interlaced (e.g. 480i/576i DVDs), leaving
        // progressive videos completely untouched. Avoid re-triggering live
        // vout callbacks when the mode is already applied.
        auto setAuto = [](void *o) {
            if (VlcVars::getString(o, "deinterlace-mode") != QLatin1String("yadif"))
                VlcVars::setString(o, "deinterlace-mode", QStringLiteral("yadif"));
            if (VlcVars::getInt(o, "deinterlace", 0) != -1)
                VlcVars::setInt(o, "deinterlace", -1);
        };
        setAuto(m_mp);
        const auto vouts = VlcVars::findObjects(m_mp, "video output");
        for (void *v : vouts)
            setAuto(v);
        VlcVars::release(vouts);
    } else if (m_deinterlace == "off" || m_deinterlace.isEmpty()) {
        if (VlcVars::getInt(m_mp, "deinterlace", 0) != 0)
            libvlc_video_set_deinterlace(m_mp, nullptr);
    } else {
        if (VlcVars::getInt(m_mp, "deinterlace", 0) != 1 || VlcVars::getString(m_mp, "deinterlace-mode") != m_deinterlace)
            libvlc_video_set_deinterlace(m_mp, m_deinterlace.toUtf8().constData());
    }
}

void Player::setDeinterlace(const QString &mode)
{
    m_deinterlace = mode;
    prefs().set("video/deinterlace", mode);
    if (m_nativeVideo)
        m_nativeVideo->setDeinterlace(mode);
    if (m_nativeDisc)
        m_nativeDisc->setDeinterlace(mode);
    applyDeinterlace();
}

void Player::setRecording(bool on)
{
    if (on == m_recording)
        return;
    m_recording = on;
    if (m_useNativeVideo) {
        if (on) {
            const QString recDir = prefs().string("record/dir");
            QDir().mkpath(recDir);
            m_recordPath = recDir + QLatin1Char('/') + QFileInfo(title()).completeBaseName() + QLatin1Char(' ') +
                           QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd hh.mm.ss")) +
                           QStringLiteral(".ts");
            m_nativeVideo->setRecording(true, m_recordPath);
        } else {
            m_nativeVideo->setRecording(false);
        }
        emit recordingChanged(on);
        return;
    }
    emit recordingChanged(on);
    if (!m_location.isEmpty())
        restart();
}

// ---------------------------------------------------------------------------
// Effects

QString Player::audioChain() const
{
    const EffectsData &e = fx().data();
    QStringList chain;
    if (e.compEnabled)
        chain << "compressor";
    if (e.spatialEnabled)
        chain << (e.spatialMode == 0 ? "headphone" : "spatializer");
    if (e.widenEnabled)
        chain << "stereo_widen";
    if (e.normalize)
        chain << "normvol";
    return chain.join(':');
}

void Player::applyEqualizer()
{
    if (!m_mp)
        return;
    const EffectsData &e = fx().data();
    // libvlc_media_player_set_equalizer() restarts the live audio output filter
    // chain even when nothing changed; only call it when the EQ actually differs.
    if (m_eqSynced && e.eqEnabled == m_lastEqEnabled &&
        (!e.eqEnabled || (e.eqTwoPass == m_lastEqTwoPass && e.eqPreamp == m_lastEqPreamp && e.eqBands == m_lastEqBands)))
        return;
    m_eqSynced = true;
    m_lastEqEnabled = e.eqEnabled;
    m_lastEqTwoPass = e.eqTwoPass;
    m_lastEqPreamp = e.eqPreamp;
    m_lastEqBands = e.eqBands;

    if (!e.eqEnabled) {
        libvlc_media_player_set_equalizer(m_mp, nullptr);
        return;
    }
    VlcVars::setBool(m_mp, "equalizer-2pass", e.eqTwoPass);
    if (libvlc_equalizer_t *eq = libvlc_audio_equalizer_new()) {
        libvlc_audio_equalizer_set_preamp(eq, e.eqPreamp);
        const unsigned count = libvlc_audio_equalizer_get_band_count();
        for (unsigned i = 0; i < count && int(i) < e.eqBands.size(); ++i)
            libvlc_audio_equalizer_set_amp_at_index(eq, e.eqBands.at(int(i)), i);
        libvlc_media_player_set_equalizer(m_mp, eq);
        libvlc_audio_equalizer_release(eq);
    }
}

void Player::applyAudioEffects(void *o)
{
    using namespace VlcVars;
    const EffectsData &e = fx().data();

    setFloat(o, "compressor-rms-peak", e.compRmsPeak);
    setFloat(o, "compressor-attack", e.compAttack);
    setFloat(o, "compressor-release", e.compRelease);
    setFloat(o, "compressor-threshold", e.compThreshold);
    setFloat(o, "compressor-ratio", e.compRatio);
    setFloat(o, "compressor-knee", e.compKnee);
    setFloat(o, "compressor-makeup-gain", e.compMakeup);

    setFloat(o, "spatializer-roomsize", e.reverbSize * 0.11f);
    setFloat(o, "spatializer-width", e.reverbWidth / 10.0f);
    setFloat(o, "spatializer-wet", e.reverbWet / 10.0f);
    setFloat(o, "spatializer-dry", e.reverbDry / 10.0f);
    setFloat(o, "spatializer-damp", e.reverbDamp / 10.0f);

    setFloat(o, "stereowiden-delay", e.widenDelay);
    setFloat(o, "stereowiden-feedback", e.widenFeedback);
    setFloat(o, "stereowiden-crossfeed", e.widenCrossfeed);
    setFloat(o, "stereowiden-dry-mix", e.widenDry);

    // Changing audio-filter restarts the filter chain, so only touch it when it differs.
    const QString chain = audioChain();
    if (getString(o, "audio-filter") != chain)
        setString(o, "audio-filter", chain);
}

void Player::applySubtitleStyle(void *o)
{
    using namespace VlcVars;
    const EffectsData &e = fx().data();
    setString(o, "freetype-font", e.subFont);
    setInt(o, "freetype-color", e.subColor.rgb() & 0xffffff);
    setInt(o, "freetype-outline-color", e.subOutline.rgb() & 0xffffff);
    // Relative size (a fraction of the picture height) or an exact pixel size.
    setInt(o, "freetype-rel-fontsize", e.subSizePixels > 0 ? 0 : e.subSize);
    setInt(o, "freetype-fontsize", e.subSizePixels);
    setInt(o, "freetype-outline-thickness", e.subOutlineThickness);
    setInt(o, "freetype-background-opacity", e.subBackgroundOpacity);
    setInt(o, "freetype-background-color", 0);
    setInt(o, "sub-margin", e.subMargin);
    // Off: ignore the fonts and colours in SRT-style text. (Styled SSA/ASS
    // tracks are swapped for a plain copy instead: see MainWindow.)
    setBool(o, "subsdec-formatted", e.subEmbeddedStyle);
}

void Player::applySubtitleFilter(void *o)
{
    using namespace VlcVars;
    if (m_subDuration > 0.0f) {
        setInt(o, "subsdelay-mode", 1);
        setFloat(o, "subsdelay-factor", m_subDuration);
        setString(o, "sub-filter", "subsdelay");
    } else {
        setString(o, "sub-filter", "");
    }
}

void Player::applyEffects(Effects::Group group)
{
    if (m_useNativeAudio) {
        if (group == Effects::Equalizer || group == Effects::AudioFilters)
            m_nativeAudio->markFiltersDirty();
        return;
    }
    if (m_useNativeDisc) {
        switch (group) {
        case Effects::Equalizer:
        case Effects::AudioFilters:
            m_nativeDisc->markFiltersDirty();
            break;
        case Effects::VideoAdjust:
        case Effects::Crop:
        case Effects::SubtitleStyle:
            emit frameReady();
            break;
        }
        return;
    }
    if (m_useNativeVideo) {
        switch (group) {
        case Effects::Equalizer:
        case Effects::AudioFilters:
            m_nativeVideo->markFiltersDirty();
            break;
        case Effects::VideoAdjust:
        case Effects::Crop:
            emit frameReady();
            break;
        case Effects::SubtitleStyle:
            if (isNativeSubtitleActive()) {
                const int id = m_nativeOverlaySubTrack >= 0 ? m_nativeOverlaySubTrack : m_nativeSubTrack;
                if (tryActivateNativeSubtitle(id)) {
                    emit frameReady();
                } else {
                    m_nativeSubTrack = -1;
                    m_nativeOverlaySubTrack = -1;
                    m_nativeSubKey.clear();
                    m_nativeVideo->clearSubtitleOverlay();
                    m_forceSoftware = true;
                    m_pendingSubTrack = id;
                    restart();
                }
            }
            break;
        }
        return;
    }
    if (!m_mp)
        return;
    switch (group) {
    case Effects::Equalizer:
        applyEqualizer();
        break;
    case Effects::AudioFilters: {
        applyAudioEffects(m_mp);
        const auto aouts = VlcVars::findObjects(m_mp, "audio output");
        for (void *a : aouts)
            applyAudioEffects(a);
        VlcVars::release(aouts);
        break;
    }
    case Effects::VideoAdjust:
    case Effects::Crop:
        emit frameReady(); // image adjustments & cropping happen on the GPU when painting
        break;
    case Effects::SubtitleStyle: {
        applySubtitleStyle(m_mp);
        if (isNativeSubtitleActive()) {
            const int id = m_nativeSubTrack;
            // Re-evaluate in case the user enabled embedded ASS styling on an .ass track.
            if (tryActivateNativeSubtitle(id)) {
                emit frameReady();
            } else {
                m_nativeSubTrack = -1;
                m_nativeSubKey.clear();
                libvlc_video_set_spu(m_mp, id);
                checkOverlayDecoding();
            }
            break;
        }
        // Disc subtitles (DVD VobSub / Blu-ray PGS) are bitmaps unless an
        // external text subtitle slave was loaded; restarting would kick a DVD
        // back to its menu with no visual change.
        if (isDisc() && m_slaves.isEmpty())
            break;
        // The text renderer reads its style when created; reopen to apply.
        if (hasMedia() && m_state != Stopped && m_state != Ended)
            restart();
        break;
    }
    }
}

void Player::applyAll()
{
    if (!m_mp)
        return;
    applyEqualizer();
    applyAudioEffects(m_mp);
    applySubtitleStyle(m_mp);
    applySubtitleFilter(m_mp);
    const auto aouts = VlcVars::findObjects(m_mp, "audio output");
    for (void *a : aouts)
        applyAudioEffects(a);
    VlcVars::release(aouts);
    applyDeinterlace();
}

QList<QPair<QString, QString>> Player::filterModules(bool audio)
{
    QList<QPair<QString, QString>> out;
    const QString cap = audio ? QStringLiteral("audio filter") : QStringLiteral("video filter");
    for (const VlcVars::Module &m : VlcVars::modules())
        if (m.capability == cap)
            out.append({m.name.isEmpty() ? m.object : m.name, m.longName});
    return out;
}

// ---------------------------------------------------------------------------
// Video memory callbacks (vout thread)

namespace {

struct PlaneLayout {
    unsigned pitchY = 0;
    unsigned pitchC = 0;
    size_t yBytes = 0;
    size_t cBytes = 0;
    size_t totalBytes = 0;
    bool semiPlanar = false;
};

PlaneLayout computePlaneLayout(Player::PixelFormat fmt, unsigned w, unsigned h)
{
    PlaneLayout l;
    const bool is16 = fmt == Player::PixelFormat::P010 || fmt == Player::PixelFormat::I0AL;
    l.semiPlanar = fmt == Player::PixelFormat::NV12 || fmt == Player::PixelFormat::P010;
    const unsigned bpp = is16 ? 2u : 1u;
    l.pitchY = (w * bpp + 31u) & ~31u;
    l.pitchC = l.semiPlanar ? ((w * bpp + 31u) & ~31u) : (((w / 2u) * bpp + 31u) & ~31u);
    l.yBytes = (size_t(l.pitchY) * (h + 16u) + 31u) & ~size_t(31);
    l.cBytes = (size_t(l.pitchC) * (h / 2u + 16u) + 31u) & ~size_t(31);
    l.totalBytes = l.yBytes + (l.semiPlanar ? l.cBytes : 2u * l.cBytes);
    return l;
}

} // namespace

unsigned Player::vmemSetup(void **opaque, char *chroma, unsigned *width, unsigned *height, unsigned *pitches,
                           unsigned *lines)
{
    auto *self = static_cast<Player *>(*opaque);
    // Match the decoder's native layout so VA-API skips CPU NV12->I420 conversion
    // and 10-bit HEVC/AV1/HDR streams keep full 10-bit precision into OpenGL.
    const bool allow10 = self->m_allow10Bit.load(std::memory_order_relaxed);
    PixelFormat pixFmt = PixelFormat::I420;
    if (memcmp(chroma, "VAOP", 4) == 0 || memcmp(chroma, "NV12", 4) == 0) {
        pixFmt = PixelFormat::NV12;
        memcpy(chroma, "NV12", 4);
    } else if (memcmp(chroma, "VAO0", 4) == 0 || memcmp(chroma, "P010", 4) == 0) {
        if (allow10) {
            pixFmt = PixelFormat::P010;
            memcpy(chroma, "P010", 4);
        } else {
            pixFmt = PixelFormat::NV12;
            memcpy(chroma, "NV12", 4);
        }
    } else if (allow10 &&
               (memcmp(chroma, "I0AL", 4) == 0 || memcmp(chroma, "I09L", 4) == 0 || memcmp(chroma, "I0CL", 4) == 0)) {
        pixFmt = PixelFormat::I0AL;
        memcpy(chroma, "I0AL", 4);
    } else {
        memcpy(chroma, "I420", 4);
    }

    // VLC passes the padded buffer size here; use the track's visible size.
    // Never call libvlc_media_player_get_media() here: stop() holds the same
    // player lock while waiting for this vout thread to finish (AB-BA deadlock).
    unsigned w = *width, h = *height, dw = 0, dh = 0;
    libvlc_media_t *media = nullptr;
    {
        QMutexLocker lock(&self->m_vmemMediaMutex);
        if (self->m_vmemMedia) {
            media = self->m_vmemMedia;
            libvlc_media_retain(media);
        }
    }
    if (media) {
        libvlc_media_track_t **tracks = nullptr;
        const unsigned n = libvlc_media_tracks_get(media, &tracks);
        const int current = self->m_videoEs.load();
        const libvlc_media_track_t *chosen = nullptr;
        for (unsigned i = 0; i < n; ++i) {
            const libvlc_media_track_t *t = tracks[i];
            if (t->i_type != libvlc_track_video || !t->video->i_width || !t->video->i_height)
                continue;
            if (!chosen)
                chosen = t;
            if (current >= 0 && t->i_id == current) {
                chosen = t;
                break;
            }
        }
        if (chosen) {
            w = chosen->video->i_width;
            h = chosen->video->i_height;
            dw = w;
            dh = h;
            if (chosen->video->i_sar_num && chosen->video->i_sar_den && chosen->video->i_sar_num != chosen->video->i_sar_den)
                dw = unsigned(double(w) * chosen->video->i_sar_num / chosen->video->i_sar_den + 0.5);
            if (chosen->video->i_orientation >= libvlc_video_orient_left_top) { // rotated 90/270
                std::swap(w, h);
                std::swap(dw, dh);
            }
        }
        if (n)
            libvlc_media_tracks_release(tracks, n);
        libvlc_media_release(media);
    }
    w = qBound(2u, (w + 1u) & ~1u, 16384u);
    h = qBound(2u, (h + 1u) & ~1u, 16384u);
    if (!dw || !dh) {
        dw = w;
        dh = h;
    }
    // Report the chosen dimensions back to libVLC so pitches/lines match *width/*height.
    *width = w;
    *height = h;
    const PlaneLayout layout = computePlaneLayout(pixFmt, w, h);
    // Allocate frame buffers outside m_frameMutex so GUI withFrame()/videoSize() never stall.
    QVector<FrameSlot> nextSlots;
    nextSlots.reserve(kFrameSlots);
    for (int i = 0; i < kFrameSlots; ++i) {
        auto buf = std::make_shared<FrameBuffer>();
        if (!buf->allocate(layout.totalBytes))
            return 0;
        buf->format = pixFmt;
        buf->width = w;
        buf->height = h;
        buf->displayWidth = dw;
        buf->displayHeight = dh;
        buf->pitchY = layout.pitchY;
        buf->pitchC = layout.pitchC;
        buf->bt709 = (w >= 1280 || h >= 720);
        nextSlots.push_back({std::move(buf), SlotState::Free, 0});
    }
    QVector<FrameSlot> oldSlots;
    std::shared_ptr<FrameBuffer> oldFront;
    {
        QMutexLocker lock(&self->m_frameMutex);
        self->m_pixelFormat = pixFmt;
        self->m_width = w;
        self->m_height = h;
        self->m_displayWidth = dw;
        self->m_displayHeight = dh;
        oldSlots = std::move(self->m_slots);
        self->m_slots = std::move(nextSlots);
        oldFront = std::move(self->m_frontFrame);
        self->m_frontSerial = 0;
        self->m_lastUnlocked = -1;
        self->m_nextSlot = 0;
        self->m_unlockSeq = 0;
    }
    // Release old frame buffers after unlocking m_frameMutex.
    oldFront.reset();
    oldSlots.clear();
    pitches[0] = layout.pitchY;
    pitches[1] = layout.pitchC;
    pitches[2] = layout.semiPlanar ? 0u : layout.pitchC;
    lines[0] = h;
    lines[1] = h / 2;
    lines[2] = layout.semiPlanar ? 0u : h / 2;
    QMetaObject::invokeMethod(self, [self] {
        const QSize sz = self->videoSize();
        if (self->m_visualActive && !sz.isEmpty()) {
            self->m_visualActive = false;
            emit self->visualizerChanged();
        }
        emit self->videoSizeChanged(sz);
    }, Qt::QueuedConnection);
    return kFrameSlots - 1;
}

void Player::vmemCleanup(void *opaque)
{
    auto *self = static_cast<Player *>(opaque);
    QVector<FrameSlot> oldSlots;
    std::shared_ptr<FrameBuffer> oldFront;
    {
        QMutexLocker lock(&self->m_frameMutex);
        self->m_width = self->m_height = self->m_displayWidth = self->m_displayHeight = 0;
        oldFront = std::move(self->m_frontFrame);
        self->m_frontSerial = 0;
        oldSlots = std::move(self->m_slots);
        self->m_lastUnlocked = -1;
        self->m_nextSlot = 0;
    }
    oldFront.reset();
    oldSlots.clear();
    QMetaObject::invokeMethod(self, [self] {
        emit self->videoSizeChanged(self->videoSize());
        emit self->frameReady();
    }, Qt::QueuedConnection);
}

void *Player::vmemLock(void *opaque, void **planes)
{
    auto *self = static_cast<Player *>(opaque);
    int pick = -1;
    bool needAlloc = false;
    PixelFormat pixFmt = PixelFormat::I420;
    unsigned w = 0, h = 0, dw = 0, dh = 0;
    PlaneLayout layout{};
    uchar *base = nullptr;

    {
        QMutexLocker lock(&self->m_frameMutex);
        const int n = self->m_slots.size();
        if (n == 0 || !self->m_width || !self->m_height) {
            planes[0] = planes[1] = planes[2] = nullptr;
            return nullptr;
        }
        // Prefer a Free slot not currently displayed as front and not held by GL/snapshot.
        for (int step = 0; step < n; ++step) {
            const int i = (self->m_nextSlot + step) % n;
            const auto &s = self->m_slots[i];
            if (s.state == SlotState::Free && s.buf && s.buf != self->m_frontFrame && s.buf.use_count() == 1) {
                pick = i;
                break;
            }
        }
        if (pick < 0) {
            for (int step = 0; step < n; ++step) {
                const int i = (self->m_nextSlot + step) % n;
                const auto &s = self->m_slots[i];
                if (s.state == SlotState::Free && s.buf != self->m_frontFrame) {
                    pick = i;
                    break;
                }
            }
        }
        if (pick < 0) {
            for (int step = 0; step < n; ++step) {
                const int i = (self->m_nextSlot + step) % n;
                if (self->m_slots[i].state == SlotState::Free) {
                    pick = i;
                    break;
                }
            }
        }
        pixFmt = self->m_pixelFormat;
        w = self->m_width;
        h = self->m_height;
        dw = self->m_displayWidth;
        dh = self->m_displayHeight;
        layout = computePlaneLayout(pixFmt, w, h);
        if (pick < 0 && n < kMaxFrameSlots) {
            // All existing slots are Locked or QueuedForDisplay; grow pool rather than aliasing.
            self->m_slots.push_back({{}, SlotState::Free, 0});
            pick = n;
        }
        if (pick < 0) {
            // Pool cap reached: only reuse an already-Queued slot (never a Locked one).
            for (int step = 0; step < n; ++step) {
                const int i = (self->m_nextSlot + step) % n;
                if (self->m_slots[i].state == SlotState::Queued && self->m_slots[i].buf != self->m_frontFrame) {
                    pick = i;
                    break;
                }
            }
        }
        if (pick < 0) {
            planes[0] = planes[1] = planes[2] = nullptr;
            return nullptr;
        }
        self->m_slots[pick].state = SlotState::Locked;
        self->m_nextSlot = (pick + 1) % self->m_slots.size();
        const auto &slot = self->m_slots[pick].buf;
        if (!slot || slot.use_count() > 1 || !slot->data)
            needAlloc = true;
        else
            base = slot->data;
    }

    if (needAlloc) {
        // Allocate and swap outside m_frameMutex so 4K alloc/memset/free never stalls GUI withFrame().
        auto fresh = std::make_shared<FrameBuffer>();
        if (!fresh->allocate(layout.totalBytes)) {
            QMutexLocker lock(&self->m_frameMutex);
            if (pick >= 0 && pick < self->m_slots.size() && self->m_slots[pick].state == SlotState::Locked)
                self->m_slots[pick].state = SlotState::Free;
            planes[0] = planes[1] = planes[2] = nullptr;
            return nullptr;
        }
        fresh->format = pixFmt;
        fresh->width = w;
        fresh->height = h;
        fresh->displayWidth = dw;
        fresh->displayHeight = dh;
        fresh->pitchY = layout.pitchY;
        fresh->pitchC = layout.pitchC;
        fresh->bt709 = (w >= 1280 || h >= 720);
        base = fresh->data;
        std::shared_ptr<FrameBuffer> displaced;
        {
            QMutexLocker lock(&self->m_frameMutex);
            if (pick < 0 || pick >= self->m_slots.size()) {
                planes[0] = planes[1] = planes[2] = nullptr;
                return nullptr;
            }
            displaced = std::move(self->m_slots[pick].buf);
            self->m_slots[pick].buf = std::move(fresh);
        }
        displaced.reset();
    }

    if (!base) {
        planes[0] = planes[1] = planes[2] = nullptr;
        return nullptr;
    }
    planes[0] = base;
    planes[1] = base + layout.yBytes;
    planes[2] = layout.semiPlanar ? nullptr : (base + layout.yBytes + layout.cBytes);
    return reinterpret_cast<void *>(uintptr_t(pick + 1));
}

void Player::vmemUnlock(void *opaque, void *picture, void *const *)
{
    auto *self = static_cast<Player *>(opaque);
    const uintptr_t tag = reinterpret_cast<uintptr_t>(picture);
    if (tag == 0)
        return;
    QMutexLocker lock(&self->m_frameMutex);
    const int idx = int(tag - 1);
    if (idx < 0 || idx >= self->m_slots.size())
        return;
    self->m_slots[idx].state = SlotState::Queued;
    self->m_slots[idx].unlockSeq = ++self->m_unlockSeq;
    self->m_lastUnlocked = idx;
}

void Player::vmemDisplay(void *opaque, void *picture)
{
    auto *self = static_cast<Player *>(opaque);
    const uintptr_t tag = reinterpret_cast<uintptr_t>(picture);
    bool published = false;
    {
        QMutexLocker lock(&self->m_frameMutex);
        const int idx = (tag >= 1 && int(tag - 1) < self->m_slots.size()) ? int(tag - 1) : self->m_lastUnlocked;
        if (idx >= 0 && idx < self->m_slots.size() && self->m_slots[idx].buf &&
            self->m_slots[idx].state != SlotState::Locked) {
            const quint64 displayedSeq = self->m_slots[idx].unlockSeq;
            self->m_frontFrame = self->m_slots[idx].buf;
            self->m_frontSerial = ++self->m_serial;
            self->m_slots[idx].state = SlotState::Free;
            // Reclaim any older Queued slots dropped by VLC before Display (e.g. seek/late frame drop)
            // so the pool never grows to 12x 4K buffers from skipped frames.
            for (int i = 0; i < self->m_slots.size(); ++i) {
                if (i != idx && self->m_slots[i].state == SlotState::Queued &&
                    self->m_slots[i].unlockSeq < displayedSeq)
                    self->m_slots[i].state = SlotState::Free;
            }
            if (self->m_lastUnlocked == idx)
                self->m_lastUnlocked = -1;
            published = true;
        }
    }
    // Coalesce: only queue a repaint if the previous one has been handled.
    if (published && !self->m_framePending.exchange(true)) {
        QMetaObject::invokeMethod(self, [self] {
            self->m_framePending = false;
            emit self->frameReady();
        }, Qt::QueuedConnection);
    }
}

void Player::clearVideoFrame()
{
    bool hadVideo = false;
    QVector<std::shared_ptr<FrameBuffer>> oldNative;
    std::shared_ptr<FrameBuffer> oldFront;
    {
        QMutexLocker lock(&m_frameMutex);
        hadVideo = (m_width > 0 && m_height > 0);
        m_width = m_height = m_displayWidth = m_displayHeight = 0;
        oldFront = std::move(m_frontFrame);
        m_frontSerial = 0;
        oldNative = std::move(m_nativeSlots);
        m_nativeSlotIdx = 0;
    }
    oldFront.reset();
    oldNative.clear();
    if (hadVideo) {
        emit videoSizeChanged(QSize());
        emit frameReady();
    }
}

void Player::publishFrame(const NativeVideoPlayer::FrameData &fd)
{
    if (!fd.planes[0] || !fd.planes[1] || fd.width < 2 || fd.height < 2)
        return;

    PixelFormat pixFmt = PixelFormat::I420;
    switch (fd.format) {
    case NativeVideoPlayer::PixelFmt::I420:
        pixFmt = PixelFormat::I420;
        break;
    case NativeVideoPlayer::PixelFmt::NV12:
        pixFmt = PixelFormat::NV12;
        break;
    case NativeVideoPlayer::PixelFmt::P010:
        pixFmt = PixelFormat::P010;
        break;
    case NativeVideoPlayer::PixelFmt::I0AL:
        pixFmt = PixelFormat::I0AL;
        break;
    }

    const unsigned w = qBound(2u, fd.width & ~1u, 16384u);
    const unsigned h = qBound(2u, fd.height & ~1u, 16384u);
    const unsigned dw = qBound(2u, fd.displayWidth ? fd.displayWidth : w, 16384u);
    const unsigned dh = qBound(2u, fd.displayHeight ? fd.displayHeight : h, 16384u);
    const PlaneLayout layout = computePlaneLayout(pixFmt, w, h);
    const unsigned bpp = (pixFmt == PixelFormat::P010 || pixFmt == PixelFormat::I0AL) ? 2u : 1u;

    // Acquire or allocate a 32-byte-aligned slot outside m_frameMutex so GL never stalls.
    static constexpr int kNativePool = 3;
    std::shared_ptr<FrameBuffer> buf;
    {
        QMutexLocker lock(&m_frameMutex);
        if (m_nativeSlots.size() < kNativePool)
            m_nativeSlots.resize(kNativePool);
        for (int step = 0; step < kNativePool; ++step) {
            const int i = (m_nativeSlotIdx + step) % kNativePool;
            auto &slot = m_nativeSlots[i];
            if (slot && slot != m_frontFrame && slot.use_count() == 1 && slot->bytes == layout.totalBytes) {
                buf = slot;
                m_nativeSlotIdx = (i + 1) % kNativePool;
                break;
            }
        }
    }
    if (!buf) {
        buf = std::make_shared<FrameBuffer>();
        if (!buf->allocate(layout.totalBytes))
            return;
    }
    buf->format = pixFmt;
    buf->width = w;
    buf->height = h;
    buf->displayWidth = dw;
    buf->displayHeight = dh;
    buf->pitchY = layout.pitchY;
    buf->pitchC = layout.pitchC;
    buf->bt709 = fd.bt709;

    auto copyPlane = [](uchar *dst, unsigned dstPitch, const uint8_t *src, int srcStride, unsigned rowBytes,
                        unsigned rows) {
        if (!dst || !src || srcStride <= 0)
            return;
        const size_t copyBytes = std::min<size_t>(rowBytes, std::min<size_t>(dstPitch, size_t(srcStride)));
        if (unsigned(srcStride) == dstPitch && copyBytes == dstPitch) {
            std::memcpy(dst, src, size_t(dstPitch) * rows);
        } else {
            for (unsigned y = 0; y < rows; ++y)
                std::memcpy(dst + size_t(y) * dstPitch, src + size_t(y) * size_t(srcStride), copyBytes);
        }
    };

    uchar *base = buf->data;
    copyPlane(base, layout.pitchY, fd.planes[0], fd.linesize[0], w * bpp, h);
    if (layout.semiPlanar) {
        copyPlane(base + layout.yBytes, layout.pitchC, fd.planes[1], fd.linesize[1], w * bpp, h / 2u);
    } else if (fd.planes[2]) {
        copyPlane(base + layout.yBytes, layout.pitchC, fd.planes[1], fd.linesize[1], (w / 2u) * bpp, h / 2u);
        copyPlane(base + layout.yBytes + layout.cBytes, layout.pitchC, fd.planes[2], fd.linesize[2], (w / 2u) * bpp,
                  h / 2u);
    }

    bool sizeChanged = false;
    std::shared_ptr<FrameBuffer> displaced;
    {
        QMutexLocker lock(&m_frameMutex);
        if (m_nativeSlots.size() < kNativePool)
            m_nativeSlots.resize(kNativePool);
        sizeChanged = (m_displayWidth != dw || m_displayHeight != dh || m_width == 0 || m_height == 0);
        m_pixelFormat = pixFmt;
        m_width = w;
        m_height = h;
        m_displayWidth = dw;
        m_displayHeight = dh;
        m_frontFrame = buf;
        m_frontSerial = ++m_serial;
        // Keep buf cached in the pool so subsequent frames avoid allocation.
        bool stored = false;
        for (const auto &s : m_nativeSlots) {
            if (s == buf) {
                stored = true;
                break;
            }
        }
        if (!stored) {
            const int idx = m_nativeSlotIdx % kNativePool;
            displaced = std::move(m_nativeSlots[idx]);
            m_nativeSlots[idx] = std::move(buf);
            m_nativeSlotIdx = (idx + 1) % kNativePool;
        }
    }
    displaced.reset();

    if (sizeChanged) {
        QMetaObject::invokeMethod(
            this,
            [this, sz = QSize(int(dw), int(dh))] {
                if (m_visualActive && !sz.isEmpty()) {
                    m_visualActive = false;
                    emit visualizerChanged();
                }
                emit videoSizeChanged(sz);
            },
            Qt::QueuedConnection);
    }
    if (!m_framePending.exchange(true)) {
        QMetaObject::invokeMethod(
            this,
            [this] {
                m_framePending = false;
                emit frameReady();
            },
            Qt::QueuedConnection);
    }
}

void Player::withFrame(const std::function<void(const Frame &)> &fn) const
{
    std::shared_ptr<FrameBuffer> buf;
    quint64 serial = 0;
    unsigned dw = 0, dh = 0;
    {
        QMutexLocker lock(&m_frameMutex);
        buf = m_frontFrame;
        serial = m_frontSerial;
        dw = m_displayWidth;
        dh = m_displayHeight;
    }
    if (!buf || !buf->data || buf->width == 0 || buf->height == 0 || serial == 0)
        return;
    const PlaneLayout layout = computePlaneLayout(buf->format, buf->width, buf->height);
    const uchar *base = buf->data;
    const Frame frame{buf->format,
                      {base, base + layout.yBytes, layout.semiPlanar ? nullptr : (base + layout.yBytes + layout.cBytes)},
                      {int(buf->pitchY), int(buf->pitchC), layout.semiPlanar ? 0 : int(buf->pitchC)},
                      QSize(int(buf->width), int(buf->height)),
                      QSize(int(dw ? dw : buf->displayWidth), int(dh ? dh : buf->displayHeight)),
                      serial,
                      buf->bt709};
    fn(frame);
}

QSize Player::videoSize() const
{
    QMutexLocker lock(&m_frameMutex);
    return QSize(int(m_displayWidth), int(m_displayHeight));
}

QImage Player::snapshot() const
{
    QImage out;
    withFrame([&](const Frame &f) {
        // Limited-range YUV to RGB (BT.709 for HD, BT.601 otherwise), 16.16 fixed point.
        const int rv = f.bt709 ? 117504 : 104597, gu = f.bt709 ? 13954 : 25675, gv = f.bt709 ? 34903 : 53279,
                  bu = f.bt709 ? 138453 : 132201;
        QImage img(f.size, QImage::Format_RGB32);
        for (int y = 0; y < f.size.height(); ++y) {
            const uchar *py = f.planes[0] + y * f.pitches[0];
            const uchar *p1 = f.planes[1] + (y / 2) * f.pitches[1];
            const uchar *p2 = f.planes[2] ? (f.planes[2] + (y / 2) * f.pitches[2]) : nullptr;
            auto *dst = reinterpret_cast<QRgb *>(img.scanLine(y));
            for (int x = 0; x < f.size.width(); ++x) {
                int yv = 0, uv = 128, vv = 128;
                switch (f.format) {
                case PixelFormat::I420:
                    yv = py[x];
                    uv = p1[x / 2];
                    vv = p2[x / 2];
                    break;
                case PixelFormat::NV12:
                    yv = py[x];
                    uv = p1[(x / 2) * 2];
                    vv = p1[(x / 2) * 2 + 1];
                    break;
                case PixelFormat::P010: {
                    const auto *y16 = reinterpret_cast<const quint16 *>(py);
                    const auto *c16 = reinterpret_cast<const quint16 *>(p1);
                    yv = y16[x] >> 8;
                    uv = c16[(x / 2) * 2] >> 8;
                    vv = c16[(x / 2) * 2 + 1] >> 8;
                    break;
                }
                case PixelFormat::I0AL: {
                    const auto *y16 = reinterpret_cast<const quint16 *>(py);
                    const auto *u16 = reinterpret_cast<const quint16 *>(p1);
                    const auto *v16 = reinterpret_cast<const quint16 *>(p2);
                    yv = y16[x] >> 2;
                    uv = u16[x / 2] >> 2;
                    vv = v16[x / 2] >> 2;
                    break;
                }
                }
                const int c = (yv - 16) * 76309, d = uv - 128, e = vv - 128;
                dst[x] = qRgb(qBound(0, (c + rv * e + 32768) >> 16, 255),
                              qBound(0, (c - gu * d - gv * e + 32768) >> 16, 255),
                              qBound(0, (c + bu * d + 32768) >> 16, 255));
            }
        }
        out = f.displaySize == f.size ? img
                                      : img.scaled(f.displaySize, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    });
    return out;
}
