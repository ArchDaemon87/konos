#include "nativeaudiodsp.h"

#include <QStringList>

#include <algorithm>
#include <cmath>
#include <cstring>

extern "C" {
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
}

namespace {

QString buildAtempo(float rate)
{
    rate = std::clamp(rate, 0.25f, 4.0f);
    if (std::abs(rate - 1.0f) < 0.005f)
        return {};
    QStringList parts;
    float r = rate;
    while (r > 2.0f) {
        parts << QStringLiteral("atempo=2.0");
        r *= 0.5f;
    }
    while (r < 0.5f) {
        parts << QStringLiteral("atempo=0.5");
        r *= 2.0f;
    }
    parts << QStringLiteral("atempo=%1").arg(double(r), 0, 'f', 4);
    return parts.join(QLatin1Char(','));
}

double dbToLinear(double db)
{
    return std::pow(10.0, db / 20.0);
}

} // namespace

NativeAudioDsp::NativeAudioDsp()
{
    m_inFrame = av_frame_alloc();
    m_outFrame = av_frame_alloc();
}

NativeAudioDsp::~NativeAudioDsp()
{
    reset();
    av_frame_free(&m_outFrame);
    av_frame_free(&m_inFrame);
}

QString NativeAudioDsp::buildFilterSpec(float rate, const EffectsData &ed, int sampleRate, bool timeStretch)
{
    QStringList chain;

    // 1. Playback speed: pitch-preserving atempo (default) or pitch-shifting asetrate.
    rate = std::clamp(rate, 0.25f, 4.0f);
    if (std::abs(rate - 1.0f) >= 0.005f) {
        if (timeStretch) {
            if (const QString tempo = buildAtempo(rate); !tempo.isEmpty())
                chain << tempo;
        } else {
            const int sr = sampleRate > 0 ? sampleRate : 48000;
            const int shifted = std::clamp(int(std::lround(double(sr) * double(rate))), 4000, 384000);
            chain << QStringLiteral("asetrate=%1,aresample=%2").arg(shifted).arg(sr);
        }
    }

    // 2. 10-band ISO graphic equalizer (+ preamp; 12.0 dB = unity gain).
    if (ed.eqEnabled) {
        const float preampDb = std::clamp(ed.eqPreamp - 12.0f, -20.0f, 20.0f);
        if (std::abs(preampDb) > 0.05f)
            chain << QStringLiteral("volume=%1dB").arg(double(preampDb), 0, 'f', 2);
        static constexpr int kFreqs[Effects::kEqBandCount] = {60, 170, 310, 600, 1000, 3000, 6000, 12000, 14000, 16000};
        const int passes = ed.eqTwoPass ? 2 : 1;
        for (int pass = 0; pass < passes; ++pass) {
            for (int i = 0; i < Effects::kEqBandCount && i < ed.eqBands.size(); ++i) {
                const float g = std::clamp(ed.eqBands[i], -20.0f, 20.0f) / float(passes);
                if (std::abs(g) > 0.05f) {
                    chain << QStringLiteral("equalizer=f=%1:t=o:w=1.0:g=%2")
                                 .arg(kFreqs[i])
                                 .arg(double(g), 0, 'f', 2);
                }
            }
        }
    }

    // 3. Dynamic range compressor (FFmpeg acompressor uses linear threshold/knee/makeup).
    if (ed.compEnabled) {
        const double threshold = std::clamp(dbToLinear(std::clamp(double(ed.compThreshold), -30.0, 0.0)), 0.001, 1.0);
        const double ratio = std::clamp(double(ed.compRatio), 1.0, 20.0);
        const double attack = std::clamp(double(ed.compAttack), 0.01, 2000.0);
        const double release = std::clamp(double(ed.compRelease), 0.01, 9000.0);
        const double knee = std::clamp(dbToLinear(std::clamp(double(ed.compKnee), 0.0, 10.0)), 1.0, 8.0);
        const double makeup = std::clamp(dbToLinear(std::clamp(double(ed.compMakeup), 0.0, 24.0)), 1.0, 64.0);
        const QString det = ed.compRmsPeak >= 0.5f ? QStringLiteral("peak") : QStringLiteral("rms");
        chain << QStringLiteral("acompressor=threshold=%1:ratio=%2:attack=%3:release=%4:knee=%5:makeup=%6:detection=%7")
                     .arg(threshold, 0, 'f', 5)
                     .arg(ratio, 0, 'f', 2)
                     .arg(attack, 0, 'f', 2)
                     .arg(release, 0, 'f', 2)
                     .arg(knee, 0, 'f', 3)
                     .arg(makeup, 0, 'f', 3)
                     .arg(det);
    }

    // 4. Spatial audio: headphone binaural crossfeed (bs2b/crossfeed) or room reverb (aecho).
    if (ed.spatialEnabled) {
        if (ed.spatialMode == 0) {
            if (avfilter_get_by_name("bs2b"))
                chain << QStringLiteral("bs2b=profile=jmeier");
            else if (avfilter_get_by_name("crossfeed"))
                chain << QStringLiteral("crossfeed=strength=0.25:range=0.5");
        } else {
            const double size = std::clamp(double(ed.reverbSize), 0.5, 10.0);
            const double wet = std::clamp(double(ed.reverbWet) / 10.0, 0.05, 1.0);
            const double dry = std::clamp(double(ed.reverbDry) / 10.0, 0.1, 1.0);
            const double damp = std::clamp(double(ed.reverbDamp) / 10.0, 0.0, 0.95);
            const int d1 = std::max(10, int(std::lround(size * 18.0)));
            const int d2 = std::max(20, int(std::lround(size * 37.0)));
            const double dec1 = std::clamp(wet * (1.0 - damp * 0.45), 0.05, 0.85);
            const double dec2 = std::clamp(dec1 * 0.55, 0.03, 0.65);
            chain << QStringLiteral("aecho=in_gain=%1:out_gain=%2:delays=%3|%4:decays=%5|%6")
                         .arg(dry, 0, 'f', 2)
                         .arg(std::clamp(dry * 0.65 + wet * 0.35, 0.2, 1.0), 0, 'f', 2)
                         .arg(d1)
                         .arg(d2)
                         .arg(dec1, 0, 'f', 2)
                         .arg(dec2, 0, 'f', 2);
            const double width = std::clamp(double(ed.reverbWidth) / 5.0, 0.2, 2.5);
            if (std::abs(width - 1.0) > 0.05 && avfilter_get_by_name("extrastereo"))
                chain << QStringLiteral("extrastereo=m=%1").arg(width, 0, 'f', 2);
        }
    }

    // 5. Stereo widening (matches EffectsData parameters 1:1).
    if (ed.widenEnabled) {
        const double delay = std::clamp(double(ed.widenDelay), 1.0, 100.0);
        const double feedback = std::clamp(double(ed.widenFeedback), 0.0, 0.9);
        const double crossfeed = std::clamp(double(ed.widenCrossfeed), 0.0, 0.8);
        const double drymix = std::clamp(double(ed.widenDry), 0.0, 1.0);
        chain << QStringLiteral("stereowiden=delay=%1:feedback=%2:crossfeed=%3:drymix=%4")
                     .arg(delay, 0, 'f', 2)
                     .arg(feedback, 0, 'f', 3)
                     .arg(crossfeed, 0, 'f', 3)
                     .arg(drymix, 0, 'f', 3);
    }

    // 6. Real-time volume normalization (dynamic audio normalizer).
    if (ed.normalize)
        chain << QStringLiteral("dynaudnorm=f=250:g=15:p=0.9:m=6.0");

    if (chain.isEmpty())
        return {};

    // Guarantee packed interleaved stereo float32 output regardless of intermediate filter formats.
    chain << QStringLiteral("aformat=sample_fmts=flt:channel_layouts=stereo:sample_rates=%1").arg(sampleRate);
    return chain.join(QLatin1Char(','));
}

