#include "pipewireout.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

#ifdef KONOS_HAS_PIPEWIRE
#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>
#include <spa/pod/builder.h>
#endif

namespace {

constexpr int kMaxChannels = 8;

#ifdef KONOS_HAS_PIPEWIRE
void ensurePipeWireInit()
{
    static std::once_flag once;
    std::call_once(once, [] { pw_init(nullptr, nullptr); });
}

spa_audio_channel defaultChannelPosition(int index, int channels)
{
    if (channels == 1)
        return SPA_AUDIO_CHANNEL_MONO;
    if (channels == 2)
        return index == 0 ? SPA_AUDIO_CHANNEL_FL : SPA_AUDIO_CHANNEL_FR;
    static constexpr spa_audio_channel kMap[8] = {
        SPA_AUDIO_CHANNEL_FL,   SPA_AUDIO_CHANNEL_FR,   SPA_AUDIO_CHANNEL_FC, SPA_AUDIO_CHANNEL_LFE,
        SPA_AUDIO_CHANNEL_RL,   SPA_AUDIO_CHANNEL_RR,   SPA_AUDIO_CHANNEL_SL, SPA_AUDIO_CHANNEL_SR,
    };
    return index >= 0 && index < 8 ? kMap[index] : SPA_AUDIO_CHANNEL_UNKNOWN;
}
#endif

} // namespace

struct PipeWireOut::Impl {
#ifdef KONOS_HAS_PIPEWIRE
    PipeWireOut *owner = nullptr;
    pw_thread_loop *loop = nullptr;
    pw_stream *stream = nullptr;
    pw_stream_events events{};

    static void onProcess(void *userdata)
    {
        auto *impl = static_cast<Impl *>(userdata);
        if (!impl || !impl->stream || !impl->owner)
            return;

        pw_buffer *b = pw_stream_dequeue_buffer(impl->stream);
        if (!b)
            return;

        spa_buffer *buf = b->buffer;
        if (!buf || buf->n_datas < 1 || !buf->datas[0].data) {
            pw_stream_queue_buffer(impl->stream, b);
            return;
        }

        const int channels = std::max(1, impl->owner->m_format.channels);
        const uint32_t stride = uint32_t(channels) * uint32_t(sizeof(float));
        uint32_t maxFrames = buf->datas[0].maxsize / stride;
        if (b->requested > 0 && b->requested < maxFrames)
            maxFrames = uint32_t(b->requested);
        if (maxFrames == 0) {
            pw_stream_queue_buffer(impl->stream, b);
            return;
        }

        // Snapshot PipeWire graph latency for sample-accurate clock reporting.
        // pwt.delay is in graph ticks (pwt.rate), while queued & buffered are in stream frames.
        pw_time pwt{};
        if (pw_stream_get_time_n(impl->stream, &pwt, sizeof(pwt)) == 0 && pwt.rate.denom > 0) {
            const double graphDelaySec = double(pwt.delay) * double(pwt.rate.num) / double(pwt.rate.denom);
            const qint64 graphFrames = qint64(std::llround(std::clamp(graphDelaySec, 0.0, 2.0) * impl->owner->m_format.sampleRate));
            const qint64 streamFrames = qint64(pwt.queued) + qint64(pwt.buffered);
            impl->owner->m_hwDelayFrames.store(std::max<qint64>(0, graphFrames + streamFrames),
                                               std::memory_order_relaxed);
        }

        auto *dst = static_cast<float *>(buf->datas[0].data);
        impl->owner->processFrames(dst, int(maxFrames));

        b->size = maxFrames;
        buf->datas[0].chunk->offset = 0;
        buf->datas[0].chunk->stride = int32_t(stride);
        buf->datas[0].chunk->size = maxFrames * stride;
        pw_stream_queue_buffer(impl->stream, b);
    }

    static void onStateChanged(void *userdata, pw_stream_state, pw_stream_state state, const char *)
    {
        auto *impl = static_cast<Impl *>(userdata);
        if (!impl || !impl->owner)
            return;
        if (state == PW_STREAM_STATE_ERROR) {
            impl->owner->m_streamError.store(true, std::memory_order_release);
            impl->owner->m_drained.store(true, std::memory_order_release);
        }
    }
#endif
};

