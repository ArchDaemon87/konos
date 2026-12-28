#include "audiospectrum.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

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

std::array<BandSpec, AudioSpectrum::kBandCount> buildBandSpecs(int sampleRate, int n)
{
    std::array<BandSpec, AudioSpectrum::kBandCount> out{};
    const int half = n / 2;
    const float binHz = float(sampleRate) / float(n);
    constexpr float fMin = 32.0f;
    const float fMax = qMin(15500.0f, float(sampleRate) * 0.45f);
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
}

const std::array<BandSpec, AudioSpectrum::kBandCount> &cachedBandSpecs(int sampleRate, int n)
{
    static const auto specs48k = buildBandSpecs(48000, AudioSpectrum::kFftSize);
    static const auto specs44k = buildBandSpecs(44100, AudioSpectrum::kFftSize);
    if (n == AudioSpectrum::kFftSize) {
        if (sampleRate == 48000)
            return specs48k;
        if (sampleRate == 44100)
            return specs44k;
    }
    static std::mutex cacheMu;
    static int cachedSr = 0;
    static int cachedN = 0;
    static std::array<BandSpec, AudioSpectrum::kBandCount> cached{};
    std::lock_guard<std::mutex> lock(cacheMu);
    if (cachedSr != sampleRate || cachedN != n) {
        cached = buildBandSpecs(sampleRate, n);
        cachedSr = sampleRate;
        cachedN = n;
    }
    return cached;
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

    if (bandCount == AudioSpectrum::kBandCount) {
        const auto &specs = cachedBandSpecs(sampleRate, n);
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
}

AudioSpectrum::~AudioSpectrum()
{
    clearRing();
}

void AudioSpectrum::setActive(bool active)
{
    if (m_active.exchange(active, std::memory_order_acq_rel) == active)
        return;
    if (!active)
        clearRing();
}

void AudioSpectrum::setDirectFeed(bool direct)
{
    m_directFeed.store(direct, std::memory_order_release);
}

void AudioSpectrum::pushDirectSamples(const float *samples, int count, int sampleRate)
{
    if (!m_directFeed.load(std::memory_order_acquire) || !m_active.load(std::memory_order_acquire) ||
        !m_playing.load(std::memory_order_acquire))
        return;
    if (sampleRate >= 8000 && sampleRate <= 384000)
        m_sampleRate.store(sampleRate, std::memory_order_relaxed);
    pushSamples(samples, count);
}

void AudioSpectrum::setPlaying(bool playing)
{
    m_playing.store(playing, std::memory_order_release);
}

void AudioSpectrum::clearRing()
{
    m_lastAudioMs.store(-1000, std::memory_order_relaxed);
    m_validSamples.store(0, std::memory_order_release);
    const quint64 seq = m_ringSeq.load(std::memory_order_acquire) & ~quint64(1);
    m_lastBandSeq = seq;
    m_lastWaveSeq = seq;
    m_lastTargets.fill(0.0f);
    m_lastWaveTarget.fill(0.0f);
}

void AudioSpectrum::pushSamples(const float *samples, int count)
{
    if (!samples || count <= 0)
        return;
    // Lock-free seqlock SPSC append: safe to call directly from PipeWire's RT thread.
    if (count > int(kRingCap)) {
        samples += (count - int(kRingCap));
        count = int(kRingCap);
    }
    const quint64 seq = m_ringSeq.load(std::memory_order_relaxed);
    m_ringSeq.store(seq + 1, std::memory_order_relaxed); // odd: write in progress
    std::atomic_thread_fence(std::memory_order_release);
    uint32_t w = m_ringWrite.load(std::memory_order_relaxed);
    const uint32_t pos = w & kRingMask;
    const uint32_t first = std::min(uint32_t(count), kRingCap - pos);
    std::memcpy(m_ring.data() + pos, samples, size_t(first) * sizeof(float));
    if (uint32_t(count) > first)
        std::memcpy(m_ring.data(), samples + first, size_t(uint32_t(count) - first) * sizeof(float));
    m_ringWrite.store(w + uint32_t(count), std::memory_order_release);
    const uint32_t prevValid = m_validSamples.load(std::memory_order_relaxed);
    m_validSamples.store(std::min<uint32_t>(kRingCap, prevValid + uint32_t(count)), std::memory_order_release);
    m_ringSeq.store(seq + 2, std::memory_order_release); // even: stable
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
    const bool fresh = m_active.load(std::memory_order_acquire) && m_playing.load(std::memory_order_acquire) && (now - m_lastAudioMs.load(std::memory_order_relaxed)) < 250;
    if (fresh) {
        m_waveElapsed = qMin(m_waveElapsed + dt, 0.25f);
        m_bandElapsed = qMin(m_bandElapsed + dt, 0.25f);
        quint64 seq = m_ringSeq.load(std::memory_order_acquire);
        const bool stable = (seq & 1u) == 0u;
        bool computeWave = stable && needWave && seq != m_lastWaveSeq;
        bool computeBands = stable && needBands && seq != m_lastBandSeq;
        std::array<float, kFftSize> linear{};
        if (computeWave || computeBands) {
            bool snapshotOk = false;
            for (int tries = 0; tries < 3; ++tries) {
                const quint64 s1 = m_ringSeq.load(std::memory_order_acquire);
                if (s1 & 1u)
                    continue;
                const uint32_t w = m_ringWrite.load(std::memory_order_acquire);
                const uint32_t valid = std::min<uint32_t>(m_validSamples.load(std::memory_order_acquire), uint32_t(kFftSize));
                if (valid < uint32_t(kFftSize))
                    linear.fill(0.0f);
                if (valid > 0) {
                    const uint32_t start = (w - valid) & kRingMask;
                    const uint32_t first = std::min(valid, kRingCap - start);
                    float *dst = linear.data() + (uint32_t(kFftSize) - valid);
                    std::memcpy(dst, m_ring.data() + start, size_t(first) * sizeof(float));
                    if (valid > first)
                        std::memcpy(dst + first, m_ring.data(), size_t(valid - first) * sizeof(float));
                }
                std::atomic_thread_fence(std::memory_order_acquire);
                const quint64 s2 = m_ringSeq.load(std::memory_order_relaxed);
                if (s1 == s2) {
                    seq = s1;
                    snapshotOk = true;
                    break;
                }
            }
            if (!snapshotOk) {
                computeWave = false;
                computeBands = false;
            }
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
