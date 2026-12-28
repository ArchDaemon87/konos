#include "audiospectrum.h"

#include <QCoreApplication>

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef KONOS_HAS_PULSE
#include <pulse/pulseaudio.h>
#endif

namespace {

constexpr float kPi = 3.14159265358979323846f;

struct FftTables2048 {
    std::array<uint16_t, AudioSpectrum::kFftSize> bitRev{};
    std::array<float, AudioSpectrum::kFftSize> twRe{};
    std::array<float, AudioSpectrum::kFftSize> twIm{};
};

const FftTables2048 &defaultFftTables()
{
    static const FftTables2048 tables = [] {
        FftTables2048 t;
        constexpr int n = AudioSpectrum::kFftSize;
        for (int i = 0, j = 0; i < n; ++i) {
            t.bitRev[size_t(i)] = uint16_t(j);
            int bit = n >> 1;
            for (; j & bit; bit >>= 1)
                j ^= bit;
            j ^= bit;
        }
        for (int len = 2; len <= n; len <<= 1) {
            const int half = len >> 1;
            const double ang = -2.0 * double(kPi) / double(len);
            for (int j = 0; j < half; ++j) {
                t.twRe[size_t(half + j)] = float(std::cos(ang * j));
                t.twIm[size_t(half + j)] = float(std::sin(ang * j));
            }
        }
        return t;
    }();
    return tables;
}

// Iterative in-place radix-2 Cooley-Tukey FFT. n must be a power of two.
void fftRadix2(float *re, float *im, int n)
{
    if (n == AudioSpectrum::kFftSize) {
        const auto &t = defaultFftTables();
        for (int i = 0; i < n; ++i) {
            const int j = int(t.bitRev[size_t(i)]);
            if (i < j) {
                std::swap(re[i], re[j]);
                std::swap(im[i], im[j]);
            }
        }
        for (int len = 2; len <= n; len <<= 1) {
            const int half = len >> 1;
            const float *wRe = t.twRe.data() + half;
            const float *wIm = t.twIm.data() + half;
            for (int i = 0; i < n; i += len) {
                for (int j = 0; j < half; ++j) {
                    const float uRe = re[i + j];
                    const float uIm = im[i + j];
                    const float vRe = re[i + j + half] * wRe[j] - im[i + j + half] * wIm[j];
                    const float vIm = re[i + j + half] * wIm[j] + im[i + j + half] * wRe[j];
                    re[i + j] = uRe + vRe;
                    im[i + j] = uIm + vIm;
                    re[i + j + half] = uRe - vRe;
                    im[i + j + half] = uIm - vIm;
                }
            }
        }
        return;
    }
    for (int i = 1, j = 0; i < n; ++i) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }
    for (int len = 2; len <= n; len <<= 1) {
        const float ang = -2.0f * kPi / float(len);
        const float wlenRe = std::cos(ang);
        const float wlenIm = std::sin(ang);
        const int half = len >> 1;
        for (int i = 0; i < n; i += len) {
            float wRe = 1.0f;
            float wIm = 0.0f;
            for (int j = 0; j < half; ++j) {
                const float uRe = re[i + j];
                const float uIm = im[i + j];
                const float vRe = re[i + j + half] * wRe - im[i + j + half] * wIm;
                const float vIm = re[i + j + half] * wIm + im[i + j + half] * wRe;
                re[i + j] = uRe + vRe;
                im[i + j] = uIm + vIm;
                re[i + j + half] = uRe - vRe;
                im[i + j + half] = uIm - vIm;
                const float nextRe = wRe * wlenRe - wIm * wlenIm;
                wIm = wRe * wlenIm + wIm * wlenRe;
                wRe = nextRe;
            }
        }
    }
}

struct BandSpec {
    int bin0 = 1;
    int bin1 = 1;
    float center = 1.0f;
    float tilt = 1.0f;
};

