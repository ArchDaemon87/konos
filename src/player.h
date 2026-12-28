#pragma once

#include "effects.h"
#include "nativedisc.h"
#include "nativevideo.h"
#include "pipewireout.h"
#include "subtitleparse.h"

#include <QHash>
#include <QImage>
#include <QMutex>
#include <QObject>
#include <QPointF>
#include <QSet>
#include <QSize>
#include <QStringList>
#include <QTimer>
#include <atomic>
#include <functional>
#include <memory>

class NativeAudioPlayer;

// Native Konos 2.0 playback coordinator driving FFmpeg 9 + VA-API + PipeWire +
// libass + libdvdnav/libbluray/libcdio. Decoded frames publish into a lock-free
// aligned buffer pool rendered directly by VideoWidget's OpenGL shader.
class Player : public QObject {
    Q_OBJECT
public:
    enum State { Idle, Opening, Buffering, Playing, Paused, Stopped, Ended, Error };
    Q_ENUM(State)

    struct Track {
        int id;
        QString name;
    };

    struct EngineModule {
        QString name;
        QString category;
        QString description;
    };

    explicit Player(QObject *parent = nullptr);
    ~Player() override;

    bool isValid() const { return true; }
    QString lastError() const { return m_error; }

    // Opens a local path, URL, capture device, or optical disc MRL.
    void open(const QString &location, qint64 startMs = 0, bool startPaused = false);
    void play();
    void pause();
    void togglePause();
    void stop();

    State state() const { return m_state; }
    bool isPlaying() const { return m_state == Playing || m_state == Buffering || m_state == Opening; }
    bool hasMedia() const { return !m_location.isEmpty(); }
    QString location() const { return m_location; }
    QString title() const;
    QString artist() const { return m_artist; }
    QString album() const { return m_album; }
    QString artworkPath() const { return m_artwork; }
    bool hasVideo() const;

    qint64 time() const;
    qint64 length() const { return m_length; }
    float position() const;
    bool isSeekable() const;
    void seek(qint64 ms);
    void seekRelative(qint64 deltaMs);

    int volume() const { return m_volume; }
    void setVolume(int volume);
    bool isMuted() const { return m_muted; }
    void setMuted(bool muted);

    float rate() const { return m_rate; }
    void setRate(float rate);

    QList<Track> audioTracks() const;
    QList<Track> subtitleTracks() const;
    struct SubtitleTrack {
        int id;
        QString name;
        bool external;
        QString file;
    };
    QList<SubtitleTrack> subtitleTrackList() const;

    struct AudioDevice {
        QString id, name;
    };
    QList<AudioDevice> audioDevices() const;
    QString audioDevice() const;
    void setAudioDevice(const QString &id);
    QList<Track> videoTracks() const;

    struct TrackInfo {
        enum Type { Audio, Video, Subtitle, Other } type = Other;
        int id = -1;
        QString language;
        QString codec;
        quint32 fourcc = 0;
        QString description;
        int width = 0, height = 0;
        double fps = 0;
        int channels = 0, sampleRate = 0;
        quint32 bitrate = 0;
    };
    QList<TrackInfo> trackInfo() const;
    int audioTrack() const;
    int subtitleTrack() const;
    int videoTrack() const;
    void setAudioTrack(int id);
    void setSubtitleTrack(int id);
    void setVideoTrack(int id);
    bool addSubtitleFile(const QString &path);
    bool addAudioFile(const QString &path);

    qint64 audioDelay() const { return m_audioDelay; }
    void setAudioDelay(qint64 ms);
    qint64 subtitleDelay() const { return m_subDelay; }
    void setSubtitleDelay(qint64 ms);
    float subtitleSpeed() const { return m_subSpeed; }
    void setSubtitleSpeed(float factor);
    float subtitleDurationFactor() const { return m_subDuration; }
    void setSubtitleDurationFactor(float factor);

    void setSubtitleMargin(int px);
    bool hasSubtitleOverlay() const
    {
        return (m_useNativeVideo && m_nativeOverlaySubTrack >= 0) ||
               (m_useNativeDisc && m_nativeDisc && m_nativeDisc->hasSubtitleOverlay());
    }
    bool isNativeSubtitleActive() const
    {
        return (m_nativeSubTrack >= 0 && !m_nativeSubKey.isEmpty()) || hasSubtitleOverlay();
    }
    QString activeSubtitleText(qint64 timeMs) const;
    NativeSubtitleRenderer::Overlay renderSubtitleOverlay(qint64 timeMs, QSize targetPx) const;
    static QString subtitleTextAt(const QList<SubtitleCue> &cues, qint64 timeMs, qint64 delayMs = 0,
                                  float durationFactor = 0.0f);

    void setVisualizer(const QString &mode);
    QString visualizer() const { return m_visualizer; }
    bool visualizerActive() const { return m_visualActive; }

    bool isUsingNativeAudio() const { return m_useNativeAudio; }
    bool isUsingNativeVideo() const { return m_useNativeVideo; }
    bool isUsingNativeDisc() const { return m_useNativeDisc; }
    bool isHwDecoding() const;
    void setPcmTap(PipeWireOut::PcmTap tap);

    enum StereoMode {
        StereoNormal = 1,
        StereoReverse = 2,
        StereoLeft = 3,
        StereoRight = 4,
        StereoDolby = 5,
    };
    int stereoMode() const;
    void setStereoMode(int mode);