PipeWireOut::PipeWireOut() = default;

PipeWireOut::~PipeWireOut()
{
    close();
}

float PipeWireOut::volumePercentToGain(int percent)
{
    const float p = std::clamp(float(percent) / 100.0f, 0.0f, 1.25f);
    // Cubic perceptual curve matches PipeWire/PulseAudio loudness feel (100% == 1.0).
    return p * p * p;
}

bool PipeWireOut::open(const Format &fmt, const QString &deviceId, bool dummyMode)
{
    close();

    Format clean;
    clean.sampleRate = std::clamp(fmt.sampleRate, 8000, 384000);
    clean.channels = std::clamp(fmt.channels, 1, kMaxChannels);
    m_format = clean;

    m_ring.assign(size_t(kCapacityFrames) * size_t(clean.channels), 0.0f);
    m_monoScratch.resize(kCapacityFrames, 0.0f);
    m_read.store(0, std::memory_order_relaxed);
    m_write.store(0, std::memory_order_relaxed);
    m_flushReq.store(0, std::memory_order_relaxed);
    m_flushAck.store(0, std::memory_order_relaxed);
    m_pendingBaseFrames.store(0, std::memory_order_relaxed);
    m_baseFrames.store(0, std::memory_order_relaxed);
    m_consumedFrames.store(0, std::memory_order_relaxed);
    m_hwDelayFrames.store(0, std::memory_order_relaxed);
    m_lastProcessNs.store(0, std::memory_order_relaxed);
    m_lastProcessHadAudio.store(false, std::memory_order_relaxed);
    m_lastReportedFrames.store(0, std::memory_order_relaxed);
    m_paused.store(false, std::memory_order_relaxed);
    m_eof.store(false, std::memory_order_relaxed);
    m_drained.store(false, std::memory_order_relaxed);
    m_streamError.store(false, std::memory_order_relaxed);
    m_currentGain = 0.0f;
    m_pauseRamp = 0.0f;

#ifndef KONOS_HAS_PIPEWIRE
    Q_UNUSED(deviceId);
    m_dummy = true;
    m_open.store(true, std::memory_order_release);
    return true;
#else
    if (dummyMode) {
        m_dummy = true;
        m_open.store(true, std::memory_order_release);
        return true;
    }

    ensurePipeWireInit();
    auto *impl = new Impl;
    impl->owner = this;
    impl->loop = pw_thread_loop_new("konos-audio", nullptr);
    if (!impl->loop) {
        delete impl;
        return false;
    }

    pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Playback",
        PW_KEY_MEDIA_ROLE, "Music",
        PW_KEY_APP_NAME, "Konos",
        PW_KEY_APP_ID, "konos",
        PW_KEY_NODE_NAME, "Konos",
        nullptr);
    if (!deviceId.isEmpty())
        pw_properties_set(props, PW_KEY_TARGET_OBJECT, deviceId.toUtf8().constData());

    impl->events.version = PW_VERSION_STREAM_EVENTS;
    impl->events.process = &Impl::onProcess;
    impl->events.state_changed = &Impl::onStateChanged;

    pw_thread_loop_lock(impl->loop);
    impl->stream = pw_stream_new_simple(
        pw_thread_loop_get_loop(impl->loop),
        "Konos Audio",
        props,
        &impl->events,
        impl);

    if (!impl->stream) {
        pw_thread_loop_unlock(impl->loop);
        pw_thread_loop_destroy(impl->loop);
        delete impl;
        return false;
    }

    uint8_t podBuf[1024];
    spa_pod_builder b{};
    b.data = podBuf;
    b.size = sizeof(podBuf);

    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_F32;
    info.flags = SPA_AUDIO_FLAG_NONE;
    info.rate = uint32_t(clean.sampleRate);
    info.channels = uint32_t(clean.channels);
    for (int ch = 0; ch < clean.channels; ++ch)
        info.position[ch] = uint32_t(defaultChannelPosition(ch, clean.channels));

    const spa_pod *params[1];
    params[0] = spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info);

    const auto flags = pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                                       PW_STREAM_FLAG_RT_PROCESS);
    const int rc = pw_stream_connect(impl->stream, PW_DIRECTION_OUTPUT, PW_ID_ANY, flags, params, 1);
    pw_thread_loop_unlock(impl->loop);

    if (rc != 0 || pw_thread_loop_start(impl->loop) != 0) {
        pw_thread_loop_lock(impl->loop);
        pw_stream_destroy(impl->stream);
        pw_thread_loop_unlock(impl->loop);
        pw_thread_loop_destroy(impl->loop);
        delete impl;
        return false;
    }

    {
        QMutexLocker lock(&m_implMutex);
        m_impl = impl;
    }
    m_dummy = false;
    m_open.store(true, std::memory_order_release);
    return true;