const std::array<float, AudioSpectrum::kFftSize> &defaultHannWindow()
{
    static const auto table = [] {
        std::array<float, AudioSpectrum::kFftSize> w{};
        const float invDenom = 1.0f / float(AudioSpectrum::kFftSize - 1);
        for (int i = 0; i < AudioSpectrum::kFftSize; ++i)
            w[size_t(i)] = 0.5f * (1.0f - std::cos(2.0f * kPi * float(i) * invDenom));
        return w;
    }();
    return table;
}

const std::array<BandSpec, AudioSpectrum::kBandCount> &defaultBandSpecs()
{
    static const auto specs = [] {
        std::array<BandSpec, AudioSpectrum::kBandCount> out{};
        constexpr int half = AudioSpectrum::kFftSize / 2;
        constexpr float binHz = float(AudioSpectrum::kSampleRate) / float(AudioSpectrum::kFftSize);
        constexpr float fMin = 32.0f;
        const float fMax = qMin(15500.0f, float(AudioSpectrum::kSampleRate) * 0.45f);
        const float logRatio = std::log(fMax / fMin);
        for (int b = 0; b < AudioSpectrum::kBandCount; ++b) {
            const float t0 = float(b) / float(AudioSpectrum::kBandCount);
            const float t1 = float(b + 1) / float(AudioSpectrum::kBandCount);
            const float fb0 = (fMin * std::exp(logRatio * t0)) / binHz;
            const float fb1 = (fMin * std::exp(logRatio * t1)) / binHz;
            const int bin0 = qBound(1, int(std::floor(fb0)), half - 1);
            const int bin1 = qBound(bin0, int(std::ceil(fb1)), half - 1);
            out[size_t(b)] = {bin0, bin1, qBound(1.0f, 0.5f * (fb0 + fb1), float(half - 1)),
                              1.0f + 2.2f * std::pow(t0, 1.35f)};
        }
        return out;
    }();
    return specs;
}

void computeBandsInto(const float *samples, int count, int sampleRate, float *out, int bandCount)
{
    std::fill(out, out + bandCount, 0.0f);
    if (!samples || count < 64 || sampleRate <= 0 || bandCount <= 0)
        return;

    // Largest power of two <= count (capped at kFftSize).
    int n = 64;
    while ((n << 1) <= count && (n << 1) <= AudioSpectrum::kFftSize)
        n <<= 1;

    std::array<float, AudioSpectrum::kFftSize> re{};
    std::array<float, AudioSpectrum::kFftSize> im{};
    const float *src = samples + (count - n);
    float energy = 0.0f;
    if (n == AudioSpectrum::kFftSize) {
        const auto &hann = defaultHannWindow();
        for (int i = 0; i < n; ++i) {
            const float s = src[i] * hann[size_t(i)];
            re[size_t(i)] = s;
            energy += s * s;
        }
    } else {
        const float invDenom = 1.0f / float(n - 1);
        for (int i = 0; i < n; ++i) {
            const float w = 0.5f * (1.0f - std::cos(2.0f * kPi * float(i) * invDenom));
            const float s = src[i] * w;
            re[size_t(i)] = s;
            energy += s * s;
        }
    }
    if (energy < 1e-10f)
        return;

    fftRadix2(re.data(), im.data(), n);

    const int half = n / 2;
    const float norm = 2.0f / float(n); // compensate FFT length + Hann window (~0.5)
    auto evalBand = [&](const BandSpec &spec) {
        float mag = 0.0f;
        if (spec.bin0 == spec.bin1) {
            const int i0 = int(std::floor(spec.center));
            const int i1 = qMin(i0 + 1, half - 1);
            const float frac = spec.center - float(i0);
            const float m0 = std::sqrt(re[size_t(i0)] * re[size_t(i0)] + im[size_t(i0)] * im[size_t(i0)]) * norm;
            const float m1 = std::sqrt(re[size_t(i1)] * re[size_t(i1)] + im[size_t(i1)] * im[size_t(i1)]) * norm;
            mag = m0 + (m1 - m0) * frac;
        } else {
            float sumSq = 0.0f;
            float peakSq = 0.0f;
            for (int k = spec.bin0; k <= spec.bin1; ++k) {
                const float rk = re[size_t(k)];
                const float ik = im[size_t(k)];
                const float m2 = rk * rk + ik * ik;
                sumSq += m2;
                if (m2 > peakSq)
                    peakSq = m2;
            }
            const float rms = std::sqrt(sumSq / float(spec.bin1 - spec.bin0 + 1)) * norm;
            const float peak = std::sqrt(peakSq) * norm;
            mag = 0.65f * rms + 0.35f * peak;
        }
        return std::log1p(mag * spec.tilt * 22.0f);
    };

    if (n == AudioSpectrum::kFftSize && sampleRate == AudioSpectrum::kSampleRate &&
        bandCount == AudioSpectrum::kBandCount) {
        const auto &specs = defaultBandSpecs();
        for (int b = 0; b < bandCount; ++b)
            out[b] = evalBand(specs[size_t(b)]);
        return;
    }

    const float binHz = float(sampleRate) / float(n);
    const float fMin = 32.0f;
    const float fMax = qMin(15500.0f, float(sampleRate) * 0.45f);
    const float logRatio = std::log(fMax / fMin);
    for (int b = 0; b < bandCount; ++b) {
        const float t0 = float(b) / float(bandCount);
        const float t1 = float(b + 1) / float(bandCount);
        const float fb0 = (fMin * std::exp(logRatio * t0)) / binHz;
        const float fb1 = (fMin * std::exp(logRatio * t1)) / binHz;
        const int bin0 = qBound(1, int(std::floor(fb0)), half - 1);
        const int bin1 = qBound(bin0, int(std::ceil(fb1)), half - 1);
        const BandSpec spec{bin0, bin1, qBound(1.0f, 0.5f * (fb0 + fb1), float(half - 1)),
                            1.0f + 2.2f * std::pow(t0, 1.35f)};
        out[b] = evalBand(spec);
    }
}

} // namespace

