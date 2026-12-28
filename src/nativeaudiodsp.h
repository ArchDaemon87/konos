#pragma once

#include "effects.h"

#include <QString>
#include <functional>

struct AVFilterGraph;
struct AVFilterContext;
struct AVFrame;

// Shared native FFmpeg 9 libavfilter audio DSP pipeline for Konos 2.0.
// Used by both NativeAudioPlayer and NativeVideoPlayer to run playback rate
// (atempo), 10-band ISO EQ, dynamic range compressor, stereo widening,
// headphone/room spatialization, and dynamic loudness normalization live
// without restarting playback or falling back to libVLC.
class NativeAudioDsp {
public:
    NativeAudioDsp();
    ~NativeAudioDsp();

    NativeAudioDsp(const NativeAudioDsp &) = delete;
    NativeAudioDsp &operator=(const NativeAudioDsp &) = delete;

    // Builds a verified libavfilter graph string for the given rate & EffectsData.
    // Returns an empty string when no DSP processing is active (zero-copy bypass).
    static QString buildFilterSpec(float rate, const EffectsData &ed, int sampleRate = 48000);

    bool init(int sampleRate, const QString &filterSpec);
    void reset();
    bool isActive() const { return m_graph != nullptr; }
    const QString &spec() const { return m_spec; }

    // Feeds interleaved stereo float32 frames (frames * 2 floats) into the graph
    // and invokes onOut(pcm, outFrames) for each filtered chunk.
    using OutputFn = std::function<bool(const float *pcm, int frames)>;
    bool process(const float *pcm, int frames, const OutputFn &onOut);
    void flush(const OutputFn &onOut);

private:
    AVFilterGraph *m_graph = nullptr;
    AVFilterContext *m_src = nullptr;
    AVFilterContext *m_sink = nullptr;
    AVFrame *m_inFrame = nullptr;
    AVFrame *m_outFrame = nullptr;
    int m_sampleRate = 48000;
    qint64 m_nextPts = 0;
    QString m_spec;
};
