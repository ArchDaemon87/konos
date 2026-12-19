#pragma once

#include <QElapsedTimer>
#include <QMutex>
#include <QObject>
#include <QTimer>
#include <QVector>

#include <array>
#include <atomic>
#include <cstdint>

// Live 60 FPS audio spectrum analyzer using a radix-2 FFT on PCM captured from
// Konos's PulseAudio/PipeWire stream. Pure FFT band computation is exposed as a
// static function for unit testing.
class AudioSpectrum : public QObject {
    Q_OBJECT
public:
    static constexpr int kFftSize = 2048;
    static constexpr int kSampleRate = 44100;
    static constexpr int kBandCount = 64;
    static constexpr int kWavePoints = 192;

    // Maps legacy VLC visualizer names onto the native 60 FPS modes
    // ("", "spectrum", "mirror", "wave").
    static QString normalizeMode(const QString &mode);

    explicit AudioSpectrum(QObject *parent = nullptr);
    ~AudioSpectrum() override;

    // Starts or stops live audio capture. When inactive, no capture thread or
    // audio server connection is held open.
    void setActive(bool active);
    bool isActive() const { return m_active; }
    // When false (paused), bars glide smoothly to zero without tearing down
    // the PipeWire/PulseAudio monitor stream.
    void setPlaying(bool playing) { m_playing = playing; }
    bool isPlaying() const { return m_playing; }

    // Advances bar and peak-hold physics by dt seconds (e.g. 1/60 s).
    // Returns true while any bar or peak is still visible (> 0).
    bool step(float dt);

    const QVector<float> &bars() const { return m_bars; }
    const QVector<float> &peaks() const { return m_peaks; }
    const QVector<float> &waveform() const { return m_wave; }

    // Pure FFT + Hann window + logarithmic frequency band mapping.
    // Returns bandCount non-negative magnitudes (before AGC/smoothing).
    static QVector<float> computeBands(const float *samples, int count, int sampleRate = kSampleRate,
                                       int bandCount = kBandCount);

private:
    void startCapture();
    void stopCapture();
    void pushSamples(const float *samples, int count);

    bool m_active = false;
    bool m_playing = false;
    QVector<float> m_bars;
    QVector<float> m_peaks;
    QVector<float> m_peakHold;
    QVector<float> m_peakVel;
    QVector<float> m_wave;
    float m_agcPeak = 0.5f;
    float m_wavePeak = 0.25f;

    mutable QMutex m_ringMutex;
    std::array<float, kFftSize> m_ring{};
    int m_ringPos = 0;
    QElapsedTimer m_clock;
    std::atomic<qint64> m_lastAudioMs{-1000};
    QTimer m_reconnectTimer;

    struct Capture;
    Capture *m_capture = nullptr;
    quint64 m_captureGen = 0;
};