#ifdef KONOS_HAS_PULSE
struct AudioSpectrum::Capture {
    AudioSpectrum *owner = nullptr;
    quint64 gen = 0;
    pa_threaded_mainloop *ml = nullptr;
    pa_context *ctx = nullptr;
    pa_stream *stream = nullptr;
    pa_operation *queryOp = nullptr;
    uint32_t monitoredIdx = PA_INVALID_INDEX;
    bool usingFallback = false;
    uint32_t foundIdx = PA_INVALID_INDEX;
    bool foundUncorked = false;
    bool corked = false;
    QByteArray pidStr;

    void setCorked(bool c)
    {
        corked = c;
        if (stream && pa_stream_get_state(stream) == PA_STREAM_READY) {
            if (pa_operation *op = pa_stream_cork(stream, c ? 1 : 0, nullptr, nullptr))
                pa_operation_unref(op);
        }
    }

    void cancelQuery()
    {
        if (queryOp) {
            pa_operation_cancel(queryOp);
            pa_operation_unref(queryOp);
            queryOp = nullptr;
        }
    }

    void closeStream()
    {
        if (!stream)
            return;
        pa_stream_set_read_callback(stream, nullptr, nullptr);
        pa_stream_set_state_callback(stream, nullptr, nullptr);
        pa_stream_disconnect(stream);
        pa_stream_unref(stream);
        stream = nullptr;
        monitoredIdx = PA_INVALID_INDEX;
        usingFallback = false;
    }

    static void onRead(pa_stream *s, size_t nbytes, void *userdata)
    {
        auto *cap = static_cast<Capture *>(userdata);
        const void *data = nullptr;
        size_t len = nbytes;
        while (pa_stream_peek(s, &data, &len) >= 0 && len > 0) {
            if (data) {
                const int samples = int(len / sizeof(float));
                if (samples > 0)
                    cap->owner->pushSamples(static_cast<const float *>(data), samples);
            }
            pa_stream_drop(s);
            len = 0;
        }
    }

