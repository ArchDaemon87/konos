#pragma once

#include "pipewireout.h"

#include <QList>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QThread>

#include <atomic>

// Native FFmpeg 9 + PipeWire audio playback engine for Konos 2.0.
// Demuxes and decodes local audio files and HTTP/HTTPS audio streams on a
// dedicated worker thread, applies native libavfilter tempo/EQ and ReplayGain,
// outputs Float32 PCM through PipeWireOut, and feeds AudioSpectrum directly
// in-process with zero loopback latency.
class NativeAudioPlayer : public QObject {
    Q_OBJECT
public:
    enum State { Idle, Opening, Buffering, Playing, Paused, Stopped, Ended, Error };

    struct TrackMeta {
        QString codec;
        QString language;
        QString description;
        int channels = 0;
        int sampleRate = 0;
        quint32 bitrate = 0;
    };

    explicit NativeAudioPlayer(QObject *parent = nullptr);
    ~NativeAudioPlayer() override;

    // Opens `location` (local file path, file:// URL, or http(s):// stream).
    // When `startPaused` is true, probes metadata/duration without starting audio output.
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
    float rate() const { return m_rate.load(std::memory_order_relaxed); }
    void setStereoMode(int mode);
    int stereoMode() const { return m_stereoMode.load(std::memory_order_relaxed); }
    void setAudioDevice(const QString &id);
    QString audioDevice() const { return m_deviceId; }

    // Rebuilds live audio filter graph (e.g. when 10-band EQ changes).
    void markFiltersDirty();

    // Direct in-process PCM tap for the 60 FPS visualizer.
    void setPcmTap(PipeWireOut::PcmTap tap);

    State state() const { return m_state; }
    bool hasMedia() const { return !m_location.isEmpty(); }
    bool isPlaying() const { return m_state == Playing || m_state == Buffering || m_state == Opening; }
    bool isSeekable() const { return m_seekable.load(std::memory_order_acquire); }
    qint64 time() const;
    qint64 length() const { return m_length.load(std::memory_order_acquire); }

    QString location() const { return m_location; }
    QString title() const;
    QString artist() const { return m_artist; }
    QString album() const { return m_album; }
    QString artworkPath() const { return m_artwork; }
    TrackMeta trackMeta() const;

signals:
    void stateChanged(NativeAudioPlayer::State state);
    void timeChanged(qint64 ms);
    void seeked(qint64 ms);
    void lengthChanged(qint64 ms);
    void endReached();
    void mediaChanged();
    void metaChanged();
    void errorOccurred(const QString &message);
    void volumeChanged(int volume);
    void mutedChanged(bool muted);
    void rateChanged(float rate);

private:
    class Worker;
    void stopWorker(bool waitSync = false);
    void setState(State s);
    void applyOutputGain();
    void pushFilterSpecToWorker();
    void startWorker(const QString &location, qint64 startMs, bool paused);

    State m_state = Idle;
    QString m_location;
    QString m_title, m_artist, m_album, m_artwork;
    std::atomic<qint64> m_length{0};
    std::atomic<qint64> m_lastTime{0};
    std::atomic<bool> m_seekable{false};
    std::atomic<int> m_volume{80};
    std::atomic<bool> m_muted{false};
    std::atomic<float> m_rate{1.0f};
    std::atomic<int> m_stereoMode{1};
    QString m_deviceId;
    std::atomic<float> m_replayGainLinear{1.0f};
    bool m_deferredPlay = false;

    mutable QMutex m_metaMutex;
    TrackMeta m_trackMeta;

    mutable QMutex m_tapMutex;
    PipeWireOut::PcmTap m_pcmTap;

    std::atomic<quint64> m_sessionGen{0};
    Worker *m_worker = nullptr;
    QList<QThread *> m_retiring;
};