#endif
}

void PipeWireOut::close()
{
    m_open.store(false, std::memory_order_release);
    m_lastProcessNs.store(0, std::memory_order_relaxed);
    m_lastProcessHadAudio.store(false, std::memory_order_relaxed);
#ifdef KONOS_HAS_PIPEWIRE
    Impl *impl = nullptr;
    {
        QMutexLocker lock(&m_implMutex);
        impl = m_impl;
        m_impl = nullptr;
    }
    if (impl) {
        if (impl->loop) {
            pw_thread_loop_stop(impl->loop);
            if (impl->stream) {
                pw_stream_destroy(impl->stream);
                impl->stream = nullptr;
            }
            pw_thread_loop_destroy(impl->loop);
            impl->loop = nullptr;
        }
        delete impl;
    }
#endif
    m_dummy = false;
    m_ring.clear();
    m_ring.shrink_to_fit();
}

int PipeWireOut::bufferedFrames() const
{
    const uint32_t w = m_write.load(std::memory_order_acquire);
    const uint32_t r = m_read.load(std::memory_order_acquire);
    return int((w - r) & kCapacityMask);
}

int PipeWireOut::writeFrames(const float *interleaved, int frames)
{
    if (!m_open.load(std::memory_order_acquire) || !interleaved || frames <= 0)
        return 0;

    // Wait for the RT consumer to acknowledge any pending flush before pushing new PCM
    // (dummy mode completes flushes synchronously in flush()).
    if (m_flushReq.load(std::memory_order_acquire) != m_flushAck.load(std::memory_order_acquire))
        return 0;

    const uint32_t w = m_write.load(std::memory_order_relaxed);
    const uint32_t r = m_read.load(std::memory_order_acquire);
    const uint32_t used = (w - r) & kCapacityMask;
    const uint32_t avail = kCapacityMask - used;
    const uint32_t toWrite = std::min(uint32_t(frames), avail);
    if (toWrite == 0)
        return 0;

    const int ch = m_format.channels;
    const uint32_t first = std::min(toWrite, kCapacityFrames - w);
    std::memcpy(m_ring.data() + size_t(w) * size_t(ch), interleaved,
                size_t(first) * size_t(ch) * sizeof(float));
    if (toWrite > first) {
        const uint32_t second = toWrite - first;
        std::memcpy(m_ring.data(), interleaved + size_t(first) * size_t(ch),
                    size_t(second) * size_t(ch) * sizeof(float));
    }
    m_write.store((w + toWrite) & kCapacityMask, std::memory_order_release);
    m_drained.store(false, std::memory_order_relaxed);
    return int(toWrite);
}

void PipeWireOut::setPaused(bool paused)
{
    const bool prev = m_paused.exchange(paused, std::memory_order_acq_rel);
    if (prev == paused)
        return;
    m_lastProcessHadAudio.store(false, std::memory_order_release);
    m_lastProcessNs.store(0, std::memory_order_release);
#ifdef KONOS_HAS_PIPEWIRE
    QMutexLocker lock(&m_implMutex);
    if (m_impl && m_impl->loop && m_impl->stream) {
        pw_thread_loop_lock(m_impl->loop);
        pw_stream_set_active(m_impl->stream, !paused);
        pw_thread_loop_unlock(m_impl->loop);
    }
#endif
}