void NativeAudioDsp::reset()
{
    avfilter_graph_free(&m_graph);
    m_src = nullptr;
    m_sink = nullptr;
    if (m_inFrame)
        av_frame_unref(m_inFrame);
    if (m_outFrame)
        av_frame_unref(m_outFrame);
    m_nextPts = 0;
    m_spec.clear();
}

bool NativeAudioDsp::init(int sampleRate, QString filterSpec)
{
    // Copy by value before reset() clears m_spec (so dsp.init(sr, dsp.spec()) is safe).
    reset();
    m_sampleRate = sampleRate > 0 ? sampleRate : 48000;
    if (filterSpec.isEmpty())
        return true;

    m_graph = avfilter_graph_alloc();
    if (!m_graph)
        return false;

    const AVFilter *abuffer = avfilter_get_by_name("abuffer");
    const AVFilter *abuffersink = avfilter_get_by_name("abuffersink");
    if (!abuffer || !abuffersink) {
        reset();
        return false;
    }

    const QByteArray args =
        QStringLiteral("time_base=1/%1:sample_rate=%1:sample_fmt=flt:channel_layout=stereo").arg(m_sampleRate).toUtf8();
    if (avfilter_graph_create_filter(&m_src, abuffer, "in", args.constData(), nullptr, m_graph) < 0 ||
        avfilter_graph_create_filter(&m_sink, abuffersink, "out", nullptr, nullptr, m_graph) < 0) {
        reset();
        return false;
    }

    AVFilterInOut *outputs = avfilter_inout_alloc();
    AVFilterInOut *inputs = avfilter_inout_alloc();
    if (!outputs || !inputs) {
        avfilter_inout_free(&outputs);
        avfilter_inout_free(&inputs);
        reset();
        return false;
    }
    outputs->name = av_strdup("in");
    outputs->filter_ctx = m_src;
    outputs->pad_idx = 0;
    outputs->next = nullptr;
    inputs->name = av_strdup("out");
    inputs->filter_ctx = m_sink;
    inputs->pad_idx = 0;
    inputs->next = nullptr;

    const QByteArray bytes = filterSpec.toUtf8();
    const int rc = avfilter_graph_parse_ptr(m_graph, bytes.constData(), &inputs, &outputs, nullptr);
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);
    if (rc < 0 || avfilter_graph_config(m_graph, nullptr) < 0) {
        reset();
        return false;
    }

    m_spec = filterSpec;
    return true;
}

