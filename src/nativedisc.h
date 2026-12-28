#pragma once

#include "nativesubtitles.h"
#include "nativevideo.h"
#include "pipewireout.h"

#include <QList>
#include <QMutex>
#include <QObject>
#include <QPointF>
#include <QSize>
#include <QString>

#include <atomic>
#include <cstdint>

// Native optical disc playback engine for Konos 2.0:
//  - Audio CDs (cdda://) via libcdio + libcdio_paranoia -> PipeWireOut + NativeAudioDsp
//  - DVDs (dvd://, dvdsimple://) via libdvdnav + FFmpeg MPEG-PS + VA-API + menu highlights
//  - Blu-rays (bluray://) via libbluray + FFmpeg MPEG-TS + VA-API + PGS bitmap overlays
class NativeDiscPlayer : public QObject {
    Q_OBJECT
public:
    enum State { Idle, Opening, Buffering, Playing, Paused, Stopped, Ended, Error };
    enum class Kind { None, AudioCd, Dvd, BluRay };
    enum class Nav { Activate, Up, Down, Left, Right };

    struct ParsedLocation {
        Kind kind = Kind::None;
        QString path;
        int cdTrack = 1;
    };

    struct TitleInfo {
        int id = 0;
        QString name;
        qint64 durationMs = 0;
    };

    explicit NativeDiscPlayer(QObject *parent = nullptr);
    ~NativeDiscPlayer() override;

    static bool hasCdio();
    static bool hasDvdNav();
    static bool hasBluray();
    static ParsedLocation parseLocation(const QString &location);
    static bool canHandle(const QString &location);
    static uint32_t dvdClutToArgb(uint32_t ycrcb, uint8_t alpha = 0xFF);

    void setFrameCallback(NativeVideoPlayer::FrameCallback cb);
    void setPcmTap(PipeWireOut::PcmTap tap);
    void setAllow10Bit(bool allow) { m_allow10Bit.store(allow, std::memory_order_relaxed); }
    void setDummyOutput(bool dummy) { m_dummyOutput.store(dummy, std::memory_order_relaxed); }

    void open(const QString &location, qint64 startMs = 0, bool startPaused = false);
    void play();
    void pause();
    void stop();
    void seek(qint64 ms);

    void setVolume(int percent);
    int volume() const { return m_volume.load(std::memory_order_relaxed); }
    void setMuted(bool muted);
    bool isMuted() const { return m_muted.load(std::memory_order_relaxed); }
    void setRate(float rate);
    float rate() const { return m_rate; }
    void setAudioDelay(qint64 ms);
    qint64 audioDelay() const { return m_audioDelayMs; }
    void setStereoMode(int mode);
    int stereoMode() const { return m_stereoMode.load(std::memory_order_relaxed); }
    void setAudioDevice(const QString &id);
    QString audioDevice() const { return m_deviceId; }
    void setDeinterlace(const QString &mode);
    QString deinterlace() const { return m_deinterlace; }
    void markFiltersDirty();

    // Disc navigation, titles, chapters, and tracks.
    bool inMenu() const { return m_inMenu.load(std::memory_order_acquire); }
    void navigate(Nav nav);
    bool discMenu();
    void pointerOnVideo(QPointF framePos, bool click);

    QList<TitleInfo> titles() const;
    int currentTitle() const;
    void setTitle(int index);

    QList<NativeVideoPlayer::ChapterInfo> chapters() const;
    int currentChapter() const;
    void setChapter(int index);

    QList<NativeVideoPlayer::StreamTrack> tracks() const;
    int audioTrack() const;
    int videoTrack() const;
    int subtitleTrack() const;
    void setAudioTrack(int streamId);
    void setVideoTrack(int streamId);
    void setSubtitleTrack(int streamId);

    bool hasSubtitleOverlay() const { return m_subRenderer.isActive() || m_subRenderer.hasMenuHighlight(); }
    NativeSubtitleRenderer::Overlay renderSubtitleOverlay(qint64 timeMs, QSize targetPx);

    State state() const { return m_state; }
    Kind kind() const { return m_kind; }
    bool hasMedia() const { return !m_location.isEmpty(); }
    bool isPlaying() const { return m_state == Playing || m_state == Buffering || m_state == Opening; }
    bool isSeekable() const { return m_seekable.load(std::memory_order_acquire); }
    bool isHwDecoding() const { return m_hwDecode.load(std::memory_order_relaxed); }
    qint64 time() const;
    qint64 length() const { return m_length.load(std::memory_order_acquire); }
    QString location() const { return m_location; }

signals:
    void stateChanged(NativeDiscPlayer::State state);
    void timeChanged(qint64 ms);
    void seeked(qint64 ms);
    void lengthChanged(qint64 ms);
    void endReached();
    void mediaChanged();
    void tracksChanged();
    void chaptersChanged();
    void discMenuChanged(bool inMenu);
    void subtitleOverlayUpdated();
    void errorOccurred(const QString &message);

private:
    class Session;
    void stopSession(bool waitSync = false);
    void setState(State s);
    void setInMenu(bool inMenu);
    void applyOutputGain();
    void pushFilterSpecToSession();
    void startSession(const QString &location, qint64 startMs, bool paused);

    State m_state = Idle;
    Kind m_kind = Kind::None;
    QString m_location;
    std::atomic<qint64> m_length{0};
    std::atomic<qint64> m_lastTime{0};
    std::atomic<bool> m_seekable{false};
    std::atomic<bool> m_inMenu{false};
    std::atomic<bool> m_hwDecode{false};
    std::atomic<bool> m_allow10Bit{true};
    std::atomic<bool> m_dummyOutput{false};

    std::atomic<int> m_volume{80};
    std::atomic<bool> m_muted{false};
    float m_rate = 1.0f;
    qint64 m_audioDelayMs = 0;
    std::atomic<int> m_stereoMode{1};
    QString m_deviceId;
    QString m_deinterlace = QStringLiteral("auto");
    bool m_deferredPlay = false;

    mutable QMutex m_metaMutex;
    QList<TitleInfo> m_titles;
    QList<NativeVideoPlayer::ChapterInfo> m_chapters;
    QList<NativeVideoPlayer::StreamTrack> m_tracks;
    int m_currentTitle = -1;
    int m_currentChapter = -1;
    int m_selectedAudio = -1;
    int m_selectedVideo = -1;
    int m_selectedSub = -1;

    mutable QMutex m_cbMutex;
    NativeVideoPlayer::FrameCallback m_frameCallback;
    PipeWireOut::PcmTap m_pcmTap;
    NativeSubtitleRenderer m_subRenderer;

    std::atomic<quint64> m_sessionGen{0};
    Session *m_session = nullptr;
    QList<Session *> m_retiring;
};
