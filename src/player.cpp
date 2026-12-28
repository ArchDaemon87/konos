#include "player.h"
#include "audiospectrum.h"
#include "disc.h"
#include "library.h"
#include "nativeaudio.h"
#include "prefs.h"
#include "subtitlecues.h"
#include "version.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>
#include <QTime>
#include <QUrl>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/log.h>
}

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

namespace {

constexpr int kNativeExtSubBase = 10000;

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

// ---------------------------------------------------------------------------
// Player lifecycle

Player::Player(QObject *parent) : QObject(parent)
{
    m_volume = prefs().integer("audio/volume");
    m_muted = prefs().flag("audio/muted");
    m_rate = prefs().get("playback/speed").toFloat();
    m_deinterlace = prefs().string("video/deinterlace");
    applyDiagnostics();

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
            m_nativeSubTrack = -1;
            m_nativeSubKey.clear();
            emit tracksChanged();
        }
        emit frameReady();
    });

    // Native audio engine (FFmpeg 9 + PipeWire + NativeAudioDsp).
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

    // Native video & stream engine (FFmpeg 9 + VA-API + PipeWire + libass + live recorder).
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
    connect(m_nativeVideo, &NativeVideoPlayer::recordingChanged, this, [this](bool rec) {
        if (!m_useNativeVideo || m_recording == rec)
            return;
        m_recording = rec;
        emit recordingChanged(rec);
    });
    connect(m_nativeVideo, &NativeVideoPlayer::errorOccurred, this, [this](const QString &msg) {
        if (!m_useNativeVideo)
            return;
        m_error = msg;
        emit errorOccurred(msg);
    });

    // Native optical disc engine (Audio CD via libcdio, DVD via libdvdnav, Blu-ray via libbluray).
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
}