namespace {
constexpr uint64_t kReportedFrameMask = (uint64_t(1) << 40) - 1ULL;
constexpr uint64_t kReportedGenMask = (uint64_t(1) << 24) - 1ULL;

inline uint64_t packReportedFrames(uint64_t flushGen, qint64 frames)
{
    const uint64_t clamped = uint64_t(std::max<qint64>(0, frames)) & kReportedFrameMask;
    return ((flushGen & kReportedGenMask) << 40) | clamped;
}
} // namespace

void PipeWireOut::flush(qint64 newBaseFrames)
{
    m_eof.store(false, std::memory_order_relaxed);
    m_drained.store(false, std::memory_order_relaxed);
    m_lastProcessHadAudio.store(false, std::memory_order_release);
    m_lastProcessNs.store(0, std::memory_order_release);
    m_pendingBaseFrames.store(newBaseFrames, std::memory_order_release);
    const uint64_t seq = m_flushReq.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (m_dummy) {
        m_read.store(m_write.load(std::memory_order_relaxed), std::memory_order_release);
        m_baseFrames.store(newBaseFrames, std::memory_order_release);
        m_consumedFrames.store(0, std::memory_order_release);
        m_lastReportedFrames.store(packReportedFrames(seq, newBaseFrames), std::memory_order_release);
        m_flushAck.store(seq, std::memory_order_release);
        m_pauseRamp = 0.0f;
    }
#ifdef KONOS_HAS_PIPEWIRE
    else {
        QMutexLocker lock(&m_implMutex);
        if (m_impl && m_impl->loop && m_impl->stream) {
            pw_thread_loop_lock(m_impl->loop);
            if (!m_paused.load(std::memory_order_acquire))
                pw_stream_flush(m_impl->stream, false);
            pw_thread_loop_unlock(m_impl->loop);
        }
    }
#endif
}

void PipeWireOut::setFinished(bool eof)
{
    m_eof.store(eof, std::memory_order_release);
    if (eof && bufferedFrames() == 0)
        m_drained.store(true, std::memory_order_release);
}

bool PipeWireOut::isDrained() const
{
    return m_eof.load(std::memory_order_acquire) && m_drained.load(std::memory_order_acquire);
}

void PipeWireOut::setVolume(float linearGain)
{
    m_targetGain.store(std::clamp(linearGain, 0.0f, 4.0f), std::memory_order_relaxed);
}

void PipeWireOut::setMuted(bool muted)
{
    m_muted.store(muted, std::memory_order_relaxed);
}

void PipeWireOut::setStereoMode(int mode)
{
    m_stereoMode.store(mode, std::memory_order_relaxed);
}

void PipeWireOut::setPcmTap(PcmTap tap)
{
    const bool clearing = !tap;
    {
        QMutexLocker lock(&m_tapMutex);
        m_tap = std::move(tap);
    }
    if (clearing) {
        // Wait for any in-flight RT callback using the previous tap to exit before
        // callers destroy the tap's target (e.g. AudioSpectrum).
        while (m_tapInFlight.load(std::memory_order_acquire) > 0)
            std::this_thread::yield();
    }
}

