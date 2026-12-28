#pragma once

#include <QElapsedTimer>
#include <QMutex>
#include <QObject>
#include <QVector>

#include <array>
#include <atomic>

// Live 60 FPS audio spectrum analyzer using a radix-2 FFT fed directly from
// Konos's PipeWireOut PCM tap (zero PulseAudio loopback latency).
class AudioSpectrum : public QObject {
    Q_OBJECT
public:
    static constexpr int kFftSize = 2048;
    static constexpr int kSampleRate = 48000;
    static constexpr int kBandCount = 64;
    static constexpr int kWavePoints = 192;

    // Normalizes visualizer mode names onto ("", "spectrum", "mirror", "wave").
    static QString normalizeMode(const QString &mode);

    explicit AudioSpectrum(QObject *parent = nullptr);
    ~AudioSpectrum() override;

    void setActive(bool active);
    bool isActive() const { return m_active.load(std::memory_order_acquire); }
    void setPlaying(bool playing);
    bool isPlaying() const { return m_playing.load(std::memory_order_acquire); }
    void setDirectFeed(bool direct);
    void pushDirectSamples(const float *samples, int count, int sampleRate = kSampleRate);

    // Advances bar and peak-hold physics by dt seconds (e.g. 1/60 s).
    // Passing the active mode ("spectrum", "mirror", "wave") skips unused analysis.
    // Returns true while any bar or peak is still visible (> 0).
    bool step(float dt, const QString &mode = {});

    const QVector<float> &bars() const { return m_bars; }
    const QVector<float> &peaks() const { return m_peaks; }
    const QVector<float> &waveform() const { return m_wave; }

    // Pure FFT + Hann window + logarithmic frequency band mapping.
    // Returns bandCount non-negative magnitudes (before AGC/smoothing).
    static QVector<float> computeBands(const float *samples, int count, int sampleRate = kSampleRate,
                                       int bandCount = kBandCount);

private:
    friend class KonosTests;
    void clearRing();
    void pushSamples(const float *samples, int count);

    std::atomic<bool> m_active{false};
    std::atomic<bool> m_playing{false};
    std::atomic<bool> m_directFeed{true};
    std::atomic<int> m_sampleRate{kSampleRate};
    QVector<float> m_bars;
    QVector<float> m_peaks;
    QVector<float> m_peakHold;
    QVector<float> m_peakVel;
    QVector<float> m_wave;
    float m_agcPeak = 0.5f;
    float m_wavePeak = 0.25f;

    // Lock-free SPSC ring buffer with seqlock (RT audio thread writes, GUI thread reads).
    static constexpr uint32_t kRingCap = 8192; // 4x kFftSize, power of two
    static constexpr uint32_t kRingMask = kRingCap - 1;
    std::array<float, kRingCap> m_ring{};
    std::atomic<uint32_t> m_ringWrite{0};
    std::atomic<uint32_t> m_validSamples{0};
    std::atomic<quint64> m_ringSeq{0}; // even = stable, odd = write in progress
    quint64 m_lastBandSeq = 0;
    quint64 m_lastWaveSeq = 0;
    float m_bandElapsed = 0.0f;
    float m_waveElapsed = 0.0f;
    std::array<float, kBandCount> m_lastTargets{};
    std::array<float, kWavePoints> m_lastWaveTarget{};
    QElapsedTimer m_clock;
    std::atomic<qint64> m_lastAudioMs{-1000};
};