Player::~Player()
{
    m_acceptFrames.store(false, std::memory_order_release);
    setPcmTap({});
    if (m_nativeDisc) {
        m_nativeDisc->setFrameCallback({});
        delete m_nativeDisc;
        m_nativeDisc = nullptr;
    }
    if (m_nativeVideo) {
        m_nativeVideo->setFrameCallback({});
        delete m_nativeVideo;
        m_nativeVideo = nullptr;
    }
    if (m_nativeAudio) {
        delete m_nativeAudio;
        m_nativeAudio = nullptr;
    }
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

QString Player::title() const
{
    if (Disc::isDiscLocation(m_location))
        return m_title.isEmpty() ? Disc::displayName(m_location) : m_title;
    if (!m_title.isEmpty())
        return m_title;
    if (m_location.isEmpty())
        return {};
    const QUrl url(m_location);
    if (url.isValid() && !url.scheme().isEmpty() && url.scheme() != QLatin1String("file"))
        return m_location;
    return QFileInfo(url.isLocalFile() ? url.toLocalFile() : m_location).fileName();
}

bool Player::hasVideo() const
{
    QMutexLocker lock(&m_frameMutex);
    return m_width > 0 && m_height > 0;
}

bool Player::isHwDecoding() const
{
    if (m_useNativeDisc && m_nativeDisc)
        return m_nativeDisc->isHwDecoding();
    if (m_useNativeVideo && m_nativeVideo)
        return m_nativeVideo->isHwDecoding();
    return false;
}

void Player::setAllow10Bit(bool allow)
{
    m_allow10Bit.store(allow, std::memory_order_relaxed);
    if (m_nativeVideo)
        m_nativeVideo->setAllow10Bit(allow);
    if (m_nativeDisc)
        m_nativeDisc->setAllow10Bit(allow);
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

// ---------------------------------------------------------------------------
// Engine routing & transport

bool Player::canUseNativeDisc(const QString &location) const
{
    return !location.isEmpty() && NativeDiscPlayer::canHandle(location);
}

bool Player::canUseNativeAudio(const QString &location) const
{
    if (location.isEmpty() || m_recording || Disc::isDiscLocation(location))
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

void Player::applyDiagnostics()
{
    if (!prefs().flag("diag/developer")) {
        av_log_set_level(AV_LOG_ERROR);
        return;
    }
    switch (prefs().integer("diag/logLevel")) {
    case 0:
        av_log_set_level(AV_LOG_ERROR);
        break;
    case 1:
        av_log_set_level(AV_LOG_WARNING);
        break;
    case 2:
        av_log_set_level(AV_LOG_INFO);
        break;
    default:
        av_log_set_level(AV_LOG_VERBOSE);
        break;
    }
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

    QStringList searchDirs;
    const QDir videoDir = fi.absoluteDir();
    searchDirs << videoDir.absolutePath();
    for (const QString &rel : {QStringLiteral("Subtitles"), QStringLiteral("Subs"), QStringLiteral("subtitles"),
                               QStringLiteral("subs")}) {
        const QString d = videoDir.filePath(rel);
        if (QFileInfo(d).isDir())
            searchDirs << d;
    }
    const QString extra = prefs().string("subs/paths").trimmed();
    if (!extra.isEmpty()) {
        for (QString part : extra.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            part = part.trimmed();
            if (part.isEmpty())
                continue;
            const QString d = QDir::isAbsolutePath(part) ? part : videoDir.filePath(part);
            if (QFileInfo(d).isDir() && !searchDirs.contains(d))
                searchDirs << d;
        }
    }
    const QString savedSubsDir =
        QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/subtitles");
    if (QFileInfo(savedSubsDir).isDir() && !searchDirs.contains(savedSubsDir))
        searchDirs << savedSubsDir;

    // Fuzziness levels (matching Settings → Subtitles):
    //   1 = Any subtitle in the folder
    //   2 = File name contains the video title
    //   3 = Video title with extra characters (e.g. .en, _forced, -sdh)
    //   4 = Exact video title match
    for (const QString &dirPath : searchDirs) {
        const QDir dir(dirPath);
        for (const QFileInfo &sub : dir.entryInfoList(kSubExts, QDir::Files | QDir::Readable, QDir::Name)) {
            const QString subBase = sub.completeBaseName();
            bool match = false;
            switch (fuzzy) {
            case 1:
                match = true;
                break;
            case 2:
                match = subBase.contains(base, Qt::CaseInsensitive);
                break;
            case 3:
                match = subBase.compare(base, Qt::CaseInsensitive) == 0 ||
                        subBase.startsWith(base + QLatin1Char('.'), Qt::CaseInsensitive) ||
                        subBase.startsWith(base + QLatin1Char('_'), Qt::CaseInsensitive) ||
                        subBase.startsWith(base + QLatin1Char('-'), Qt::CaseInsensitive) ||
                        subBase.startsWith(base + QLatin1Char(' '), Qt::CaseInsensitive);
                break;
            case 4:
                match = subBase.compare(base, Qt::CaseInsensitive) == 0;
                break;
            }
            if (match && !m_nativeExternalSubs.contains(sub.absoluteFilePath()))
                m_nativeExternalSubs.append(sub.absoluteFilePath());
        }
    }
}

QString Player::makeRecordingPath() const
{
    const QString recDir = prefs().string("record/dir");
    QDir().mkpath(recDir);
    return recDir + QLatin1Char('/') + QFileInfo(title()).completeBaseName() + QLatin1Char(' ') +
           QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd hh.mm.ss")) + QStringLiteral(".ts");
}

void Player::open(const QString &location, qint64 startMs, bool startPaused)
{
    if (location.isEmpty())
        return;

    m_openGen.fetch_add(1, std::memory_order_acq_rel);
    const bool newItem = location != m_location;
    if (newItem) {
        m_nativeExternalSubs.clear();
        m_subDelay = 0;
        m_subSpeed = 1.0f;
        m_subDuration = 0.0f;
        m_audioDelay = 0;
    }

    m_nativeSubTrack = -1;
    m_nativeOverlaySubTrack = -1;
    m_nativeSubKey.clear();
    m_location = location;
    m_title.clear();
    m_artist.clear();
    m_album.clear();
    m_artwork.clear();
    m_length = 0;
    m_lastTime = std::max<qint64>(0, startMs);
    setInMenu(false);

    if (canUseNativeDisc(location)) {
        if (m_useNativeAudio) {
            m_useNativeAudio = false;
            m_nativeAudio->stop();
        }
        if (m_useNativeVideo) {
            m_useNativeVideo = false;
            m_nativeVideo->stop();
        }
        const bool isCdda = location.startsWith(QLatin1String("cdda://"));
        m_useNativeDisc = true;
        m_acceptFrames.store(!isCdda, std::memory_order_release);
        clearVideoFrame();

        const bool prevVis = m_visualActive;
        m_visualActive = isCdda && !m_visualizer.isEmpty();
        m_nativeDisc->setVolume(m_volume);
        m_nativeDisc->setMuted(m_muted);
        m_nativeDisc->setRate(m_rate);
        m_nativeDisc->setAudioDelay(m_audioDelay);
        m_nativeDisc->setDeinterlace(m_deinterlace);
        m_nativeDisc->setAllow10Bit(m_allow10Bit.load(std::memory_order_relaxed));
        emit mediaChanged();
        if (prevVis != m_visualActive)
            emit visualizerChanged();
        m_nativeDisc->open(location, isCdda ? startMs : 0, startPaused);
        return;
    }

    if (canUseNativeAudio(location)) {
        if (m_useNativeDisc) {
            m_useNativeDisc = false;
            m_nativeDisc->stop();
        }
        if (m_useNativeVideo) {
            m_useNativeVideo = false;
            m_nativeVideo->stop();
        }
        m_useNativeAudio = true;
        m_acceptFrames.store(false, std::memory_order_release);
        clearVideoFrame();

        const bool prevVis = m_visualActive;
        m_visualActive = !m_visualizer.isEmpty();
        m_nativeAudio->setVolume(m_volume);
        m_nativeAudio->setMuted(m_muted);
        m_nativeAudio->setRate(m_rate);
        emit mediaChanged();
        if (prevVis != m_visualActive)
            emit visualizerChanged();
        m_nativeAudio->open(location, startMs, startPaused);
        return;
    }

    // All local video, capture devices (v4l2://, pulse://), adaptive/network streams,
    // and recorded audio run natively on NativeVideoPlayer.
    if (m_useNativeDisc) {
        m_useNativeDisc = false;
        m_nativeDisc->stop();
    }
    if (m_useNativeAudio) {
        m_useNativeAudio = false;
        m_nativeAudio->stop();
    }
    m_useNativeVideo = true;
    m_acceptFrames.store(true, std::memory_order_release);
    clearVideoFrame();
    discoverNativeExternalSubs(location);

    const bool prevVis = m_visualActive;
    m_visualActive = false;
    m_nativeVideo->setVolume(m_volume);
    m_nativeVideo->setMuted(m_muted);
    m_nativeVideo->setRate(m_rate);
    m_nativeVideo->setAudioDelay(m_audioDelay);
    m_nativeVideo->setDeinterlace(m_deinterlace);
    m_nativeVideo->setAllow10Bit(m_allow10Bit.load(std::memory_order_relaxed));
    if (m_recording) {
        m_recordPath = makeRecordingPath();
        m_nativeVideo->setRecording(true, m_recordPath);
    } else {
        m_nativeVideo->setRecording(false);
    }
    emit mediaChanged();
    if (prevVis != m_visualActive)
        emit visualizerChanged();
    m_nativeVideo->open(location, startMs, startPaused);
}

void Player::restart()
{
    if (m_location.isEmpty())
        return;
    const bool videoDisc = m_useNativeDisc && !m_location.startsWith(QLatin1String("cdda://"));
    const qint64 at = videoDisc ? 0 : time();
    const bool paused = (m_state == Paused);
    open(m_location, at, paused);
}

void Player::reinitialize()
{
    applyDiagnostics();
    const bool wasActive = (m_state == Playing || m_state == Opening || m_state == Buffering || m_state == Paused);
    if (wasActive && !m_location.isEmpty())
        restart();
}

void Player::play()
{
    if (m_useNativeAudio)
        m_nativeAudio->play();
    else if (m_useNativeVideo)
        m_nativeVideo->play();
    else if (m_useNativeDisc)
        m_nativeDisc->play();
}

void Player::pause()
{
    if (m_useNativeAudio)
        m_nativeAudio->pause();
    else if (m_useNativeVideo)
        m_nativeVideo->pause();
    else if (m_useNativeDisc)
        m_nativeDisc->pause();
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
    m_acceptFrames.store(false, std::memory_order_release);
    m_openGen.fetch_add(1, std::memory_order_acq_rel);
    m_nativeSubTrack = -1;
    m_nativeOverlaySubTrack = -1;
    m_nativeSubKey.clear();
    if (m_recording) {
        m_recording = false;
        if (m_nativeVideo)
            m_nativeVideo->setRecording(false);
        emit recordingChanged(false);
    }
    if (m_useNativeAudio)
        m_nativeAudio->stop();
    else if (m_useNativeVideo) {
        m_nativeVideo->stop();
        clearVideoFrame();
    } else if (m_useNativeDisc) {
        m_nativeDisc->stop();
        clearVideoFrame();
    }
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
    return m_lastTime;
}

float Player::position() const
{
    return m_length > 0 ? float(time()) / float(m_length) : 0.0f;
}

bool Player::isSeekable() const
{
    if (m_useNativeAudio)
        return m_nativeAudio->isSeekable() || (m_state == Paused && m_length > 0);
    if (m_useNativeVideo)
        return m_nativeVideo->isSeekable() || (m_state == Paused && m_length > 0);
    if (m_useNativeDisc)
        return m_nativeDisc->isSeekable() || (m_state == Paused && m_length > 0);
    return false;
}

void Player::seek(qint64 ms)
{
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
    else if (m_useNativeDisc)
        m_nativeDisc->seek(ms);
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
    emit rateChanged(m_rate);
}

// ---------------------------------------------------------------------------
// Tracks, subtitles, audio devices

QList<Player::Track> Player::audioTracks() const
{
    if (!m_useNativeVideo && !m_useNativeDisc)
        return {};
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

QList<Player::Track> Player::videoTracks() const
{
    if (!m_useNativeVideo && !m_useNativeDisc)
        return {};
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

QList<Player::Track> Player::subtitleTracks() const
{
    QList<Track> out;
    const auto list = subtitleTrackList();
    if (!list.isEmpty()) {
        out.append({-1, tr("None")});
        for (const SubtitleTrack &st : list)
            out.append({st.id, st.name});
    }
    return out;
}

QList<Player::SubtitleTrack> Player::subtitleTrackList() const
{
    if (!m_useNativeVideo && !m_useNativeDisc)
        return {};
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
    }
    return out;
}

int Player::audioTrack() const
{
    if (m_useNativeVideo)
        return m_nativeVideo->audioTrack();
    if (m_useNativeDisc)
        return m_nativeDisc->audioTrack();
    return m_useNativeAudio ? 0 : -1;
}

int Player::videoTrack() const
{
    if (m_useNativeVideo)
        return m_nativeVideo->videoTrack();
    if (m_useNativeDisc)
        return m_nativeDisc->videoTrack();
    return -1;
}

int Player::subtitleTrack() const
{
    if (m_useNativeDisc)
        return m_nativeDisc->subtitleTrack();
    if (m_nativeOverlaySubTrack >= 0)
        return m_nativeOverlaySubTrack;
    if (m_nativeSubTrack >= 0)
        return m_nativeSubTrack;
    return -1;
}

void Player::setAudioTrack(int id)
{
    if (m_useNativeVideo)
        m_nativeVideo->setAudioTrack(id);
    else if (m_useNativeDisc)
        m_nativeDisc->setAudioTrack(id);
}

void Player::setVideoTrack(int id)
{
    if (m_useNativeVideo)
        m_nativeVideo->setVideoTrack(id);
    else if (m_useNativeDisc)
        m_nativeDisc->setVideoTrack(id);
}

bool Player::tryActivateNativeSubtitle(int id)
{
    if (id < 0 || !m_useNativeVideo || m_location.isEmpty())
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

    bool isBitmap = false;
    bool isStyledAss = chosen->external && (chosen->file.endsWith(QLatin1String(".ass"), Qt::CaseInsensitive) ||
                                            chosen->file.endsWith(QLatin1String(".ssa"), Qt::CaseInsensitive));
    if (!chosen->external) {
        for (const NativeVideoPlayer::StreamTrack &st : m_nativeVideo->tracks()) {
            if (st.type == 2 && st.id == id) {
                isBitmap = st.isBitmapSubtitle;
                if (st.codec == QLatin1String("ASS") || st.codec == QLatin1String("SSA"))
                    isStyledAss = true;
                embeddedIndex = st.subtitleIndex >= 0 ? st.subtitleIndex : embeddedIndex;
                break;
            }
        }
    }

    if (isBitmap || (isStyledAss && fx().data().subEmbeddedStyle && NativeSubtitleRenderer::hasLibass())) {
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

    if (isBitmap)
        return false;

    const QString key = chosen->external ? chosen->file : SubtitleCues::embeddedKey(m_location, embeddedIndex);
    if (key.isEmpty() || SubtitleCues::instance().state(key) == SubtitleCues::Failed)
        return false;

    m_nativeOverlaySubTrack = -1;
    m_nativeVideo->clearSubtitleOverlay();
    m_nativeSubTrack = id;
    m_nativeSubKey = key;
    emit frameReady();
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
    if (wasNative)
        emit frameReady();
    emit tracksChanged();
}

bool Player::addSubtitleFile(const QString &path)
{
    if (!m_useNativeVideo || !QFileInfo::exists(path))
        return false;
    const QString abs = QFileInfo(path).absoluteFilePath();
    int idx = m_nativeExternalSubs.indexOf(abs);
    if (idx < 0) {
        idx = m_nativeExternalSubs.size();
        m_nativeExternalSubs.append(abs);
    }
    setSubtitleTrack(kNativeExtSubBase + idx);
    return true;
}

bool Player::addAudioFile(const QString &)
{
    return false;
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

void Player::setAudioDelay(qint64 ms)
{
    m_audioDelay = ms;
    if (m_nativeVideo)
        m_nativeVideo->setAudioDelay(ms);
    if (m_nativeDisc)
        m_nativeDisc->setAudioDelay(ms);
}

void Player::setSubtitleDelay(qint64 ms)
{
    m_subDelay = ms;
    if (isNativeSubtitleActive())
        emit frameReady();
}

void Player::setSubtitleSpeed(float factor)
{
    m_subSpeed = factor;
    if (isNativeSubtitleActive())
        emit frameReady();
}

void Player::setSubtitleDurationFactor(float factor)
{
    m_subDuration = factor;
    if (isNativeSubtitleActive())
        emit frameReady();
}

void Player::setSubtitleMargin(int)
{
    if (isNativeSubtitleActive())
        emit frameReady();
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
    m_visualActive = hasMedia() && !m_location.isEmpty() && !m_visualizer.isEmpty() && isAudioOnlyMedia(m_location);
    emit visualizerChanged();
}

QList<Player::AudioDevice> Player::audioDevices() const
{
    QList<AudioDevice> out;
    out.append({QString(), tr("Automatic")});
    for (const auto &[id, name] : PipeWireOut::listDevices())
        out.append({id, name});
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
    return prefs().string("audio/device");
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
}

int Player::stereoMode() const
{
    if (m_useNativeAudio)
        return m_nativeAudio->stereoMode();
    if (m_useNativeVideo)
        return m_nativeVideo->stereoMode();
    if (m_useNativeDisc)
        return m_nativeDisc->stereoMode();
    return StereoNormal;
}

void Player::setStereoMode(int mode)
{
    if (mode < 1 || mode > 5)
        mode = StereoNormal;
    prefs().set("audio/stereoMode", mode);
    if (m_nativeAudio)
        m_nativeAudio->setStereoMode(mode);
    if (m_nativeVideo)
        m_nativeVideo->setStereoMode(mode);
    if (m_nativeDisc)
        m_nativeDisc->setStereoMode(mode);
}

void Player::setDeinterlace(const QString &mode)
{
    m_deinterlace = mode;
    prefs().set("video/deinterlace", mode);
    if (m_nativeVideo)
        m_nativeVideo->setDeinterlace(mode);
    if (m_nativeDisc)
        m_nativeDisc->setDeinterlace(mode);
}

void Player::setRecording(bool on)
{
    if (on == m_recording)
        return;
    if (on && m_useNativeDisc)
        return;
    m_recording = on;
    if (m_useNativeVideo) {
        if (on) {
            m_recordPath = makeRecordingPath();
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

void Player::applyEffects(Effects::Group group)
{
    if (m_useNativeAudio) {
        if (group == Effects::Equalizer || group == Effects::AudioFilters)
            m_nativeAudio->markFiltersDirty();
        return;
    }
    if (m_useNativeDisc) {
        if (group == Effects::Equalizer || group == Effects::AudioFilters)
            m_nativeDisc->markFiltersDirty();
        else
            emit frameReady();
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
                tryActivateNativeSubtitle(id);
                emit frameReady();
            }
            break;
        }
    }
}

// ---------------------------------------------------------------------------
// Discs, titles, chapters

bool Player::isDisc() const { return Disc::isDiscLocation(m_location); }

void Player::navigate(Nav nav)
{
    if (m_useNativeDisc)
        m_nativeDisc->navigate(static_cast<NativeDiscPlayer::Nav>(int(nav)));
}

bool Player::discMenu()
{
    return m_useNativeDisc && m_nativeDisc->discMenu();
}

void Player::pointerOnVideo(QPointF framePos, bool click)
{
    if (!m_inMenu || !m_useNativeDisc)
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
    const double dx = framePos.x() * double(sw) / double(fw);
    const double dy = framePos.y() * double(sh) / double(fh);
    m_nativeDisc->pointerOnVideo(QPointF(dx, dy), click);
}

QList<Player::Track> Player::titles() const
{
    QList<Track> out;
    if (m_useNativeDisc) {
        for (const auto &t : m_nativeDisc->titles())
            out.append({t.id, t.name});
    }
    return out;
}

int Player::currentTitle() const
{
    return m_useNativeDisc ? m_nativeDisc->currentTitle() : -1;
}

void Player::setTitle(int index)
{
    if (m_useNativeDisc)
        m_nativeDisc->setTitle(index);
}

QList<Player::Track> Player::chapters() const
{
    QList<Track> out;
    if (!m_useNativeVideo && !m_useNativeDisc)
        return out;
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

QList<Player::Chapter> Player::chapterList() const
{
    QList<Chapter> out;
    if ((!m_useNativeVideo && !m_useNativeDisc) || m_inMenu)
        return out;
    const auto list = m_useNativeDisc ? m_nativeDisc->chapters() : m_nativeVideo->chapters();
    for (const auto &c : list)
        out.append({c.id, c.name, c.startMs});
    return out;
}

int Player::currentChapter() const
{
    if (m_useNativeVideo)
        return m_nativeVideo->currentChapter();
    if (m_useNativeDisc)
        return m_nativeDisc->currentChapter();
    return -1;
}

void Player::setChapter(int index)
{
    if (m_useNativeVideo)
        m_nativeVideo->setChapter(index);
    else if (m_useNativeDisc)
        m_nativeDisc->setChapter(index);
}

bool Player::nextChapter()
{
    if (!m_useNativeVideo && !m_useNativeDisc)
        return false;
    const auto list = m_useNativeDisc ? m_nativeDisc->chapters() : m_nativeVideo->chapters();
    const int cur = m_useNativeDisc ? m_nativeDisc->currentChapter() : m_nativeVideo->currentChapter();
    if (list.size() < 2 || cur + 1 >= list.size())
        return false;
    setChapter(cur + 1);
    return true;
}

bool Player::previousChapter()
{
    if (!m_useNativeVideo && !m_useNativeDisc)
        return false;
    const auto list = m_useNativeDisc ? m_nativeDisc->chapters() : m_nativeVideo->chapters();
    const int cur = m_useNativeDisc ? m_nativeDisc->currentChapter() : m_nativeVideo->currentChapter();
    if (list.size() < 2 || cur <= 0)
        return false;
    setChapter(cur - 1);
    return true;
}

// ---------------------------------------------------------------------------
// Native FFmpeg 9 module & filter introspection

QList<QPair<QString, QString>> Player::filterModules(bool audio)
{
    QList<QPair<QString, QString>> out;
    void *iter = nullptr;
    const AVMediaType want = audio ? AVMEDIA_TYPE_AUDIO : AVMEDIA_TYPE_VIDEO;
    while (const AVFilter *f = av_filter_iterate(&iter)) {
        if (!f->name)
            continue;
        if (avfilter_filter_pad_count(f, 0) > 0 && avfilter_pad_get_type(f->inputs, 0) == want) {
            out.append({QString::fromUtf8(f->name),
                        f->description ? QString::fromUtf8(f->description) : QString()});
        }
    }
    std::sort(out.begin(), out.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    return out;
}

QList<Player::EngineModule> Player::engineModules()
{
    QList<EngineModule> out;
    void *iter = nullptr;
    while (const AVCodec *c = av_codec_iterate(&iter)) {
        if (!av_codec_is_decoder(c) || !c->name)
            continue;
        const QString cat = c->type == AVMEDIA_TYPE_VIDEO      ? QStringLiteral("video decoder")
                            : c->type == AVMEDIA_TYPE_AUDIO    ? QStringLiteral("audio decoder")
                            : c->type == AVMEDIA_TYPE_SUBTITLE ? QStringLiteral("subtitle decoder")
                                                               : QStringLiteral("decoder");
        out.append({QString::fromUtf8(c->name), cat, c->long_name ? QString::fromUtf8(c->long_name) : QString()});
    }
    iter = nullptr;
    while (const AVInputFormat *d = av_demuxer_iterate(&iter)) {
        if (!d->name)
            continue;
        out.append({QString::fromUtf8(d->name), QStringLiteral("demuxer"),
                    d->long_name ? QString::fromUtf8(d->long_name) : QString()});
    }
    iter = nullptr;
    while (const AVFilter *f = av_filter_iterate(&iter)) {
        if (!f->name)
            continue;
        QString cat = QStringLiteral("filter");
        if (avfilter_filter_pad_count(f, 0) > 0) {
            const AVMediaType mt = avfilter_pad_get_type(f->inputs, 0);
            if (mt == AVMEDIA_TYPE_AUDIO)
                cat = QStringLiteral("audio filter");
            else if (mt == AVMEDIA_TYPE_VIDEO)
                cat = QStringLiteral("video filter");
        }
        out.append({QString::fromUtf8(f->name), cat, f->description ? QString::fromUtf8(f->description) : QString()});
    }
    return out;
}

QString Player::engineSummary()
{
    QStringList parts;
    parts << QStringLiteral("FFmpeg (libavformat %1.%2 · libavcodec %3.%4)")
                 .arg(AV_VERSION_MAJOR(avformat_version()))
                 .arg(AV_VERSION_MINOR(avformat_version()))
                 .arg(AV_VERSION_MAJOR(avcodec_version()))
                 .arg(AV_VERSION_MINOR(avcodec_version()));
#ifdef KONOS_HAS_PIPEWIRE
    parts << QStringLiteral("PipeWire");
#endif
#ifdef KONOS_HAS_LIBASS
    parts << QStringLiteral("libass");
#endif
#ifdef KONOS_HAS_DVDNAV
    parts << QStringLiteral("libdvdnav");
#endif
#ifdef KONOS_HAS_BLURAY
    parts << QStringLiteral("libbluray");
#endif
#ifdef KONOS_HAS_CDIO
    parts << QStringLiteral("libcdio");
#endif
    return parts.join(QStringLiteral(" · "));
}

// ---------------------------------------------------------------------------
// Lock-free aligned frame pool & snapshots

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
    if (!m_acceptFrames.load(std::memory_order_acquire))
        return;
    if (!fd.planes[0] || !fd.planes[1] || fd.width < 2 || fd.height < 2)
        return;
    const quint64 startOpenGen = m_openGen.load(std::memory_order_acquire);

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
        if (!m_acceptFrames.load(std::memory_order_acquire) ||
            m_openGen.load(std::memory_order_acquire) != startOpenGen)
            return;
        if (m_nativeSlots.size() < kNativePool)
            m_nativeSlots.resize(kNativePool);
        sizeChanged = (m_displayWidth != dw || m_displayHeight != dh || m_width == 0 || m_height == 0);
        m_width = w;
        m_height = h;
        m_displayWidth = dw;
        m_displayHeight = dh;
        m_frontFrame = buf;
        m_frontSerial = ++m_serial;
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
        const quint64 gen = m_openGen.load(std::memory_order_acquire);
        QMetaObject::invokeMethod(
            this,
            [this, gen, sz = QSize(int(dw), int(dh))] {
                if (m_openGen.load(std::memory_order_acquire) != gen)
                    return;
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
