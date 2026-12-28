#pragma once

#include "nativesubtitles.h"
#include "pipewireout.h"

#include <QList>
#include <QMutex>
#include <QObject>
#include <QSize>
#include <QString>
#include <QThread>

#include <atomic>
#include <cstdint>
#include <functional>

// Native FFmpeg 9 + VA-API + PipeWire video/audio playback engine for Konos 2.0.
// Runs a demuxer thread feeding bounded audio and video packet queues, a
// PipeWire-clocked audio decoder thread (with native atempo + 10-band EQ), and
// a VA-API hardware-accelerated video decoder thread synchronized to the master
// audio clock and publishing YUV planes directly into Player/VideoWidget.
class NativeVideoPlayer : public QObject {
    Q_OBJECT
public:
    enum State { Idle, Opening, Buffering, Playing, Paused, Stopped, Ended, Error };
    enum class PixelFmt { I420, NV12, P010, I0AL };

    struct FrameData {
        PixelFmt format = PixelFmt::I420;
        unsigned width = 0, height = 0;
        unsigned displayWidth = 0, displayHeight = 0;
        bool bt709 = false;
        const uint8_t *planes[3] = {nullptr, nullptr, nullptr};
        int linesize[3] = {0, 0, 0};
    };
    using FrameCallback = std::function<void(const FrameData &frame)>;

    struct StreamTrack {
        int id = -1; // AVStream index
        QString name;
        QString language;
        QString codec;
        QString description;
        int type = 0; // 0=Audio, 1=Video, 2=Subtitle
        int width = 0, height = 0;
        double fps = 0.0;
        int channels = 0, sampleRate = 0;
        quint32 bitrate = 0;
        bool isBitmapSubtitle = false;
        int subtitleIndex = -1; // 0-based index among subtitle streams
    };

    struct ChapterInfo {
        int id = 0;
        QString name;
        qint64 startMs = 0;
    };

    explicit NativeVideoPlayer(QObject *parent = nullptr);
    ~NativeVideoPlayer() override;

    void setFrameCallback(FrameCallback cb);
    void setPcmTap(PipeWireOut::PcmTap tap);
    void setAllow10Bit(bool allow) { m_allow10Bit.store(allow, std::memory_order_relaxed); }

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
    void setRecording(bool on, const QString &outputPath = {});
    bool isRecording() const { return m_recording; }
    void markFiltersDirty();

    // Track selection (AVStream index, or -1 to disable).
    void setAudioTrack(int streamId);
    void setVideoTrack(int streamId);
    void setSubtitleTrack(int streamId);
    bool loadExternalAssSubtitle(const QString &path);
    void clearSubtitleOverlay();
    bool hasSubtitleOverlay() const { return m_subRenderer.isActive(); }
    NativeSubtitleRenderer::Overlay renderSubtitleOverlay(qint64 timeMs, QSize targetPx);
    int audioTrack() const;
    int videoTrack() const;
    QList<StreamTrack> tracks() const;
    QList<ChapterInfo> chapters() const;
    int currentChapter() const;
    void setChapter(int index);

    State state() const { return m_state; }
    bool hasMedia() const { return !m_location.isEmpty(); }
    bool isPlaying() const { return m_state == Playing || m_state == Buffering || m_state == Opening; }
    bool isSeekable() const { return m_seekable.load(std::memory_order_acquire); }
    bool isHwDecoding() const { return m_hwDecode.load(std::memory_order_relaxed); }
    qint64 time() const;
    qint64 length() const { return m_length.load(std::memory_order_acquire); }
    QString location() const { return m_location; }
    QString title() const;
    QString artist() const { return m_artist; }
    QString album() const { return m_album; }

signals:
    void stateChanged(NativeVideoPlayer::State state);
    void timeChanged(qint64 ms);
    void seeked(qint64 ms);
    void lengthChanged(qint64 ms);
    void endReached();
    void mediaChanged();
    void metaChanged();
    void tracksChanged();
    void chaptersChanged();
    void subtitleOverlayUpdated();
    void recordingChanged(bool recording);
    void errorOccurred(const QString &message);

private:
    class Session;
    void stopSession(bool waitSync = false);
    void setState(State s);
    void applyOutputGain();
    void pushFilterSpecToSession();
    void startSession(const QString &location, qint64 startMs, bool paused);

    State m_state = Idle;
    QString m_location;
    QString m_title, m_artist, m_album;
    std::atomic<qint64> m_length{0};
    std::atomic<qint64> m_lastTime{0};
    std::atomic<bool> m_seekable{false};
    std::atomic<bool> m_hwDecode{false};
    std::atomic<bool> m_allow10Bit{true};

    std::atomic<int> m_volume{80};
    std::atomic<bool> m_muted{false};
    float m_rate = 1.0f;
    qint64 m_audioDelayMs = 0;
    std::atomic<int> m_stereoMode{1};
    QString m_deviceId;
    QString m_deinterlace = QStringLiteral("auto");
    bool m_recording = false;
    QString m_recordPath;
    std::atomic<float> m_replayGainLinear{1.0f};
    bool m_deferredPlay = false;

    mutable QMutex m_metaMutex;
    QList<StreamTrack> m_tracks;
    QList<ChapterInfo> m_chapters;
    int m_selectedAudio = -1;
    int m_selectedVideo = -1;

    mutable QMutex m_cbMutex;
    FrameCallback m_frameCallback;
    PipeWireOut::PcmTap m_pcmTap;
    NativeSubtitleRenderer m_subRenderer;

    std::atomic<quint64> m_sessionGen{0};
    Session *m_session = nullptr;
    QList<Session *> m_retiring;
};
