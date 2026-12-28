#pragma once

#include <QList>
#include <QMutex>
#include <QPair>
#include <QString>

#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>

// Native low-latency PipeWire audio output backend for Konos 2.0.
// Uses a lock-free single-producer/single-consumer (SPSC) ring buffer between
// the FFmpeg decode thread and PipeWire's realtime process callback, smooth
// click-free gain ramping, sample-accurate hardware latency compensation, and
// a direct in-process PCM tap for the 60 FPS visualizer.
class PipeWireOut {
public:
    struct Format {
        int sampleRate = 48000;
        int channels = 2;
        bool operator==(const Format &o) const { return sampleRate == o.sampleRate && channels == o.channels; }
        bool operator!=(const Format &o) const { return !(*this == o); }
    };

    // Called from the audio output path with mono float32 PCM (post-stereo-mix,
    // pre-volume so visualizer level stays consistent across volume adjustments).
    using PcmTap = std::function<void(const float *mono, int frames, int sampleRate)>;

    PipeWireOut();
    ~PipeWireOut();
    PipeWireOut(const PipeWireOut &) = delete;
    PipeWireOut &operator=(const PipeWireOut &) = delete;

    // Opens a PipeWire playback stream for `fmt`. If `dummyMode` is true (or
    // PipeWire is unavailable in headless tests), runs a lock-free null sink
    // with identical ring-buffer, gain, and PCM tap semantics.
    bool open(const Format &fmt, const QString &deviceId = {}, bool dummyMode = false);
    void close();
    bool isOpen() const { return m_open.load(std::memory_order_acquire); }
    bool isDummy() const { return m_dummy; }
    bool hasError() const { return m_streamError.load(std::memory_order_acquire); }

    // Non-blocking producer API (decode thread). Returns frames actually queued.
    int writeFrames(const float *interleaved, int frames);
    int bufferedFrames() const;

    // Playback control (safe from GUI or decode thread).
    void setPaused(bool paused);
    // Drops all queued frames (e.g. on seek) and resets hardware clock offset.
    void flush(qint64 newBaseFrames = 0);
    // Signals whether the decoder has reached EOF so drain detection can finish.
    void setFinished(bool eof);
    bool isDrained() const;

    // Live audio controls (zero-latency RT application).
    void setVolume(float linearGain);
    void setMuted(bool muted);
    void setStereoMode(int mode); // matches Player::StereoMode (1..5)
    void setPcmTap(PcmTap tap);

    // Sample-accurate playback position in frames (hardware-delay compensated).
    qint64 playedFrames() const;
    qint64 playedTimeMs() const;

    // Advances the null sink by up to `maxFrames` (used in dummy/test mode).
    int drainDummy(int maxFrames);

    // Perceptual cubic volume curve: 0% -> 0.0, 100% -> 1.0, 125% -> ~1.95.
    static float volumePercentToGain(int percent);
    // Enumerates active PipeWire Audio/Sink nodes as {node.name, description}.
    static QList<QPair<QString, QString>> listDevices();

private:
    struct Impl;
    void processFrames(float *dst, int frames);
    void applyFlushIfPending();

    static constexpr uint32_t kCapacityFrames = 16384; // power of two (~341 ms @ 48 kHz)
    static constexpr uint32_t kCapacityMask = kCapacityFrames - 1;

    Format m_format;
    bool m_dummy = false;
    std::atomic<bool> m_open{false};
    std::atomic<bool> m_paused{false};
    std::atomic<bool> m_eof{false};
    std::atomic<bool> m_drained{false};
    std::atomic<bool> m_streamError{false};

    // Lock-free SPSC ring buffer (interleaved float32 frames).
    std::vector<float> m_ring;
    std::atomic<uint32_t> m_read{0};
    std::atomic<uint32_t> m_write{0};

    // Coordinated flush: producer sets flushSeq + pendingBaseFrames, consumer resets read=write.
    std::atomic<uint64_t> m_flushReq{0};
    std::atomic<uint64_t> m_flushAck{0};
    std::atomic<qint64> m_pendingBaseFrames{0};
    std::atomic<qint64> m_baseFrames{0};
    std::atomic<qint64> m_consumedFrames{0};
    std::atomic<qint64> m_hwDelayFrames{0};
    std::atomic<qint64> m_lastProcessNs{0};
    std::atomic<bool> m_lastProcessHadAudio{false};
    // Packs (flushGen & 0xFFFFFF) << 40 | (frames & 0xFFFFFFFFFF) so a preempted
    // playedFrames() reader can never clobber a newer backward seek flush.
    mutable std::atomic<uint64_t> m_lastReportedFrames{0};

    // RT audio controls.
    std::atomic<float> m_targetGain{0.8f};
    std::atomic<bool> m_muted{false};
    std::atomic<int> m_stereoMode{1}; // StereoNormal
    float m_currentGain = 0.0f;       // ramped per-sample on RT thread (click-free)
    float m_pauseRamp = 0.0f;         // short fade-in/out on resume/pause/flush

    mutable QMutex m_tapMutex;
    PcmTap m_tap;
    std::atomic<int> m_tapInFlight{0};
    std::vector<float> m_monoScratch;
    std::vector<float> m_dummyScratch;

    mutable QMutex m_implMutex;
    Impl *m_impl = nullptr;
};