    static void onStreamState(pa_stream *s, void *userdata)
    {
        auto *cap = static_cast<Capture *>(userdata);
        const pa_stream_state_t st = pa_stream_get_state(s);
        if (st == PA_STREAM_READY && s == cap->stream) {
            if (bool(pa_stream_is_corked(s)) != cap->corked) {
                if (pa_operation *op = pa_stream_cork(s, cap->corked ? 1 : 0, nullptr, nullptr))
                    pa_operation_unref(op);
            }
        } else if (st == PA_STREAM_FAILED && s == cap->stream) {
            const bool wasMonitored = !cap->usingFallback;
            cap->closeStream();
            if (wasMonitored && cap->ctx && pa_context_get_state(cap->ctx) == PA_CONTEXT_READY)
                cap->openStream(PA_INVALID_INDEX); // fall back to default monitor
        }
    }

    void openStream(uint32_t sinkInputIdx)
    {
        if (!ctx || pa_context_get_state(ctx) != PA_CONTEXT_READY)
            return;
        if (stream && ((sinkInputIdx != PA_INVALID_INDEX && !usingFallback && monitoredIdx == sinkInputIdx) ||
                       (sinkInputIdx == PA_INVALID_INDEX && usingFallback)))
            return;
        closeStream();

        pa_sample_spec ss{};
        ss.format = PA_SAMPLE_FLOAT32LE;
        ss.rate = AudioSpectrum::kSampleRate;
        ss.channels = 1;

        pa_proplist *props = pa_proplist_new();
        pa_proplist_sets(props, PA_PROP_APPLICATION_NAME, "Konos");
        pa_proplist_sets(props, PA_PROP_MEDIA_ROLE, "analysis");
        stream = pa_stream_new_with_proplist(ctx, "Visualizer", &ss, nullptr, props);
        pa_proplist_free(props);
        if (!stream)
            return;

        pa_stream_set_read_callback(stream, onRead, this);
        pa_stream_set_state_callback(stream, onStreamState, this);

        pa_buffer_attr attr{};
        attr.maxlength = UINT32_MAX;
        attr.tlength = UINT32_MAX;
        attr.prebuf = UINT32_MAX;
        attr.minreq = UINT32_MAX;
        // ~11.6 ms fragments (~86 Hz) so FFT targets refresh faster than 60 FPS
        // without setting PA_STREAM_ADJUST_LATENCY (never renegotiates PipeWire quantum).
        attr.fragsize = 512 * sizeof(float);

        // Omit PA_STREAM_ADJUST_LATENCY so PipeWire never forces a graph
        // quantum renegotiation (which would glitch live audio playback).
        const auto flags = pa_stream_flags_t(PA_STREAM_DONT_INHIBIT_AUTO_SUSPEND |
                                             (corked ? PA_STREAM_START_CORKED : PA_STREAM_NOFLAGS));
        if (sinkInputIdx != PA_INVALID_INDEX && pa_stream_set_monitor_stream(stream, sinkInputIdx) == 0) {
            monitoredIdx = sinkInputIdx;
            usingFallback = false;
            if (pa_stream_connect_record(stream, nullptr, &attr, flags) != 0) {
                closeStream();
                openStream(PA_INVALID_INDEX);
            }
        } else {
            monitoredIdx = PA_INVALID_INDEX;
            usingFallback = true;
            if (pa_stream_connect_record(stream, "@DEFAULT_MONITOR@", &attr, flags) != 0)
                closeStream();
        }
    }