    void setDeinterlace(const QString &mode);
    QString deinterlace() const { return m_deinterlace; }

    bool isRecording() const { return m_recording; }
    void setRecording(bool on);
    QString recordingPath() const { return m_recordPath; }

    void restart();
    void reinitialize();

    void setMediaOptions(const QString &location, const QStringList &options) { m_mediaOptions[location] = options; }

    // The latest decoded picture at the decoded size (I420, NV12, 10-bit P010,
    // or 10-bit I0AL). VideoWidget performs YUV->RGB, upscaling, and color grading on the GPU.
    enum class PixelFormat { I420, NV12, P010, I0AL };
    struct Frame {
        PixelFormat format = PixelFormat::I420;
        const uchar *planes[3];
        int pitches[3];
        QSize size;
        QSize displaySize;
        quint64 serial;
        bool bt709;
    };
    void withFrame(const std::function<void(const Frame &)> &fn) const;
    void setAllow10Bit(bool allow);
    QSize videoSize() const;
    QImage snapshot() const;

    // Discs (DVD menus) and titles/chapters.
    bool isDisc() const;
    bool inDiscMenu() const { return m_inMenu; }
    enum class Nav { Activate, Up, Down, Left, Right };
    void navigate(Nav nav);
    bool discMenu();
    void pointerOnVideo(QPointF framePos, bool click);
    QList<Track> titles() const;
    int currentTitle() const;
    void setTitle(int index);
    QList<Track> chapters() const;
    struct Chapter {
        int id;
        QString name;
        qint64 start;
    };
    QList<Chapter> chapterList() const;
    int currentChapter() const;
    void setChapter(int index);
    bool nextChapter();
    bool previousChapter();

    // Native FFmpeg 9 filters & engine module introspection.
    static QList<QPair<QString, QString>> filterModules(bool audio);
    static QList<EngineModule> engineModules();
    static QString engineSummary();

signals:
    void frameReady();
    void stateChanged(Player::State state);
    void visualizerChanged();
    void timeChanged(qint64 ms);
    void seeked(qint64 ms);
    void lengthChanged(qint64 ms);
    void endReached();
    void mediaChanged();
    void metaChanged();
    void tracksChanged();
    void errorOccurred(const QString &message);
    void videoSizeChanged(QSize size);
    void volumeChanged(int volume);
    void mutedChanged(bool muted);
    void rateChanged(float rate);
    void recordingChanged(bool recording);
    void discMenuChanged(bool inMenu);
    void chaptersChanged();

private:
    void setState(State state);
    void setInMenu(bool inMenu);
    void applyEffects(Effects::Group group);
    bool isAudioOnlyMedia(const QString &location) const;
    bool canUseNativeAudio(const QString &location) const;
    bool canUseNativeDisc(const QString &location) const;
    void publishFrame(const NativeVideoPlayer::FrameData &fd);
    void clearVideoFrame();
    void discoverNativeExternalSubs(const QString &location);
    bool tryActivateNativeSubtitle(int id);
    QString makeRecordingPath() const;

    NativeAudioPlayer *m_nativeAudio = nullptr;
    bool m_useNativeAudio = false;
    NativeVideoPlayer *m_nativeVideo = nullptr;
    bool m_useNativeVideo = false;
    NativeDiscPlayer *m_nativeDisc = nullptr;
    bool m_useNativeDisc = false;
    QStringList m_nativeExternalSubs;
    QString m_error;

    State m_state = Idle;
    QString m_location;
    QString m_title, m_artist, m_album, m_artwork;
    qint64 m_length = 0;
    qint64 m_lastTime = 0;
    int m_volume = 80;
    bool m_muted = false;
    float m_rate = 1.0f;
    qint64 m_audioDelay = 0;
    qint64 m_subDelay = 0;
    float m_subSpeed = 1.0f;
    float m_subDuration = 0.0f;
    QString m_deinterlace = QStringLiteral("auto");
    QString m_visualizer;
    bool m_visualActive = false;
    int m_nativeSubTrack = -1;
    int m_nativeOverlaySubTrack = -1;
    QString m_nativeSubKey;
    QHash<QString, QStringList> m_mediaOptions;
    bool m_recording = false;
    QString m_recordPath;

    struct FrameBuffer {
        uchar *data = nullptr;
        size_t bytes = 0;
        PixelFormat format = PixelFormat::I420;
        unsigned width = 0, height = 0;
        unsigned displayWidth = 0, displayHeight = 0;
        unsigned pitchY = 0, pitchC = 0;
        bool bt709 = false;

        FrameBuffer() = default;
        ~FrameBuffer();
        FrameBuffer(const FrameBuffer &) = delete;
        FrameBuffer &operator=(const FrameBuffer &) = delete;
        bool allocate(size_t n);
    };

    mutable QMutex m_frameMutex;
    QVector<std::shared_ptr<FrameBuffer>> m_nativeSlots;
    int m_nativeSlotIdx = 0;
    std::shared_ptr<FrameBuffer> m_frontFrame;
    quint64 m_frontSerial = 0;
    PixelFormat m_pixelFormat = PixelFormat::I420;
    unsigned m_width = 0, m_height = 0;
    unsigned m_displayWidth = 0, m_displayHeight = 0;
    quint64 m_serial = 0;
    bool m_inMenu = false;
    std::atomic<bool> m_allow10Bit{true};
    std::atomic<bool> m_framePending{false};

    QTimer m_effectsTimer;
    QSet<int> m_dirtyGroups;
};