qint64 PipeWireOut::playedFrames() const
{
    // If a flush has been requested and not yet processed by the RT consumer,
    // return the pending base cleanly without mixing old consumedFrames.
    const uint64_t seq = m_flushReq.load(std::memory_order_acquire);
    if (seq != m_flushAck.load(std::memory_order_acquire))
        return m_pendingBaseFrames.load(std::memory_order_acquire);
    const qint64 base = m_baseFrames.load(std::memory_order_acquire);
    const qint64 consumed = m_consumedFrames.load(std::memory_order_acquire);
    const qint64 delay = m_dummy ? 0 : m_hwDelayFrames.load(std::memory_order_relaxed);
    const qint64 net = std::max<qint64>(0, consumed - delay);
    qint64 frames = std::max<qint64>(0, base + net);
    if (!m_dummy && net > 0 && m_open.load(std::memory_order_acquire) && !m_paused.load(std::memory_order_acquire) &&
        !m_drained.load(std::memory_order_acquire) && m_lastProcessHadAudio.load(std::memory_order_acquire)) {
        const qint64 lastNs = m_lastProcessNs.load(std::memory_order_acquire);
        if (lastNs > 0) {
            const qint64 nowNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                    .count();
            const qint64 dtNs = std::clamp<qint64>(nowNs - lastNs, 0, 25000000LL);
            frames += (dtNs * qint64(m_format.sampleRate)) / 1000000000LL;
        }
    }
    // Re-check flush sequence so we never return a torn (base, consumed) pair or
    // overwrite a newer backward-seek flush with a pre-seek frame count.
    if (m_flushReq.load(std::memory_order_acquire) != seq)
        return m_pendingBaseFrames.load(std::memory_order_acquire);

    // Enforce monotonic progression within the same flush generation.
    const uint64_t genTag = seq & kReportedGenMask;
    const uint64_t desired = packReportedFrames(seq, frames);
    uint64_t prev = m_lastReportedFrames.load(std::memory_order_acquire);
    while (true) {
        if ((prev >> 40) != genTag)
            return m_pendingBaseFrames.load(std::memory_order_acquire);
        const qint64 prevFrames = qint64(prev & kReportedFrameMask);
        if (frames <= prevFrames)
            return prevFrames;
        if (m_lastReportedFrames.compare_exchange_weak(prev, desired, std::memory_order_acq_rel,
                                                       std::memory_order_acquire))
            return frames;
    }
}

qint64 PipeWireOut::playedTimeMs() const
{
    const int rate = m_format.sampleRate;
    return rate > 0 ? (playedFrames() * 1000) / rate : 0;
}

void PipeWireOut::applyFlushIfPending()
{
    const uint64_t req = m_flushReq.load(std::memory_order_acquire);
    if (req != m_flushAck.load(std::memory_order_relaxed)) {
        m_read.store(m_write.load(std::memory_order_acquire), std::memory_order_release);
        const qint64 newBase = m_pendingBaseFrames.load(std::memory_order_acquire);
        m_baseFrames.store(newBase, std::memory_order_release);
        m_consumedFrames.store(0, std::memory_order_release);
        m_lastReportedFrames.store(packReportedFrames(req, newBase), std::memory_order_release);
        m_lastProcessNs.store(0, std::memory_order_relaxed);
        m_lastProcessHadAudio.store(false, std::memory_order_relaxed);
        m_pauseRamp = 0.0f;
        m_flushAck.store(req, std::memory_order_release);
    }
}