bool NativeAudioDsp::process(const float *pcm, int frames, const OutputFn &onOut)
{
    if (frames <= 0)
        return true;
    if (!m_graph || !m_inFrame || !m_outFrame)
        return onOut(pcm, frames);

    av_frame_unref(m_inFrame);
    m_inFrame->format = AV_SAMPLE_FMT_FLT;
    m_inFrame->sample_rate = m_sampleRate;
    av_channel_layout_default(&m_inFrame->ch_layout, 2);
    m_inFrame->nb_samples = frames;
    m_inFrame->pts = m_nextPts;
    m_nextPts += frames;
    if (av_frame_get_buffer(m_inFrame, 0) < 0)
        return onOut(pcm, frames);
    std::memcpy(m_inFrame->data[0], pcm, size_t(frames) * 2 * sizeof(float));

    if (av_buffersrc_add_frame_flags(m_src, m_inFrame, 0) < 0)
        return onOut(pcm, frames);

    while (av_buffersink_get_frame(m_sink, m_outFrame) >= 0) {
        const bool ok = onOut(reinterpret_cast<const float *>(m_outFrame->data[0]), m_outFrame->nb_samples);
        av_frame_unref(m_outFrame);
        if (!ok)
            return false;
    }
    return true;
}

void NativeAudioDsp::flush(const OutputFn &onOut)
{
    if (!m_graph || !m_outFrame)
        return;
    if (av_buffersrc_add_frame(m_src, nullptr) >= 0) {
        while (av_buffersink_get_frame(m_sink, m_outFrame) >= 0) {
            const bool ok = onOut(reinterpret_cast<const float *>(m_outFrame->data[0]), m_outFrame->nb_samples);
            av_frame_unref(m_outFrame);
            if (!ok)
                break;
        }
    }
}