    static void onSinkInputInfo(pa_context *, const pa_sink_input_info *info, int eol, void *userdata)
    {
        auto *cap = static_cast<Capture *>(userdata);
        if (eol < 0) {
            if (cap->queryOp) {
                pa_operation_unref(cap->queryOp);
                cap->queryOp = nullptr;
            }
            if (!cap->stream && cap->ctx && pa_context_get_state(cap->ctx) == PA_CONTEXT_READY)
                cap->openStream(PA_INVALID_INDEX);
            return;
        }
        if (eol > 0) {
            if (cap->queryOp) {
                pa_operation_unref(cap->queryOp);
                cap->queryOp = nullptr;
            }
            if (cap->foundIdx != PA_INVALID_INDEX)
                cap->openStream(cap->foundIdx);
            else if (!cap->stream)
                cap->openStream(PA_INVALID_INDEX);
            return;
        }
        if (!info || !info->proplist)
            return;
        const char *pid = pa_proplist_gets(info->proplist, PA_PROP_APPLICATION_PROCESS_ID);
        if (pid && cap->pidStr == pid) {
            const bool uncorked = !info->corked;
            if (cap->foundIdx == PA_INVALID_INDEX || (uncorked && !cap->foundUncorked)) {
                cap->foundIdx = info->index;
                cap->foundUncorked = uncorked;
            }
        }
    }

    void querySinkInputs()
    {
        if (!ctx || pa_context_get_state(ctx) != PA_CONTEXT_READY)
            return;
        cancelQuery();
        foundIdx = PA_INVALID_INDEX;
        foundUncorked = false;
        queryOp = pa_context_get_sink_input_info_list(ctx, onSinkInputInfo, this);
    }

    static void onSubscribe(pa_context *, pa_subscription_event_type_t t, uint32_t idx, void *userdata)
    {
        auto *cap = static_cast<Capture *>(userdata);
        const auto facility = t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;
        const auto kind = t & PA_SUBSCRIPTION_EVENT_TYPE_MASK;
        if (facility == PA_SUBSCRIPTION_EVENT_SINK_INPUT) {
            if (kind == PA_SUBSCRIPTION_EVENT_REMOVE && idx == cap->monitoredIdx) {
                cap->closeStream();
                cap->querySinkInputs();
            } else if (kind == PA_SUBSCRIPTION_EVENT_NEW) {
                cap->querySinkInputs();
            } else if (kind == PA_SUBSCRIPTION_EVENT_CHANGE &&
                       (cap->usingFallback || cap->monitoredIdx == PA_INVALID_INDEX || idx == cap->monitoredIdx)) {
                cap->querySinkInputs();
            }
        } else if (facility == PA_SUBSCRIPTION_EVENT_SERVER && cap->usingFallback) {
            // Default sink may have changed: re-resolve @DEFAULT_MONITOR@.
            cap->closeStream();
            cap->openStream(PA_INVALID_INDEX);
        }
    }

    static void onContextState(pa_context *c, void *userdata)
    {
        auto *cap = static_cast<Capture *>(userdata);
        const pa_context_state_t st = pa_context_get_state(c);
        if (st == PA_CONTEXT_READY) {
            pa_context_set_subscribe_callback(c, onSubscribe, cap);
            if (pa_operation *op = pa_context_subscribe(
                    c, pa_subscription_mask_t(PA_SUBSCRIPTION_MASK_SINK_INPUT | PA_SUBSCRIPTION_MASK_SERVER),
                    nullptr, nullptr))
                pa_operation_unref(op);
            cap->querySinkInputs();
        } else if (st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) {
            const quint64 gen = cap->gen;
            QMetaObject::invokeMethod(cap->owner, [owner = cap->owner, gen] {
                if (!owner->m_active || owner->m_captureGen != gen)
                    return;
                owner->stopCapture();
                owner->m_reconnectTimer.start(600);
            }, Qt::QueuedConnection);
        }
    }
};
#else
struct AudioSpectrum::Capture {};
#endif

QString AudioSpectrum::normalizeMode(const QString &mode)
{
    if (mode.isEmpty())
        return {};
    if (mode == QLatin1String("spectrum") || mode == QLatin1String("mirror") || mode == QLatin1String("wave"))
        return mode;
    if (mode == QLatin1String("scope"))
        return QStringLiteral("wave");
    return QStringLiteral("spectrum");
}