void PipeWireOut::processFrames(float *dst, int frames)
{
    applyFlushIfPending();

    const int ch = std::max(1, m_format.channels);
    const size_t totalSamples = size_t(frames) * size_t(ch);

    if (m_paused.load(std::memory_order_acquire)) {
        std::memset(dst, 0, totalSamples * sizeof(float));
        m_lastProcessHadAudio.store(false, std::memory_order_release);
        m_pauseRamp = 0.0f;
        return;
    }

    const uint32_t r = m_read.load(std::memory_order_relaxed);
    const uint32_t w = m_write.load(std::memory_order_acquire);
    const uint32_t avail = (w - r) & kCapacityMask;
    const uint32_t toRead = std::min(uint32_t(frames), avail);

    if (toRead > 0) {
        const uint32_t first = std::min(toRead, kCapacityFrames - r);
        std::memcpy(dst, m_ring.data() + size_t(r) * size_t(ch), size_t(first) * size_t(ch) * sizeof(float));
        if (toRead > first) {
            const uint32_t second = toRead - first;
            std::memcpy(dst + size_t(first) * size_t(ch), m_ring.data(),
                        size_t(second) * size_t(ch) * sizeof(float));
        }
        m_read.store((r + toRead) & kCapacityMask, std::memory_order_release);
        m_consumedFrames.fetch_add(qint64(toRead), std::memory_order_release);
        if (!m_dummy) {
            const qint64 nowNs =
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                    .count();
            m_lastProcessNs.store(nowNs, std::memory_order_release);
            m_lastProcessHadAudio.store(true, std::memory_order_release);
        }
    } else if (!m_dummy) {
        m_lastProcessHadAudio.store(false, std::memory_order_release);
    }

    if (int(toRead) < frames) {
        const size_t zeroSamples = size_t(frames - int(toRead)) * size_t(ch);
        std::memset(dst + size_t(toRead) * size_t(ch), 0, zeroSamples * sizeof(float));
        if (m_eof.load(std::memory_order_acquire) && avail == toRead)
            m_drained.store(true, std::memory_order_release);
    }

    // Apply stereo routing (Stereo=1, Reverse=2, Left=3, Right=4, Dolby=5) for stereo streams.
    const int stereoMode = m_stereoMode.load(std::memory_order_relaxed);
    if (ch == 2 && stereoMode != 1 && toRead > 0) {
        for (uint32_t i = 0; i < toRead; ++i) {
            float l = dst[size_t(i) * 2];
            float rr = dst[size_t(i) * 2 + 1];
            switch (stereoMode) {
            case 2: // Reverse
                dst[size_t(i) * 2] = rr;
                dst[size_t(i) * 2 + 1] = l;
                break;
            case 3: // Left only
                dst[size_t(i) * 2] = l;
                dst[size_t(i) * 2 + 1] = l;
                break;
            case 4: // Right only
                dst[size_t(i) * 2] = rr;
                dst[size_t(i) * 2 + 1] = rr;
                break;
            case 5: { // Dolby-like center/side mix
                const float mid = 0.5f * (l + rr);
                const float side = 0.35f * (l - rr);
                dst[size_t(i) * 2] = mid + side;
                dst[size_t(i) * 2 + 1] = mid - side;
                break;
            }
            default:
                break;
            }
        }
    }

    // Direct in-process mono PCM tap (pre-volume, so visualizer works even at low volume).
    if (toRead > 0) {
        m_tapInFlight.fetch_add(1, std::memory_order_acq_rel);
        PcmTap tap;
        if (m_tapMutex.tryLock()) {
            tap = m_tap;
            m_tapMutex.unlock();
        }
        if (tap) {
            const uint32_t tapFrames = std::min<uint32_t>(toRead, uint32_t(m_monoScratch.size()));
            const float invCh = 1.0f / float(ch);
            for (uint32_t i = 0; i < tapFrames; ++i) {
                float sum = 0.0f;
                const float *frame = dst + size_t(i) * size_t(ch);
                for (int c = 0; c < ch; ++c)
                    sum += frame[c];
                m_monoScratch[i] = sum * invCh;
            }
            tap(m_monoScratch.data(), int(tapFrames), m_format.sampleRate);
        }
        m_tapInFlight.fetch_sub(1, std::memory_order_release);
    }

    // Click-free gain & resume ramp (~5 ms ramp at 48 kHz = 240 samples).
    const float wantGain = m_muted.load(std::memory_order_relaxed) ? 0.0f : m_targetGain.load(std::memory_order_relaxed);
    const float rampStep = 1.0f / float(std::max(64, m_format.sampleRate / 200));
    const float gainStep = 1.0f / float(std::max(128, m_format.sampleRate / 100));

    for (uint32_t i = 0; i < toRead; ++i) {
        if (m_pauseRamp < 1.0f)
            m_pauseRamp = std::min(1.0f, m_pauseRamp + rampStep);
        const float diff = wantGain - m_currentGain;
        if (std::abs(diff) <= gainStep)
            m_currentGain = wantGain;
        else
            m_currentGain += (diff > 0.0f ? gainStep : -gainStep);

        const float g = m_currentGain * m_pauseRamp;
        float *frame = dst + size_t(i) * size_t(ch);
        for (int c = 0; c < ch; ++c)
            frame[c] *= g;
    }
    // Reset fade-in ramp after an underrun so resuming audio doesn't click.
    if (int(toRead) < frames)
        m_pauseRamp = 0.0f;
}

int PipeWireOut::drainDummy(int maxFrames)
{
    if (!m_dummy || !m_open.load(std::memory_order_acquire) || maxFrames <= 0)
        return 0;
    const int n = std::min(maxFrames, 4096);
    const size_t need = size_t(n) * size_t(std::max(1, m_format.channels));
    if (m_dummyScratch.size() < need)
        m_dummyScratch.resize(need, 0.0f);
    const qint64 before = m_consumedFrames.load(std::memory_order_relaxed);
    processFrames(m_dummyScratch.data(), n);
    return int(m_consumedFrames.load(std::memory_order_relaxed) - before);
}

QList<QPair<QString, QString>> PipeWireOut::listDevices()
{
    QList<QPair<QString, QString>> out;
#ifdef KONOS_HAS_PIPEWIRE
    ensurePipeWireInit();
    pw_main_loop *loop = pw_main_loop_new(nullptr);
    if (!loop)
        return out;
    pw_context *ctx = pw_context_new(pw_main_loop_get_loop(loop), nullptr, 0);
    if (!ctx) {
        pw_main_loop_destroy(loop);
        return out;
    }
    pw_core *core = pw_context_connect(ctx, nullptr, 0);
    if (!core) {
        pw_context_destroy(ctx);
        pw_main_loop_destroy(loop);
        return out;
    }

    struct EnumState {
        pw_main_loop *loop = nullptr;
        QList<QPair<QString, QString>> *out = nullptr;
        int syncSeq = 0;
        bool done = false;
    } st{loop, &out, 0, false};

    pw_registry *reg = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    if (!reg) {
        pw_core_disconnect(core);
        pw_context_destroy(ctx);
        pw_main_loop_destroy(loop);
        return out;
    }
    spa_hook regListener{};
    pw_registry_events regEvents{};
    regEvents.version = PW_VERSION_REGISTRY_EVENTS;
    regEvents.global = [](void *data, uint32_t, uint32_t, const char *type, uint32_t, const spa_dict *props) {
        if (!props || !type || std::strcmp(type, PW_TYPE_INTERFACE_Node) != 0)
            return;
        const char *mediaClass = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        if (!mediaClass || std::strcmp(mediaClass, "Audio/Sink") != 0)
            return;
        const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        const char *desc = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
        if (name && *name) {
            auto *s = static_cast<EnumState *>(data);
            s->out->append({QString::fromUtf8(name), QString::fromUtf8(desc && *desc ? desc : name)});
        }
    };
    pw_registry_add_listener(reg, &regListener, &regEvents, &st);

    spa_hook coreListener{};
    pw_core_events coreEvents{};
    coreEvents.version = PW_VERSION_CORE_EVENTS;
    coreEvents.done = [](void *data, uint32_t id, int seq) {
        auto *s = static_cast<EnumState *>(data);
        if (id == PW_ID_CORE && seq == s->syncSeq)
            s->done = true;
    };
    pw_core_add_listener(core, &coreListener, &coreEvents, &st);

    st.syncSeq = pw_core_sync(core, PW_ID_CORE, 0);
    pw_loop *rawLoop = pw_main_loop_get_loop(loop);
    pw_loop_enter(rawLoop);
    // Bounded poll (up to ~150 ms) so enumeration never blocks UI if daemon is busy.
    for (int i = 0; i < 15 && !st.done; ++i)
        pw_loop_iterate(rawLoop, 10);
    pw_loop_leave(rawLoop);

    spa_hook_remove(&coreListener);
    spa_hook_remove(&regListener);
    pw_proxy_destroy(reinterpret_cast<pw_proxy *>(reg));
    pw_core_disconnect(core);
    pw_context_destroy(ctx);
    pw_main_loop_destroy(loop);
#endif
    return out;
}