AudioSpectrum::AudioSpectrum(QObject *parent)
    : QObject(parent),
      m_bars(kBandCount, 0.0f),
      m_peaks(kBandCount, 0.0f),
      m_peakHold(kBandCount, 0.0f),
      m_peakVel(kBandCount, 0.0f),
      m_wave(kWavePoints, 0.0f)
{
    m_clock.start();
    m_reconnectTimer.setSingleShot(true);
    connect(&m_reconnectTimer, &QTimer::timeout, this, [this] {
        if (m_active && !m_capture)
            startCapture();
    });
}

AudioSpectrum::~AudioSpectrum()
{
    m_reconnectTimer.stop();
    stopCapture();
}

void AudioSpectrum::setActive(bool active)
{
    if (m_active == active)
        return;
    m_active = active;
    m_reconnectTimer.stop();
    if (active && !m_directFeed)
        startCapture();
    else
        stopCapture();
}

void AudioSpectrum::setDirectFeed(bool direct)
{
    if (m_directFeed == direct)
        return;
    m_directFeed = direct;
    m_reconnectTimer.stop();
    if (m_directFeed) {
        stopCapture();
    } else if (m_active) {
        m_sampleRate.store(kSampleRate, std::memory_order_relaxed);
        startCapture();
    }
}

void AudioSpectrum::pushDirectSamples(const float *samples, int count, int sampleRate)
{
    if (!m_directFeed || !m_active || !m_playing)
        return;
    if (sampleRate >= 8000 && sampleRate <= 384000)
        m_sampleRate.store(sampleRate, std::memory_order_relaxed);
    pushSamples(samples, count);
}

void AudioSpectrum::setPlaying(bool playing)
{
    if (m_playing == playing)
        return;
    m_playing = playing;
#ifdef KONOS_HAS_PULSE
    if (m_capture && m_capture->ml) {
        pa_threaded_mainloop_lock(m_capture->ml);
        m_capture->setCorked(!playing);
        pa_threaded_mainloop_unlock(m_capture->ml);
    }
#endif
}

void AudioSpectrum::startCapture()
{
#ifdef KONOS_HAS_PULSE
    if (m_capture)
        return;
    auto *cap = new Capture;
    cap->owner = this;
    cap->gen = ++m_captureGen;
    cap->corked = !m_playing;
    cap->pidStr = QByteArray::number(QCoreApplication::applicationPid());
    cap->ml = pa_threaded_mainloop_new();
    if (!cap->ml) {
        delete cap;
        return;
    }
    pa_mainloop_api *api = pa_threaded_mainloop_get_api(cap->ml);
    cap->ctx = pa_context_new(api, "Konos");
    if (!cap->ctx) {
        pa_threaded_mainloop_free(cap->ml);
        delete cap;
        return;
    }
    pa_context_set_state_callback(cap->ctx, Capture::onContextState, cap);
    const bool connected = pa_context_connect(cap->ctx, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) >= 0;
    if (!connected || pa_threaded_mainloop_start(cap->ml) < 0) {
        pa_context_set_state_callback(cap->ctx, nullptr, nullptr);
        if (connected)
            pa_context_disconnect(cap->ctx);
        pa_context_unref(cap->ctx);
        pa_threaded_mainloop_free(cap->ml);
        delete cap;
        return;
    }
    m_capture = cap;
#endif
}

void AudioSpectrum::stopCapture()
{
    ++m_captureGen;
#ifdef KONOS_HAS_PULSE
    if (!m_capture)
        return;
    Capture *cap = m_capture;
    m_capture = nullptr;
    pa_threaded_mainloop_lock(cap->ml);
    cap->cancelQuery();
    cap->closeStream();
    if (cap->ctx) {
        pa_context_set_subscribe_callback(cap->ctx, nullptr, nullptr);
        pa_context_set_state_callback(cap->ctx, nullptr, nullptr);
        pa_context_disconnect(cap->ctx);
        pa_context_unref(cap->ctx);
        cap->ctx = nullptr;
    }
    pa_threaded_mainloop_unlock(cap->ml);
    pa_threaded_mainloop_stop(cap->ml);
    pa_threaded_mainloop_free(cap->ml);
    delete cap;
#endif
    {
        QMutexLocker lock(&m_ringMutex);
        m_ring.fill(0.0f);
        m_ringPos = 0;
    }
    m_lastAudioMs.store(-1000, std::memory_order_relaxed);
    m_lastBandSeq = 0;
    m_lastWaveSeq = 0;
    m_lastTargets.fill(0.0f);
    m_lastWaveTarget.fill(0.0f);
}

void AudioSpectrum::pushSamples(const float *samples, int count)
{
    if (!samples || count <= 0)
        return;
    QMutexLocker lock(&m_ringMutex);
    if (count >= kFftSize) {
        std::memcpy(m_ring.data(), samples + (count - kFftSize), size_t(kFftSize) * sizeof(float));
        m_ringPos = 0;
    } else {
        const int first = qMin(count, kFftSize - m_ringPos);
        std::memcpy(m_ring.data() + m_ringPos, samples, size_t(first) * sizeof(float));
        if (count > first)
            std::memcpy(m_ring.data(), samples + first, size_t(count - first) * sizeof(float));
        m_ringPos = (m_ringPos + count) % kFftSize;
    }
    m_ringSeq.fetch_add(1, std::memory_order_release);
    m_lastAudioMs.store(m_clock.elapsed(), std::memory_order_relaxed);
}

QVector<float> AudioSpectrum::computeBands(const float *samples, int count, int sampleRate, int bandCount)
{
    const int nBands = qMax(1, bandCount);
    QVector<float> bands(nBands, 0.0f);
    if (bandCount > 0)
        computeBandsInto(samples, count, sampleRate, bands.data(), bandCount);
    return bands;
}

bool AudioSpectrum::step(float dt, const QString &mode)
{
    dt = qBound(0.001f, dt, 0.1f);
    const bool needWave = mode.isEmpty() || mode == QLatin1String("wave");
    const bool needBands = mode.isEmpty() || mode != QLatin1String("wave");

    std::array<float, kBandCount> target{};
    std::array<float, kWavePoints> waveTarget{};

    const qint64 now = m_clock.elapsed();
    const bool fresh = m_active && m_playing && (now - m_lastAudioMs.load(std::memory_order_relaxed)) < 250;
    if (fresh) {
        m_waveElapsed = qMin(m_waveElapsed + dt, 0.25f);
        m_bandElapsed = qMin(m_bandElapsed + dt, 0.25f);
        const quint64 seq = m_ringSeq.load(std::memory_order_acquire);
        const bool computeWave = needWave && seq != m_lastWaveSeq;
        const bool computeBands = needBands && seq != m_lastBandSeq;
        std::array<float, kFftSize> linear{};
        if (computeWave || computeBands) {
            QMutexLocker lock(&m_ringMutex);
            const int tail = kFftSize - m_ringPos;
            std::memcpy(linear.data(), m_ring.data() + m_ringPos, size_t(tail) * sizeof(float));
            if (m_ringPos > 0)
                std::memcpy(linear.data() + tail, m_ring.data(), size_t(m_ringPos) * sizeof(float));
        }

        if (computeWave) {
            const float waveDt = m_waveElapsed;
            m_waveElapsed = 0.0f;
            m_lastWaveSeq = seq;
            m_lastWaveTarget.fill(0.0f);
            // Extract a rising-zero-crossing-aligned oscilloscope slice (~17 ms) with smooth AGC.
            constexpr int kWaveSpan = 768;
            int start = kFftSize - kWaveSpan;
            for (int i = kFftSize - kWaveSpan - 1; i >= kFftSize - kWaveSpan - 512 && i > 0; --i) {
                if (linear[size_t(i - 1)] <= 0.0f && linear[size_t(i)] > 0.0f) {
                    start = i;
                    break;
                }
            }
            float wMax = 0.0f;
            for (int i = 0; i < kWaveSpan; ++i)
                wMax = qMax(wMax, std::abs(linear[size_t(start + i)]));
            if (wMax > 0.002f) {
                if (wMax > m_wavePeak)
                    m_wavePeak += (wMax - m_wavePeak) * (1.0f - std::exp(-waveDt / 0.06f));
                else
                    m_wavePeak += (wMax - m_wavePeak) * (1.0f - std::exp(-waveDt / 1.4f));
                const float inv = 1.0f / qMax(0.06f, m_wavePeak * 1.15f);
                for (int i = 0; i < kWavePoints; ++i) {
                    const float pos = float(i) * float(kWaveSpan - 1) / float(kWavePoints - 1);
                    const int idx = int(pos);
                    const float frac = pos - float(idx);
                    const float s = linear[size_t(start + idx)] +
                                    (linear[size_t(start + qMin(idx + 1, kWaveSpan - 1))] - linear[size_t(start + idx)]) * frac;
                    m_lastWaveTarget[size_t(i)] = qBound(-1.0f, s * inv, 1.0f);
                }
            }
        }
        if (needWave)
            waveTarget = m_lastWaveTarget;

        if (computeBands) {
            const float bandDt = m_bandElapsed;
            m_bandElapsed = 0.0f;
            m_lastBandSeq = seq;
            m_lastTargets.fill(0.0f);
            std::array<float, kBandCount> raw{};
            computeBandsInto(linear.data(), kFftSize, m_sampleRate.load(std::memory_order_relaxed), raw.data(), kBandCount);
            float frameMax = 0.0f;
            for (float v : raw)
                frameMax = qMax(frameMax, v);

            if (frameMax > 0.015f) {
                // Smooth automatic gain control: quick to avoid clipping, slow to relax on quiet passages.
                if (frameMax > m_agcPeak)
                    m_agcPeak += (frameMax - m_agcPeak) * (1.0f - std::exp(-bandDt / 0.08f));
                else
                    m_agcPeak += (frameMax - m_agcPeak) * (1.0f - std::exp(-bandDt / 1.8f));
                const float scale = 1.0f / qMax(0.28f, m_agcPeak * 1.08f);
                for (int i = 0; i < kBandCount; ++i) {
                    const float prev = i > 0 ? raw[size_t(i - 1)] : raw[size_t(i)];
                    const float next = i + 1 < kBandCount ? raw[size_t(i + 1)] : raw[size_t(i)];
                    const float smoothed = 0.15f * prev + 0.70f * raw[size_t(i)] + 0.15f * next;
                    m_lastTargets[size_t(i)] = qBound(0.0f, smoothed * scale, 1.0f);
                }
            }
        }
        if (needBands)
            target = m_lastTargets;
    } else {
        m_waveElapsed = 0.0f;
        m_bandElapsed = 0.0f;
    }

    const float attackAlpha = 1.0f - std::exp(-dt / 0.024f);
    const float decayAlpha = 1.0f - std::exp(-dt / 0.130f);
    const float waveAlpha = 1.0f - std::exp(-dt / (fresh ? 0.022f : 0.095f));
    bool anyVisible = false;

    for (int i = 0; i < kWavePoints; ++i) {
        m_wave[i] += (waveTarget[size_t(i)] - m_wave[i]) * waveAlpha;
        if (std::abs(m_wave[i]) < 0.002f)
            m_wave[i] = 0.0f;
        else
            anyVisible = true;
    }

    for (int i = 0; i < kBandCount; ++i) {
        const float t = target[size_t(i)];
        float &b = m_bars[i];
        b += (t - b) * (t > b ? attackAlpha : decayAlpha);
        if (b < 0.002f)
            b = 0.0f;

        float &pk = m_peaks[i];
        if (b >= pk) {
            pk = b;
            m_peakHold[i] = 0.22f;
            m_peakVel[i] = 0.0f;
        } else if (m_peakHold[i] > 0.0f) {
            m_peakHold[i] -= dt;
        } else {
            m_peakVel[i] += 2.6f * dt;
            pk = qMax(b, pk - m_peakVel[i] * dt);
            if (pk < 0.002f)
                pk = 0.0f;
        }
        if (b > 0.0f || pk > 0.0f)
            anyVisible = true;
    }
    return anyVisible;
}
