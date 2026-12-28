#include "nativedisc.h"
#include "effects.h"
#include "nativeaudiodsp.h"
#include "prefs.h"

#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QMetaObject>
#include <QScopeGuard>
#include <QThread>
#include <QTime>
#include <QUrl>
#include <QWaitCondition>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/hwcontext.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#ifdef KONOS_HAS_CDIO
#include <cdio/paranoia/cdda.h>
#include <cdio/paranoia/paranoia.h>
#endif

#ifdef KONOS_HAS_DVDNAV
#include <dvdnav/dvdnav.h>
#endif

#ifdef KONOS_HAS_BLURAY
#include <libbluray/bluray.h>
#endif
}

namespace {

constexpr int kOutSampleRate = 48000;
constexpr int kOutChannels = 2;
constexpr int kCdSampleRate = 44100;
constexpr int kCdSectorsPerSec = 75;
constexpr int kCdFramesPerSector = 588; // 2352 bytes / (2 ch * 2 bytes)

QString dictStr(const AVDictionary *dict, std::initializer_list<const char *> keys)
{
    if (!dict)
        return {};
    for (const char *k : keys) {
        if (const AVDictionaryEntry *e = av_dict_get(dict, k, nullptr, 0); e && e->value && *e->value)
            return QString::fromUtf8(e->value).trimmed();
    }
    return {};
}

QString formatDiscStreamLabel(const AVStream *st, int indexWithinType)
{
    const QString title = dictStr(st->metadata, {"title"});
    const QString lang = dictStr(st->metadata, {"language"});
    const QString codec = QString::fromUtf8(avcodec_get_name(st->codecpar->codec_id)).toUpper();
    QString name = !title.isEmpty() ? title : QObject::tr("Track %1").arg(indexWithinType + 1);
    if (!lang.isEmpty() && !name.contains(lang, Qt::CaseInsensitive))
        name += QStringLiteral(" [%1]").arg(lang);
    else if (title.isEmpty() && !codec.isEmpty())
        name += QStringLiteral(" (%1)").arg(codec);
    return name;
}

AVPixelFormat selectDiscVaapiFmt(AVCodecContext *, const AVPixelFormat *pixFmts)
{
    for (const AVPixelFormat *p = pixFmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_VAAPI)
            return AV_PIX_FMT_VAAPI;
    }
    return pixFmts[0];
}

bool discCodecSupportsVaapi(const AVCodec *codec)
{
    if (!codec)
        return false;
    for (int i = 0;; ++i) {
        const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
        if (!cfg)
            break;
        if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) && cfg->device_type == AV_HWDEVICE_TYPE_VAAPI)
            return true;
    }
    return false;
}

// On-demand yadif deinterlacer (vital for 480i/576i DVDs; zero overhead on progressive video).
struct DiscDeintGraph {
    AVFilterGraph *graph = nullptr;
    AVFilterContext *src = nullptr;
    AVFilterContext *sink = nullptr;
    int width = 0, height = 0;
    AVPixelFormat pixFmt = AV_PIX_FMT_NONE;
    QString mode;

    void reset()
    {
        avfilter_graph_free(&graph);
        src = nullptr;
        sink = nullptr;
        width = height = 0;
        pixFmt = AV_PIX_FMT_NONE;
        mode.clear();
    }

    bool init(int w, int h, AVPixelFormat fmt, AVRational timeBase, AVRational sar, const QString &deintMode)
    {
        reset();
        if (w <= 0 || h <= 0 || fmt == AV_PIX_FMT_NONE)
            return false;
        graph = avfilter_graph_alloc();
        if (!graph)
            return false;
        const AVFilter *buffer = avfilter_get_by_name("buffer");
        const AVFilter *buffersink = avfilter_get_by_name("buffersink");
        if (!buffer || !buffersink) {
            reset();
            return false;
        }
        const int tbNum = timeBase.num > 0 ? timeBase.num : 1;
        const int tbDen = timeBase.den > 0 ? timeBase.den : 90000;
        const int sarNum = sar.num > 0 ? sar.num : 1;
        const int sarDen = sar.den > 0 ? sar.den : 1;
        const QByteArray args = QStringLiteral("video_size=%1x%2:pix_fmt=%3:time_base=%4/%5:pixel_aspect=%6/%7")
                                    .arg(w)
                                    .arg(h)
                                    .arg(int(fmt))
                                    .arg(tbNum)
                                    .arg(tbDen)
                                    .arg(sarNum)
                                    .arg(sarDen)
                                    .toUtf8();
        if (avfilter_graph_create_filter(&src, buffer, "in", args.constData(), nullptr, graph) < 0 ||
            avfilter_graph_create_filter(&sink, buffersink, "out", nullptr, nullptr, graph) < 0) {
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
        outputs->filter_ctx = src;
        outputs->pad_idx = 0;
        outputs->next = nullptr;
        inputs->name = av_strdup("out");
        inputs->filter_ctx = sink;
        inputs->pad_idx = 0;
        inputs->next = nullptr;
        const QByteArray spec = (deintMode == QLatin1String("yadif2x") || deintMode == QLatin1String("bob"))
                                    ? QByteArrayLiteral("yadif=mode=1:parity=-1:deint=0")
                                    : (deintMode == QLatin1String("auto")
                                           ? QByteArrayLiteral("yadif=mode=0:parity=-1:deint=1")
                                           : QByteArrayLiteral("yadif=mode=0:parity=-1:deint=0"));
        const int rc = avfilter_graph_parse_ptr(graph, spec.constData(), &inputs, &outputs, nullptr);
        avfilter_inout_free(&inputs);
        avfilter_inout_free(&outputs);
        if (rc < 0 || avfilter_graph_config(graph, nullptr) < 0) {
            reset();
            return false;
        }
        width = w;
        height = h;
        pixFmt = fmt;
        mode = deintMode;
        return true;
    }

    ~DiscDeintGraph() { reset(); }
};

inline uint32_t premultiplyArgb(uint32_t a, uint32_t rgb)
{
    if (a == 0)
        return 0;
    if (a >= 255u)
        return 0xFF000000u | (rgb & 0x00FFFFFFu);
    const uint32_t pr = (((rgb >> 16) & 0xFFu) * a + 127u) / 255u;
    const uint32_t pg = (((rgb >> 8) & 0xFFu) * a + 127u) / 255u;
    const uint32_t pb = ((rgb & 0xFFu) * a + 127u) / 255u;
    return (a << 24) | (pr << 16) | (pg << 8) | pb;
}

QByteArray formatDvdSubPalette(const std::array<uint32_t, 16> &clut)
{
    QByteArray out;
    out.reserve(16 * 7);
    for (int i = 0; i < 16; ++i) {
        if (i > 0)
            out.append(',');
        char hex[8];
        std::snprintf(hex, sizeof(hex), "%06x", clut[i] & 0x00FFFFFFu);
        out.append(hex, 6);
    }
    return out;
}

QImage bitmapRectToImage(const AVSubtitleRect *r)
{
    if (!r || r->type != SUBTITLE_BITMAP || r->w <= 0 || r->h <= 0 || !r->data[0] || !r->data[1])
        return {};
    const auto *pal = reinterpret_cast<const uint32_t *>(r->data[1]);
    QImage img(r->w, r->h, QImage::Format_ARGB32_Premultiplied);
    for (int y = 0; y < r->h; ++y) {
        const uint8_t *src = r->data[0] + size_t(y) * size_t(r->linesize[0]);
        auto *dst = reinterpret_cast<uint32_t *>(img.scanLine(y));
        for (int x = 0; x < r->w; ++x) {
            const uint32_t c = pal[src[x]];
            dst[x] = premultiplyArgb((c >> 24) & 0xFFu, c);
        }
    }
    return img;
}

// FFmpeg's dvdsub decoder drops or crops STA_DSP (0x01) menu SPUs whose normal-state
// SET_CONTR alpha is 0x0000 (standard DVD menu practice: buttons are invisible until
// highlighted by PCI btn_colit). Patch a copy of the SPU packet to FSTA_DSP (0x00)
// with opaque SET_CONTR so dvdsubdec decodes 100% of button artwork pixels, while
// returning the true original 4-bit normal alphas for unselected regions.
bool patchDvdMenuSpuPacket(const uint8_t *src, int size, std::vector<uint8_t> &outBuf,
                           std::array<uint8_t, 4> &origAlpha, bool &hasOrigAlpha)
{
    hasOrigAlpha = false;
    origAlpha = {0, 0, 0, 0};
    if (!src || size < 8)
        return false;
    outBuf.assign(src, src + size);
    const int spuSize = (int(outBuf[0]) << 8) | int(outBuf[1]);
    const int ctrlStart = (int(outBuf[2]) << 8) | int(outBuf[3]);
    if (spuSize < 8 || spuSize > size || ctrlStart < 4 || ctrlStart + 4 > spuSize)
        return false;

    int off = ctrlStart;
    for (int guard = 0; guard < 64 && off >= 4 && off + 4 <= spuSize; ++guard) {
        const int nextOff = (int(outBuf[off + 2]) << 8) | int(outBuf[off + 3]);
        int p = off + 4;
        while (p < spuSize) {
            const uint8_t cmd = outBuf[p++];
            if (cmd == 0xFF)
                break;
            switch (cmd) {
            case 0x00: // FSTA_DSP
            case 0x02: // STP_DSP
                break;
            case 0x01: // STA_DSP -> FSTA_DSP so dvdsubdec keeps full button bounds
                outBuf[p - 1] = 0x00;
                break;
            case 0x03: // SET_COLOR (2 bytes)
                if (p + 2 > spuSize)
                    p = spuSize;
                else
                    p += 2;
                break;
            case 0x04: // SET_CONTR (2 bytes: [a3<<4|a2, a1<<4|a0])
                if (p + 2 > spuSize) {
                    p = spuSize;
                } else {
                    if (!hasOrigAlpha) {
                        origAlpha[0] = outBuf[p + 1] & 0x0Fu;
                        origAlpha[1] = (outBuf[p + 1] >> 4) & 0x0Fu;
                        origAlpha[2] = outBuf[p] & 0x0Fu;
                        origAlpha[3] = (outBuf[p] >> 4) & 0x0Fu;
                        hasOrigAlpha = true;
                    }
                    outBuf[p] = 0xFF;
                    outBuf[p + 1] = 0xFF;
                    p += 2;
                }
                break;
            case 0x05: // SET_DAREA (6 bytes)
                p = (p + 6 <= spuSize) ? (p + 6) : spuSize;
                break;
            case 0x06: // SET_DSPXA (4 bytes)
                p = (p + 4 <= spuSize) ? (p + 4) : spuSize;
                break;
            case 0x07: { // CHG_COLCON (2-byte big-endian length including length field)
                if (p + 2 > spuSize) {
                    p = spuSize;
                    break;
                }
                const int len = (int(outBuf[p]) << 8) | int(outBuf[p + 1]);
                if (len < 2 || p + len > spuSize) {
                    p = spuSize;
                    break;
                }
                p += len;
                break;
            }
            default:
                p = spuSize;
                break;
            }
        }
        if (nextOff <= off || nextOff + 4 > spuSize)
            break;
        off = nextOff;
    }
    // FFmpeg's AVPacket contract requires AV_INPUT_BUFFER_PADDING_SIZE zero-padded trailing bytes.
    outBuf.resize(size_t(size) + AV_INPUT_BUFFER_PADDING_SIZE, 0);
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// NativeDiscPlayer::Session

class NativeDiscPlayer::Session : public QThread {
public:
    NativeDiscPlayer *owner = nullptr;
    quint64 gen = 0;
    ParsedLocation parsed;
    qint64 startMs = 0;
    bool startPaused = false;
    bool dummyOutput = false;
    bool wantHwDecode = true;
    QString deviceId;

    PipeWireOut out;
    std::atomic<bool> abort{false};
    std::atomic<bool> paused{false};
    std::atomic<qint64> seekTargetMs{-1};
    std::atomic<int> reqTitle{-1};
    std::atomic<int> reqChapter{-1};
    std::atomic<int> switchAudio{-2};
    std::atomic<int> switchVideo{-2};
    std::atomic<int> switchSub{-2};
    std::atomic<bool> filtersDirty{false};
    std::atomic<float> rate{1.0f};
    std::atomic<qint64> audioDelayMs{0};
    std::atomic<qint64> currentTimeMs{0};
    std::atomic<int> decodedVideoW{720};
    std::atomic<int> decodedVideoH{480};

    // Audio CD anchored clock (prevents timestamp jumps on rate change / non-1x seek).
    QMutex cdClockMutex;
    double cdBaseMediaMs = 0.0;
    qint64 cdBasePlayedFrames = 0;

    void anchorCdClock(double mediaMs)
    {
        QMutexLocker lock(&cdClockMutex);
        cdBaseMediaMs = mediaMs;
        cdBasePlayedFrames = out.playedFrames();
    }

    void updateCdRate(float oldRate, float newRate)
    {
        QMutexLocker lock(&cdClockMutex);
        const qint64 played = out.playedFrames();
        const qint64 delta = std::max<qint64>(0, played - cdBasePlayedFrames);
        cdBaseMediaMs += (double(delta) * 1000.0 / double(kOutSampleRate)) * double(oldRate);
        cdBasePlayedFrames = played;
        rate.store(newRate, std::memory_order_release);
    }

    qint64 cdTimeMs(qint64 durationMs)
    {
        QMutexLocker lock(&cdClockMutex);
        const qint64 played = out.playedFrames();
        const qint64 delta = std::max<qint64>(0, played - cdBasePlayedFrames);
        const double r = std::max(0.25, double(rate.load(std::memory_order_acquire)));
        const double ms = cdBaseMediaMs + (double(delta) * 1000.0 / double(kOutSampleRate)) * r;
        return std::clamp<qint64>(qint64(std::llround(ms)), 0, durationMs);
    }

    QMutex filterMutex;
    QString wantedFilterSpec;
    QString deinterlaceMode;

    QMutex wakeMutex;
    QWaitCondition wakeCond;

    // Non-blocking GUI -> DVD worker command queue (never locks dvdMutex on the GUI thread).
    struct DvdCmd {
        enum Type { Navigate, Menu, Pointer } type = Navigate;
        Nav nav = Nav::Activate;
        QPointF pos;
        bool click = false;
    };
    QMutex dvdCmdMutex;
    QList<DvdCmd> dvdCmds;

    // Interactive DVD nav state (owned by the DVD worker thread; mutex guards internal helpers).
    QMutex dvdMutex;
#ifdef KONOS_HAS_DVDNAV
    struct MenuSpuRect {
        int x = 0, y = 0, w = 0, h = 0;
        std::vector<uint8_t> pixels;         // 2-bit DVD SPU pixel codes (0..3)
        std::array<uint32_t, 4> normalPal{}; // premultiplied ARGB outside active button
    };
    struct MenuSpu {
        QSize canvas;
        QList<MenuSpuRect> rects;
        bool valid = false;
    };

    dvdnav_t *dvdNav = nullptr;
    pci_t lastPci{};
    bool hasPci = false;
    MenuSpu menuSpu;
    std::array<uint32_t, 16> dvdClut{};
    bool hasDvdClut = false;
    uint32_t activeHighlightBtn = 0;
    std::atomic<bool> stillInterrupt{false};
#endif

    void requestWake()
    {
        QMutexLocker lock(&wakeMutex);
        wakeCond.wakeAll();
    }

    void requestAbort()
    {
        abort.store(true, std::memory_order_release);
#ifdef KONOS_HAS_DVDNAV
        stillInterrupt.store(true, std::memory_order_release);
#endif
        requestWake();
    }

#ifdef KONOS_HAS_DVDNAV
    // Composites the DVD's native menu SPU bitmap using the active button's real
    // btn_colit color/alpha palette inside its bounding rect, falling back to a
    // clean selection box only when the menu has no visible SPU highlight artwork.
    void compositeMenuSpuLocked()
    {
        QRectF normRect;
        uint32_t btnColi = 0;
        bool hasBtnColi = false;
        int bx0 = 0, bx1 = -1, by0 = 0, by1 = -1;
        if (hasPci && lastPci.hli.hl_gi.btn_ns > 0 && activeHighlightBtn > 0) {
            dvdnav_highlight_area_t area{};
            bool gotArea =
                (dvdnav_get_highlight_area(&lastPci, int32_t(activeHighlightBtn), 0, &area) == DVDNAV_STATUS_OK &&
                 area.ex > area.sx && area.ey > area.sy);
            if (gotArea) {
                bx0 = int(area.sx);
                bx1 = int(area.ex);
                by0 = int(area.sy);
                by1 = int(area.ey);
                btnColi = area.palette;
                hasBtnColi = (btnColi != 0);
            } else {
                const int idx = int(activeHighlightBtn) - 1;
                if (idx >= 0 && idx < lastPci.hli.hl_gi.btn_ns && idx < 36) {
                    const btni_t &b = lastPci.hli.btnit[idx];
                    bx0 = int(b.x_start);
                    bx1 = int(b.x_end);
                    by0 = int(b.y_start);
                    by1 = int(b.y_end);
                    gotArea = (bx1 > bx0 && by1 > by0);
                    if (b.btn_coln >= 1 && b.btn_coln <= 3) {
                        btnColi = lastPci.hli.btn_colit.btn_coli[b.btn_coln - 1][0];
                        hasBtnColi = true;
                    }
                }
            }
            if (gotArea) {
                const double fw = std::max(320, decodedVideoW.load(std::memory_order_relaxed));
                const double fh = std::max(240, decodedVideoH.load(std::memory_order_relaxed));
                const double x0 = std::clamp(double(bx0) / fw, 0.0, 1.0);
                const double y0 = std::clamp(double(by0) / fh, 0.0, 1.0);
                const double x1 = std::clamp(double(bx1) / fw, 0.0, 1.0);
                const double y1 = std::clamp(double(by1) / fh, 0.0, 1.0);
                if (x1 > x0 && y1 > y0)
                    normRect = QRectF(x0, y0, x1 - x0, y1 - y0);
            }
        }

        if (menuSpu.valid && !menuSpu.rects.isEmpty()) {
            const bool useBtnPalette = hasBtnColi && hasDvdClut && bx1 > bx0 && by1 > by0;
            std::array<uint32_t, 4> selPal{};
            if (useBtnPalette) {
                for (int i = 0; i < 4; ++i) {
                    const uint32_t ci = (btnColi >> (16 + i * 4)) & 0xFu;
                    const uint32_t a = ((btnColi >> (i * 4)) & 0xFu) * 17u;
                    selPal[i] = premultiplyArgb(a, dvdClut[ci]);
                }
            }

            QList<NativeSubtitleRenderer::BitmapRect> rendered;
            int highlightedPixels = 0;
            for (const MenuSpuRect &r : menuSpu.rects) {
                if (r.w <= 0 || r.h <= 0 || int(r.pixels.size()) < r.w * r.h)
                    continue;
                QImage img(r.w, r.h, QImage::Format_ARGB32_Premultiplied);
                bool hasVisible = false;
                for (int ly = 0; ly < r.h; ++ly) {
                    const int gy = r.y + ly;
                    const bool inY = useBtnPalette && gy >= by0 && gy <= by1;
                    const uint8_t *src = r.pixels.data() + size_t(ly) * size_t(r.w);
                    auto *dst = reinterpret_cast<uint32_t *>(img.scanLine(ly));
                    for (int lx = 0; lx < r.w; ++lx) {
                        const uint8_t pIdx = src[lx] & 3u;
                        const int gx = r.x + lx;
                        uint32_t px;
                        if (inY && gx >= bx0 && gx <= bx1) {
                            px = selPal[pIdx];
                            if ((px >> 24) > 0)
                                ++highlightedPixels;
                        } else {
                            px = r.normalPal[pIdx];
                        }
                        if ((px >> 24) > 0)
                            hasVisible = true;
                        dst[lx] = px;
                    }
                }
                if (hasVisible)
                    rendered.append({std::move(img), r.x, r.y});
            }

            // Atomic update of menu SPU + highlight prevents intermediate flicker frames.
            if (gen == owner->m_sessionGen.load(std::memory_order_acquire)) {
                const bool showFallbackBox = (highlightedPixels == 0) && normRect.isValid();
                owner->m_subRenderer.setMenuOverlay(menuSpu.canvas, std::move(rendered),
                                                    showFallbackBox ? normRect : QRectF(), showFallbackBox);
            }
        } else if (gen == owner->m_sessionGen.load(std::memory_order_acquire)) {
            if (normRect.isValid())
                owner->m_subRenderer.setMenuHighlight(normRect, true);
            else
                owner->m_subRenderer.setMenuHighlight({}, false);
        }

        QMetaObject::invokeMethod(
            owner,
            [o = owner, g = gen] {
                if (o->m_sessionGen == g)
                    emit o->subtitleOverlayUpdated();
            },
            Qt::QueuedConnection);
    }

    void updateDvdHighlightLocked(uint32_t btnNum)
    {
        activeHighlightBtn = btnNum;
        compositeMenuSpuLocked();
    }
#endif

    bool ensureLivePciLocked()
    {
        if (!dvdNav)
            return false;
        if (!hasPci || lastPci.hli.hl_gi.btn_ns == 0) {
            if (const pci_t *live = dvdnav_get_current_nav_pci(dvdNav); live && live->hli.hl_gi.btn_ns > 0) {
                lastPci = *live;
                if ((lastPci.hli.hl_gi.hli_ss & 0x3u) == 0u)
                    lastPci.hli.hl_gi.hli_ss = 1u;
                hasPci = true;
            }
        }
        return hasPci && lastPci.hli.hl_gi.btn_ns > 0;
    }

    void handleNavigate(Nav nav)
    {
#ifdef KONOS_HAS_DVDNAV
        if (parsed.kind != Kind::Dvd)
            return;
        {
            QMutexLocker lock(&dvdCmdMutex);
            dvdCmds.append({DvdCmd::Navigate, nav, {}, false});
        }
        requestWake();
#else
        Q_UNUSED(nav);
#endif
    }

    bool handleDiscMenu()
    {
#ifdef KONOS_HAS_DVDNAV
        if (parsed.kind != Kind::Dvd)
            return false;
        {
            QMutexLocker lock(&dvdCmdMutex);
            dvdCmds.append({DvdCmd::Menu, Nav::Activate, {}, false});
        }
        requestWake();
        return true;
#else
        return false;
#endif
    }

    void handlePointer(QPointF framePos, bool click)
    {
#ifdef KONOS_HAS_DVDNAV
        if (parsed.kind != Kind::Dvd)
            return;
        {
            QMutexLocker lock(&dvdCmdMutex);
            // Coalesce consecutive hover-only pointer moves to the latest coordinates.
            if (!click && !dvdCmds.isEmpty() && dvdCmds.last().type == DvdCmd::Pointer && !dvdCmds.last().click)
                dvdCmds.last().pos = framePos;
            else
                dvdCmds.append({DvdCmd::Pointer, Nav::Activate, framePos, click});
        }
        requestWake();
#else
        Q_UNUSED(framePos);
        Q_UNUSED(click);
#endif
    }

#ifdef KONOS_HAS_DVDNAV
    // Executes queued GUI navigation / pointer / menu actions on the DVD worker thread.
    // Returns true if an activation or menu jump interrupted the current still/cell.
    bool drainDvdCommands()
    {
        QList<DvdCmd> pending;
        {
            QMutexLocker lock(&dvdCmdMutex);
            if (dvdCmds.isEmpty())
                return false;
            pending.swap(dvdCmds);
        }
        bool activated = false;
        QMutexLocker lock(&dvdMutex);
        if (!dvdNav)
            return false;
        auto resumeIfPaused = [&] {
            if (paused.exchange(false, std::memory_order_acq_rel)) {
                out.setPaused(false);
                postState(NativeDiscPlayer::Playing);
            }
        };
        for (const DvdCmd &cmd : pending) {
            if (cmd.type == DvdCmd::Menu) {
                if (dvdnav_menu_call(dvdNav, DVD_MENU_Root) != DVDNAV_STATUS_OK)
                    dvdnav_menu_call(dvdNav, DVD_MENU_Title);
                resumeIfPaused();
                stillInterrupt.store(true, std::memory_order_release);
                activated = true;
            } else if (cmd.type == DvdCmd::Navigate) {
                if (!ensureLivePciLocked())
                    continue;
                switch (cmd.nav) {
                case Nav::Activate:
                    if (dvdnav_button_activate(dvdNav, &lastPci) == DVDNAV_STATUS_OK) {
                        resumeIfPaused();
                        stillInterrupt.store(true, std::memory_order_release);
                        activated = true;
                    }
                    break;
                case Nav::Up:
                    dvdnav_upper_button_select(dvdNav, &lastPci);
                    break;
                case Nav::Down:
                    dvdnav_lower_button_select(dvdNav, &lastPci);
                    break;
                case Nav::Left:
                    dvdnav_left_button_select(dvdNav, &lastPci);
                    break;
                case Nav::Right:
                    dvdnav_right_button_select(dvdNav, &lastPci);
                    break;
                }
                uint32_t curBtn = 0;
                if (dvdnav_get_current_highlight(dvdNav, reinterpret_cast<int32_t *>(&curBtn)) == DVDNAV_STATUS_OK &&
                    curBtn > 0 && curBtn != activeHighlightBtn) {
                    updateDvdHighlightLocked(curBtn);
                }
            } else if (cmd.type == DvdCmd::Pointer) {
                if (!ensureLivePciLocked())
                    continue;
                const int x = int(std::lround(cmd.pos.x()));
                const int y = int(std::lround(cmd.pos.y()));
                dvdnav_mouse_select(dvdNav, &lastPci, x, y);
                uint32_t curBtn = 0;
                if (dvdnav_get_current_highlight(dvdNav, reinterpret_cast<int32_t *>(&curBtn)) == DVDNAV_STATUS_OK &&
                    curBtn > 0 && curBtn != activeHighlightBtn) {
                    updateDvdHighlightLocked(curBtn);
                }
                if (cmd.click && dvdnav_mouse_activate(dvdNav, &lastPci, x, y) == DVDNAV_STATUS_OK) {
                    resumeIfPaused();
                    stillInterrupt.store(true, std::memory_order_release);
                    activated = true;
                }
            }
        }
        return activated;
    }
#endif

protected:
    void postState(NativeDiscPlayer::State s)
    {
        QMetaObject::invokeMethod(
            owner,
            [o = owner, g = gen, s] {
                if (o->m_sessionGen == g)
                    o->setState(s);
            },
            Qt::QueuedConnection);
    }

    void postError(const QString &msg)
    {
        QMetaObject::invokeMethod(
            owner,
            [o = owner, g = gen, msg] {
                if (o->m_sessionGen != g)
                    return;
                o->setState(NativeDiscPlayer::Error);
                emit o->errorOccurred(msg);
            },
            Qt::QueuedConnection);
    }

    void run() override
    {
        postState(NativeDiscPlayer::Opening);
        switch (parsed.kind) {
        case Kind::AudioCd:
            runAudioCd();
            break;
        case Kind::Dvd:
            runDvd();
            break;
        case Kind::BluRay:
            runBluray();
            break;
        case Kind::None:
            postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
            break;
        }
    }

    // -----------------------------------------------------------------------
    // Engine A: Audio CD (libcdio_paranoia -> SwrContext -> NativeAudioDsp -> PipeWireOut)
    void runAudioCd()
    {
#ifndef KONOS_HAS_CDIO
        postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
        return;
#else
        cdrom_drive_t *drive = nullptr;
        cdrom_paranoia_t *paranoia = nullptr;
        SwrContext *swr = nullptr;
        NativeAudioDsp dsp;

        auto cleanup = qScopeGuard([&] {
            dsp.reset();
            swr_free(&swr);
            if (paranoia)
                cdio_paranoia_free(paranoia);
            if (drive)
                cdio_cddap_close(drive);
            out.close();
        });

        const QByteArray dev = QFile::encodeName(parsed.path);
        drive = cdio_cddap_identify(dev.constData(), CDDA_MESSAGE_FORGETIT, nullptr);
        if (!drive || cdio_cddap_open(drive) != 0) {
            postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
            return;
        }

        const track_t numTracks = cdio_cddap_tracks(drive);
        const track_t track = track_t(std::clamp(parsed.cdTrack, 1, int(std::max<track_t>(1, numTracks))));
        if (!cdio_cddap_track_audiop(drive, track)) {
            postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
            return;
        }
        const lsn_t firstLsn = cdio_cddap_track_firstsector(drive, track);
        const lsn_t lastLsn = cdio_cddap_track_lastsector(drive, track);
        if (firstLsn < 0 || lastLsn < firstLsn) {
            postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
            return;
        }

        const lsn_t totalSectors = lastLsn - firstLsn + 1;
        const qint64 durationMs = (qint64(totalSectors) * 1000) / kCdSectorsPerSec;

        paranoia = cdio_paranoia_init(drive);
        if (!paranoia) {
            postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
            return;
        }
        cdio_paranoia_modeset(paranoia, PARANOIA_MODE_FULL ^ PARANOIA_MODE_NEVERSKIP);

        AVChannelLayout layout{};
        av_channel_layout_default(&layout, kOutChannels);
        if (swr_alloc_set_opts2(&swr, &layout, AV_SAMPLE_FMT_FLT, kOutSampleRate, &layout, AV_SAMPLE_FMT_S16,
                                kCdSampleRate, 0, nullptr) < 0 ||
            swr_init(swr) < 0) {
            av_channel_layout_uninit(&layout);
            postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
            return;
        }
        av_channel_layout_uninit(&layout);

        if (abort.load(std::memory_order_acquire) || gen != owner->m_sessionGen.load(std::memory_order_acquire))
            return;
        if (!out.open({kOutSampleRate, kOutChannels}, deviceId, dummyOutput)) {
            postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
            return;
        }
        if (abort.load(std::memory_order_acquire) || gen != owner->m_sessionGen.load(std::memory_order_acquire))
            return;
        out.setVolume(PipeWireOut::volumePercentToGain(owner->m_volume.load(std::memory_order_relaxed)));
        out.setMuted(abort.load(std::memory_order_acquire) ? true : owner->m_muted.load(std::memory_order_relaxed));
        out.setStereoMode(owner->m_stereoMode.load(std::memory_order_relaxed));
        {
            QMutexLocker lock(&owner->m_cbMutex);
            if (!abort.load(std::memory_order_acquire) && gen == owner->m_sessionGen.load(std::memory_order_acquire))
                out.setPcmTap(owner->m_pcmTap);
        }

        NativeVideoPlayer::StreamTrack tr;
        tr.id = 0;
        tr.type = 0;
        tr.name = QObject::tr("Track %1").arg(int(track));
        tr.codec = QStringLiteral("PCM");
        tr.channels = 2;
        tr.sampleRate = kCdSampleRate;
        tr.bitrate = kCdSampleRate * 2 * 16;

        QMetaObject::invokeMethod(
            owner,
            [o = owner, g = gen, durationMs, tr] {
                if (o->m_sessionGen != g)
                    return;
                o->m_length.store(durationMs, std::memory_order_release);
                o->m_seekable.store(true, std::memory_order_release);
                {
                    QMutexLocker lock(&o->m_metaMutex);
                    o->m_tracks = {tr};
                    o->m_selectedAudio = 0;
                    o->m_selectedVideo = -1;
                }
                emit o->lengthChanged(durationMs);
                emit o->tracksChanged();
            },
            Qt::QueuedConnection);

        lsn_t curLsn = firstLsn;
        const qint64 initStartMs = startMs > 0 ? std::clamp<qint64>(startMs, 0, durationMs) : 0;
        if (initStartMs > 0) {
            const lsn_t off = lsn_t((initStartMs * kCdSectorsPerSec) / 1000);
            curLsn = std::clamp(firstLsn + off, firstLsn, lastLsn);
            out.flush((initStartMs * kOutSampleRate) / 1000);
            currentTimeMs.store(initStartMs, std::memory_order_release);
        }
        anchorCdClock(double(initStartMs));
        cdio_paranoia_seek(paranoia, curLsn, SEEK_SET);

        if (startPaused) {
            paused.store(true, std::memory_order_release);
            out.setPaused(true);
            postState(NativeDiscPlayer::Paused);
        } else {
            postState(NativeDiscPlayer::Playing);
        }

        auto syncFilters = [&] {
            filtersDirty.store(false, std::memory_order_relaxed);
            QString spec;
            {
                QMutexLocker lock(&filterMutex);
                spec = wantedFilterSpec;
            }
            if (spec != dsp.spec())
                dsp.init(kOutSampleRate, spec);
        };
        syncFilters();

        auto writeOut = [&](const float *pcm, int frames) -> bool {
            int off = 0;
            while (off < frames && !abort.load(std::memory_order_acquire)) {
                if (seekTargetMs.load(std::memory_order_acquire) >= 0)
                    return false;
                if (paused.load(std::memory_order_acquire)) {
                    QMutexLocker lock(&wakeMutex);
                    while (paused.load(std::memory_order_acquire) && !abort.load(std::memory_order_acquire) &&
                           seekTargetMs.load(std::memory_order_acquire) < 0)
                        wakeCond.wait(&wakeMutex, 40);
                    continue;
                }
                const int w = out.writeFrames(pcm + size_t(off) * kOutChannels, frames - off);
                off += w;
                if (dummyOutput)
                    out.drainDummy(std::max(512, w));
                if (off < frames) {
                    QMutexLocker lock(&wakeMutex);
                    wakeCond.wait(&wakeMutex, 6);
                }
            }
            return !abort.load(std::memory_order_acquire);
        };

        std::vector<float> resampBuf(2048 * kOutChannels);
        QElapsedTimer timeClock;
        timeClock.start();
        qint64 lastEmitMs = -1;

        while (!abort.load(std::memory_order_acquire)) {
            const qint64 reqSeek = seekTargetMs.exchange(-1, std::memory_order_acq_rel);
            if (reqSeek >= 0) {
                const qint64 clamped = std::clamp<qint64>(reqSeek, 0, durationMs);
                const lsn_t targetLsn = std::clamp(firstLsn + lsn_t((clamped * kCdSectorsPerSec) / 1000), firstLsn, lastLsn);
                cdio_paranoia_seek(paranoia, targetLsn, SEEK_SET);
                curLsn = targetLsn;
                swr_convert(swr, nullptr, 0, nullptr, 0);
                if (dsp.isActive())
                    dsp.init(kOutSampleRate, dsp.spec());
                out.flush((clamped * kOutSampleRate) / 1000);
                anchorCdClock(double(clamped));
                currentTimeMs.store(clamped, std::memory_order_release);
                QMetaObject::invokeMethod(
                    owner,
                    [o = owner, g = gen, clamped] {
                        if (o->m_sessionGen != g)
                            return;
                        o->m_lastTime.store(clamped, std::memory_order_release);
                        emit o->seeked(clamped);
                        emit o->timeChanged(clamped);
                    },
                    Qt::QueuedConnection);
            }

            if (filtersDirty.load(std::memory_order_relaxed))
                syncFilters();

            if (paused.load(std::memory_order_acquire)) {
                QMutexLocker lock(&wakeMutex);
                while (paused.load(std::memory_order_acquire) && !abort.load(std::memory_order_acquire) &&
                       seekTargetMs.load(std::memory_order_acquire) < 0)
                    wakeCond.wait(&wakeMutex, 40);
                continue;
            }

            const qint64 nowMs = cdTimeMs(durationMs);
            currentTimeMs.store(nowMs, std::memory_order_release);
            if (timeClock.elapsed() >= 200 && nowMs != lastEmitMs) {
                lastEmitMs = nowMs;
                timeClock.restart();
                QMetaObject::invokeMethod(
                    owner,
                    [o = owner, g = gen, nowMs] {
                        if (o->m_sessionGen != g)
                            return;
                        o->m_lastTime.store(nowMs, std::memory_order_release);
                        emit o->timeChanged(nowMs);
                    },
                    Qt::QueuedConnection);
            }

            if (curLsn > lastLsn) {
                dsp.flush(writeOut);
                out.setFinished(true);
                while (!abort.load(std::memory_order_acquire) && !out.isDrained() &&
                       seekTargetMs.load(std::memory_order_acquire) < 0) {
                    if (dummyOutput)
                        out.drainDummy(2048);
                    else {
                        QMutexLocker lock(&wakeMutex);
                        wakeCond.wait(&wakeMutex, 12);
                    }
                }
                if (seekTargetMs.load(std::memory_order_acquire) >= 0)
                    continue;
                if (abort.load(std::memory_order_acquire))
                    return;
                QMetaObject::invokeMethod(
                    owner,
                    [o = owner, g = gen] {
                        if (o->m_sessionGen != g)
                            return;
                        o->setState(NativeDiscPlayer::Ended);
                        emit o->endReached();
                    },
                    Qt::QueuedConnection);
                return;
            }

            // Bounded retries prevent a scratched sector from hanging shutdown forever.
            int16_t *sector = cdio_paranoia_read_limited(paranoia, nullptr, 20);
            ++curLsn;
            if (!sector)
                continue;

            const uint8_t *inPlanes[1] = {reinterpret_cast<const uint8_t *>(sector)};
            uint8_t *outPlanes[1] = {reinterpret_cast<uint8_t *>(resampBuf.data())};
            const int n = swr_convert(swr, outPlanes, 2048, inPlanes, kCdFramesPerSector);
            if (n > 0)
                dsp.process(resampBuf.data(), n, writeOut);
        }
#endif
    }

    // -----------------------------------------------------------------------
    // Shared FFmpeg MPEG-PS / MPEG-TS decoder helper for DVD and Blu-ray
    struct DiscAvPipeline {
        Session *self = nullptr;
        AVFormatContext *fmt = nullptr;
        AVCodecContext *vCtx = nullptr;
        AVCodecContext *aCtx = nullptr;
        AVCodecContext *sCtx = nullptr;
        AVBufferRef *hwDev = nullptr;
        SwrContext *swr = nullptr;
        SwsContext *sws = nullptr;
        NativeAudioDsp dsp;
        DiscDeintGraph deint;

        AVFrame *vFrame = nullptr;
        AVFrame *swFrame = nullptr;
        AVFrame *deintFrame = nullptr;
        AVFrame *convFrame = nullptr;
        AVFrame *aFrame = nullptr;

        int activeVideo = -1;
        int activeAudio = -1;
        int activeSub = -1;
        unsigned publishedStreamCount = 0;
        int swsW = 0, swsH = 0, swsFmt = -1;
        bool usingVaapi = false;
        bool hasClut = false;
        bool clutDirty = false;
        int wantedSpuPhys = -1;
        AVSampleFormat swrInFmt = AV_SAMPLE_FMT_NONE;
        int swrInRate = 0;
        AVChannelLayout swrInLayout{};
        std::array<uint32_t, 16> clut{};
        std::vector<float> resampBuf;

        // Simple A/V clock anchored on audio or wall time, auto-resyncing on DVD PTS jumps.
        bool hasAudioClock = false;
        double clockBaseSec = 0.0;
        qint64 clockBaseFrames = 0;
        QElapsedTimer wallClock;
        double wallBaseSec = 0.0;
        double clockRate = 1.0;
        double lastVideoPts = 0.0;

        explicit DiscAvPipeline(Session *s) : self(s)
        {
            vFrame = av_frame_alloc();
            swFrame = av_frame_alloc();
            deintFrame = av_frame_alloc();
            convFrame = av_frame_alloc();
            aFrame = av_frame_alloc();
            wallClock.start();
        }

        ~DiscAvPipeline()
        {
            closeDecoders();
            av_frame_free(&aFrame);
            av_frame_free(&convFrame);
            av_frame_free(&deintFrame);
            av_frame_free(&swFrame);
            av_frame_free(&vFrame);
        }

        void closeDecoders()
        {
            deint.reset();
            dsp.reset();
            sws_freeContext(sws);
            sws = nullptr;
            swsW = swsH = 0;
            swsFmt = -1;
            swr_free(&swr);
            av_channel_layout_uninit(&swrInLayout);
            swrInFmt = AV_SAMPLE_FMT_NONE;
            swrInRate = 0;
            avcodec_free_context(&vCtx);
            avcodec_free_context(&aCtx);
            avcodec_free_context(&sCtx);
            av_buffer_unref(&hwDev);
            usingVaapi = false;
            activeVideo = activeAudio = activeSub = -1;
        }

        void flushAll()
        {
            if (vCtx)
                avcodec_flush_buffers(vCtx);
            if (aCtx)
                avcodec_flush_buffers(aCtx);
            if (sCtx)
                avcodec_flush_buffers(sCtx);
            if (swr)
                swr_convert(swr, nullptr, 0, nullptr, 0);
            deint.reset();
            self->out.flush(self->out.playedFrames());
            if (self->gen == self->owner->m_sessionGen.load(std::memory_order_acquire))
                self->owner->m_subRenderer.clearDynamicCues();
            hasAudioClock = false;
            wallBaseSec = lastVideoPts = 0.0;
            wallClock.restart();
        }

        double clockSec()
        {
            const double r = std::max(0.25, double(self->rate.load(std::memory_order_acquire)));
            if (std::abs(r - clockRate) > 1e-4) {
                // Fold elapsed time at the previous rate before switching to the new rate.
                if (hasAudioClock) {
                    const qint64 played = self->out.playedFrames();
                    const qint64 d = std::max<qint64>(0, played - clockBaseFrames);
                    clockBaseSec += (double(d) / double(kOutSampleRate)) * clockRate;
                    clockBaseFrames = played;
                } else {
                    wallBaseSec += double(wallClock.nsecsElapsed()) * 1e-9 * clockRate;
                    wallClock.restart();
                }
                clockRate = r;
            }
            if (hasAudioClock) {
                const qint64 d = std::max<qint64>(0, self->out.playedFrames() - clockBaseFrames);
                return clockBaseSec + (double(d) / double(kOutSampleRate)) * clockRate;
            }
            return wallBaseSec + double(wallClock.nsecsElapsed()) * 1e-9 * clockRate;
        }

        void anchorClock(double ptsSec, bool fromAudio)
        {
            clockRate = std::max(0.25, double(self->rate.load(std::memory_order_acquire)));
            if (fromAudio) {
                hasAudioClock = true;
                clockBaseSec = ptsSec;
                clockBaseFrames = self->out.playedFrames();
            } else if (!hasAudioClock) {
                wallBaseSec = ptsSec;
                wallClock.restart();
            }
        }

        void syncAudioFilters()
        {
            self->filtersDirty.store(false, std::memory_order_relaxed);
            QString spec;
            {
                QMutexLocker lock(&self->filterMutex);
                spec = self->wantedFilterSpec;
            }
            if (spec != dsp.spec())
                dsp.init(kOutSampleRate, spec);
        }

        bool openVideo(int idx)
        {
            deint.reset();
            avcodec_free_context(&vCtx);
            av_buffer_unref(&hwDev);
            usingVaapi = false;
            activeVideo = -1;
            if (!fmt || idx < 0 || unsigned(idx) >= fmt->nb_streams)
                return false;
            AVStream *st = fmt->streams[idx];
            const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
            if (!dec)
                return false;
            vCtx = avcodec_alloc_context3(dec);
            if (!vCtx || avcodec_parameters_to_context(vCtx, st->codecpar) < 0) {
                avcodec_free_context(&vCtx);
                return false;
            }
            // Skip VA-API for DVD MPEG-1/2: 480i/576i software decode uses <1% CPU and avoids
            // Linux Mesa VA-API MPEG-2 custom intra-quantizer matrix checkerboard artifacts on
            // still screens (e.g. FBI warning cards). Keep VA-API for Blu-ray H.264/HEVC/VC-1.
            const bool isMpeg12 = (dec->id == AV_CODEC_ID_MPEG2VIDEO || dec->id == AV_CODEC_ID_MPEG1VIDEO);
            if (self->wantHwDecode && !isMpeg12 && discCodecSupportsVaapi(dec) &&
                QFileInfo::exists(QStringLiteral("/dev/dri/renderD128"))) {
                if (av_hwdevice_ctx_create(&hwDev, AV_HWDEVICE_TYPE_VAAPI, "/dev/dri/renderD128", nullptr, 0) == 0) {
                    vCtx->hw_device_ctx = av_buffer_ref(hwDev);
                    vCtx->get_format = &selectDiscVaapiFmt;
                    usingVaapi = true;
                }
            }
            if (!usingVaapi) {
                vCtx->thread_count = std::min(8, std::max(2, QThread::idealThreadCount()));
                vCtx->thread_type = isMpeg12 ? FF_THREAD_SLICE : (FF_THREAD_FRAME | FF_THREAD_SLICE);
            }
            if (avcodec_open2(vCtx, dec, nullptr) < 0) {
                if (usingVaapi) {
                    avcodec_free_context(&vCtx);
                    av_buffer_unref(&hwDev);
                    usingVaapi = false;
                    vCtx = avcodec_alloc_context3(dec);
                    if (!vCtx || avcodec_parameters_to_context(vCtx, st->codecpar) < 0) {
                        avcodec_free_context(&vCtx);
                        return false;
                    }
                    vCtx->thread_count = std::min(8, std::max(2, QThread::idealThreadCount()));
                    vCtx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
                    if (avcodec_open2(vCtx, dec, nullptr) < 0) {
                        avcodec_free_context(&vCtx);
                        return false;
                    }
                } else {
                    avcodec_free_context(&vCtx);
                    return false;
                }
            }
            activeVideo = idx;
            self->owner->m_hwDecode.store(usingVaapi, std::memory_order_relaxed);
            if (st->codecpar->width > 0 && st->codecpar->height > 0) {
                self->decodedVideoW.store(st->codecpar->width, std::memory_order_relaxed);
                self->decodedVideoH.store(st->codecpar->height, std::memory_order_relaxed);
            }
            return true;
        }

        bool ensureSwr(AVSampleFormat fmtIn, int rateIn, const AVChannelLayout &layoutIn)
        {
            if (fmtIn == AV_SAMPLE_FMT_NONE)
                return false;
            const int cleanRate = rateIn > 0 ? rateIn : kOutSampleRate;
            AVChannelLayout cleanIn{};
            if (layoutIn.nb_channels > 0)
                av_channel_layout_copy(&cleanIn, &layoutIn);
            else
                av_channel_layout_default(&cleanIn, 2);
            if (swr && swrInFmt == fmtIn && swrInRate == cleanRate &&
                av_channel_layout_compare(&swrInLayout, &cleanIn) == 0) {
                av_channel_layout_uninit(&cleanIn);
                return true;
            }
            swr_free(&swr);
            AVChannelLayout outL{};
            av_channel_layout_default(&outL, kOutChannels);
            const bool ok = swr_alloc_set_opts2(&swr, &outL, AV_SAMPLE_FMT_FLT, kOutSampleRate, &cleanIn, fmtIn,
                                                cleanRate, 0, nullptr) >= 0 &&
                            swr_init(swr) >= 0;
            av_channel_layout_uninit(&outL);
            if (ok) {
                av_channel_layout_uninit(&swrInLayout);
                swrInLayout = cleanIn;
                swrInFmt = fmtIn;
                swrInRate = cleanRate;
            } else {
                av_channel_layout_uninit(&cleanIn);
                swr_free(&swr);
            }
            return ok;
        }

        bool openAudio(int idx)
        {
            swr_free(&swr);
            av_channel_layout_uninit(&swrInLayout);
            swrInFmt = AV_SAMPLE_FMT_NONE;
            swrInRate = 0;
            avcodec_free_context(&aCtx);
            activeAudio = -1;
            if (!fmt || idx < 0 || unsigned(idx) >= fmt->nb_streams)
                return false;
            AVStream *st = fmt->streams[idx];
            const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
            if (!dec)
                return false;
            aCtx = avcodec_alloc_context3(dec);
            if (!aCtx || avcodec_parameters_to_context(aCtx, st->codecpar) < 0 || avcodec_open2(aCtx, dec, nullptr) < 0) {
                avcodec_free_context(&aCtx);
                return false;
            }
            if (aCtx->sample_fmt != AV_SAMPLE_FMT_NONE &&
                !ensureSwr(aCtx->sample_fmt, aCtx->sample_rate, aCtx->ch_layout)) {
                avcodec_free_context(&aCtx);
                return false;
            }
            activeAudio = idx;
            syncAudioFilters();
            return true;
        }

        int findMenuSubStream() const
        {
            if (!fmt)
                return -1;
            if (wantedSpuPhys >= 0) {
                const int wantId = 0x20 + wantedSpuPhys;
                for (unsigned i = 0; i < fmt->nb_streams; ++i) {
                    const AVStream *st = fmt->streams[i];
                    if (st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE && st->id == wantId)
                        return int(i);
                }
            }
            return av_find_best_stream(fmt, AVMEDIA_TYPE_SUBTITLE, -1, activeVideo, nullptr, 0);
        }

        bool openSubtitle(int idx)
        {
            avcodec_free_context(&sCtx);
            activeSub = -1;
            if (!fmt || idx < 0 || unsigned(idx) >= fmt->nb_streams) {
                if (self->gen == self->owner->m_sessionGen.load(std::memory_order_acquire))
                    self->owner->m_subRenderer.clearTrack();
                return false;
            }
            AVStream *st = fmt->streams[idx];
            if (st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE)
                return false;
            const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
            if (!dec)
                return false;
            sCtx = avcodec_alloc_context3(dec);
            if (!sCtx || avcodec_parameters_to_context(sCtx, st->codecpar) < 0) {
                avcodec_free_context(&sCtx);
                return false;
            }
            sCtx->pkt_timebase = st->time_base;
            AVDictionary *sOpts = nullptr;
            if (dec->id == AV_CODEC_ID_DVD_SUBTITLE && hasClut) {
                const QByteArray pal = formatDvdSubPalette(clut);
                av_dict_set(&sOpts, "palette", pal.constData(), 0);
            }
            const int openRc = avcodec_open2(sCtx, dec, &sOpts);
            av_dict_free(&sOpts);
            if (openRc < 0) {
                avcodec_free_context(&sCtx);
                return false;
            }
            activeSub = idx;
            clutDirty = false;
            const QSize canvas(sCtx->width > 0 ? sCtx->width : self->decodedVideoW.load(),
                               sCtx->height > 0 ? sCtx->height : self->decodedVideoH.load());
            if (self->gen == self->owner->m_sessionGen.load(std::memory_order_acquire))
                self->owner->m_subRenderer.initBitmapMode(canvas);
#ifdef KONOS_HAS_DVDNAV
            {
                QMutexLocker lock(&self->dvdMutex);
                if (self->menuSpu.valid)
                    self->compositeMenuSpuLocked();
            }
#endif
            return true;
        }

        void publishStreams()
        {
            if (!fmt)
                return;
            publishedStreamCount = fmt->nb_streams;
            QList<NativeVideoPlayer::StreamTrack> list;
            int vIdx = 0, aIdx = 0, sIdx = 0;
            for (unsigned i = 0; i < fmt->nb_streams; ++i) {
                const AVStream *st = fmt->streams[i];
                const AVMediaType mt = st->codecpar->codec_type;
                if (mt != AVMEDIA_TYPE_VIDEO && mt != AVMEDIA_TYPE_AUDIO && mt != AVMEDIA_TYPE_SUBTITLE)
                    continue;
                NativeVideoPlayer::StreamTrack tr;
                tr.id = int(i);
                tr.language = dictStr(st->metadata, {"language"});
                tr.description = dictStr(st->metadata, {"title"});
                tr.codec = QString::fromUtf8(avcodec_get_name(st->codecpar->codec_id)).toUpper();
                tr.bitrate = quint32(std::max<int64_t>(0, st->codecpar->bit_rate));
                if (mt == AVMEDIA_TYPE_AUDIO) {
                    tr.type = 0;
                    tr.name = formatDiscStreamLabel(st, aIdx++);
                    tr.channels = st->codecpar->ch_layout.nb_channels;
                    tr.sampleRate = st->codecpar->sample_rate;
                } else if (mt == AVMEDIA_TYPE_VIDEO) {
                    tr.type = 1;
                    tr.name = formatDiscStreamLabel(st, vIdx++);
                    tr.width = st->codecpar->width;
                    tr.height = st->codecpar->height;
                    if (st->avg_frame_rate.den > 0 && st->avg_frame_rate.num > 0)
                        tr.fps = av_q2d(st->avg_frame_rate);
                } else {
                    tr.type = 2;
                    tr.subtitleIndex = sIdx;
                    tr.name = formatDiscStreamLabel(st, sIdx++);
                    tr.isBitmapSubtitle = true;
                }
                list.append(tr);
            }
            const int curA = activeAudio, curV = activeVideo, curS = activeSub;
            QMetaObject::invokeMethod(
                self->owner,
                [o = self->owner, g = self->gen, list, curA, curV, curS] {
                    if (o->m_sessionGen != g)
                        return;
                    {
                        QMutexLocker lock(&o->m_metaMutex);
                        o->m_tracks = list;
                        o->m_selectedAudio = curA;
                        o->m_selectedVideo = curV;
                        o->m_selectedSub = curS;
                    }
                    emit o->tracksChanged();
                },
                Qt::QueuedConnection);
        }

        void emitCpuFrame(AVFrame *cpu, const AVStream *st)
        {
            if (!cpu || cpu->width <= 0 || cpu->height <= 0)
                return;
            self->decodedVideoW.store(cpu->width, std::memory_order_relaxed);
            self->decodedVideoH.store(cpu->height, std::memory_order_relaxed);

            double ptsSec = lastVideoPts;
            const int64_t bp = cpu->best_effort_timestamp != AV_NOPTS_VALUE ? cpu->best_effort_timestamp : cpu->pts;
            if (bp != AV_NOPTS_VALUE && st->time_base.den > 0)
                ptsSec = std::max(0.0, double(bp) * av_q2d(st->time_base));
            lastVideoPts = ptsSec;

            // Synchronize to audio/wall clock; re-anchor smoothly on DVD PTS discontinuities.
            if (!self->owner->inMenu()) {
                const double master = clockSec() + double(self->audioDelayMs.load(std::memory_order_relaxed)) * 1e-3;
                const double r = std::max(0.25, double(self->rate.load(std::memory_order_acquire)));
                const double diff = (ptsSec - master) / r;
                if (std::abs(diff) > 1.2) {
                    anchorClock(ptsSec, false);
                } else if (diff > 0.002 && diff < 1.2) {
                    const unsigned long sleepMs = std::min<unsigned long>(
                        self->dummyOutput ? 4ul : 40ul, static_cast<unsigned long>(diff * 1000.0));
                    QMutexLocker lock(&self->wakeMutex);
                    self->wakeCond.wait(&self->wakeMutex, sleepMs);
                }
            }
            if (self->abort.load(std::memory_order_acquire))
                return;

            const bool allow10 = self->owner->m_allow10Bit.load(std::memory_order_relaxed);
            NativeVideoPlayer::PixelFmt outFmt = NativeVideoPlayer::PixelFmt::I420;
            AVFrame *ready = cpu;
            if (cpu->format == AV_PIX_FMT_NV12) {
                outFmt = NativeVideoPlayer::PixelFmt::NV12;
            } else if (cpu->format == AV_PIX_FMT_P010LE && allow10) {
                outFmt = NativeVideoPlayer::PixelFmt::P010;
            } else if (cpu->format == AV_PIX_FMT_YUV420P10LE && allow10) {
                outFmt = NativeVideoPlayer::PixelFmt::I0AL;
            } else if (cpu->format == AV_PIX_FMT_YUV420P || cpu->format == AV_PIX_FMT_YUVJ420P) {
                outFmt = NativeVideoPlayer::PixelFmt::I420;
            } else {
                if (!sws || swsW != cpu->width || swsH != cpu->height || swsFmt != cpu->format) {
                    sws = sws_getCachedContext(sws, cpu->width, cpu->height, AVPixelFormat(cpu->format), cpu->width,
                                               cpu->height, AV_PIX_FMT_YUV420P, SWS_BILINEAR, nullptr, nullptr, nullptr);
                    swsW = cpu->width;
                    swsH = cpu->height;
                    swsFmt = cpu->format;
                }
                if (!sws)
                    return;
                if (convFrame->width != cpu->width || convFrame->height != cpu->height ||
                    convFrame->format != AV_PIX_FMT_YUV420P) {
                    av_frame_unref(convFrame);
                    convFrame->format = AV_PIX_FMT_YUV420P;
                    convFrame->width = cpu->width;
                    convFrame->height = cpu->height;
                    if (av_frame_get_buffer(convFrame, 32) < 0)
                        return;
                }
                sws_scale(sws, cpu->data, cpu->linesize, 0, cpu->height, convFrame->data, convFrame->linesize);
                ready = convFrame;
                outFmt = NativeVideoPlayer::PixelFmt::I420;
            }

            unsigned dw = unsigned(ready->width);
            unsigned dh = unsigned(ready->height);
            const AVRational sar = (cpu->sample_aspect_ratio.num > 0 && cpu->sample_aspect_ratio.den > 0)
                                       ? cpu->sample_aspect_ratio
                                       : st->sample_aspect_ratio;
            if (sar.num > 0 && sar.den > 0 && sar.num != sar.den)
                dw = unsigned(std::llround(double(dw) * double(sar.num) / double(sar.den)));

            NativeVideoPlayer::FrameData fd;
            fd.format = outFmt;
            fd.width = unsigned(ready->width);
            fd.height = unsigned(ready->height);
            fd.displayWidth = std::max(2u, dw);
            fd.displayHeight = std::max(2u, dh);
            fd.bt709 = cpu->colorspace == AVCOL_SPC_BT709 ||
                       (cpu->colorspace == AVCOL_SPC_UNSPECIFIED && (ready->width >= 1280 || ready->height >= 720));
            for (int p = 0; p < 3; ++p) {
                fd.planes[p] = ready->data[p];
                fd.linesize[p] = ready->linesize[p];
            }

            NativeVideoPlayer::FrameCallback cb;
            {
                QMutexLocker lock(&self->owner->m_cbMutex);
                cb = self->owner->m_frameCallback;
            }
            if (cb)
                cb(fd);
        }

        void presentDecodedFrame(AVFrame *decoded, const AVStream *st)
        {
            AVFrame *cpu = decoded;
            if (decoded->format == AV_PIX_FMT_VAAPI) {
                av_frame_unref(swFrame);
                if (av_hwframe_transfer_data(swFrame, decoded, 0) == 0) {
                    av_frame_copy_props(swFrame, decoded);
                    cpu = swFrame;
                } else {
                    return;
                }
            }
            QString dMode;
            {
                QMutexLocker lock(&self->filterMutex);
                dMode = self->deinterlaceMode;
            }
            const bool wantDeint =
                !dMode.isEmpty() && dMode != QLatin1String("off") &&
                (dMode != QLatin1String("auto") || (cpu->flags & AV_FRAME_FLAG_INTERLACED) != 0 ||
                 deint.graph != nullptr);
            if (!wantDeint) {
                if (deint.graph)
                    deint.reset();
                emitCpuFrame(cpu, st);
            } else {
                if (!deint.graph || deint.width != cpu->width || deint.height != cpu->height ||
                    deint.pixFmt != AVPixelFormat(cpu->format) || deint.mode != dMode) {
                    if (!deint.init(cpu->width, cpu->height, AVPixelFormat(cpu->format), st->time_base,
                                    st->sample_aspect_ratio, dMode)) {
                        emitCpuFrame(cpu, st);
                        return;
                    }
                }
                if (av_buffersrc_add_frame_flags(deint.src, cpu, AV_BUFFERSRC_FLAG_KEEP_REF) >= 0) {
                    while (!self->abort.load(std::memory_order_acquire) &&
                           av_buffersink_get_frame(deint.sink, deintFrame) >= 0) {
                        emitCpuFrame(deintFrame, st);
                        av_frame_unref(deintFrame);
                    }
                } else {
                    emitCpuFrame(cpu, st);
                }
            }
        }

        // Drains any buffered I/P frames out of the video decoder (critical for 1-frame DVD still menus).
        void drainVideo()
        {
            if (!vCtx || !fmt || activeVideo < 0 || unsigned(activeVideo) >= fmt->nb_streams)
                return;
            AVStream *st = fmt->streams[activeVideo];
            avcodec_send_packet(vCtx, nullptr);
            while (!self->abort.load(std::memory_order_acquire) && avcodec_receive_frame(vCtx, vFrame) == 0) {
                presentDecodedFrame(vFrame, st);
                av_frame_unref(vFrame);
            }
            if (deint.graph && av_buffersrc_add_frame(deint.src, nullptr) >= 0) {
                while (!self->abort.load(std::memory_order_acquire) &&
                       av_buffersink_get_frame(deint.sink, deintFrame) >= 0) {
                    emitCpuFrame(deintFrame, st);
                    av_frame_unref(deintFrame);
                }
            }
            avcodec_flush_buffers(vCtx);
            deint.reset();
        }

        void decodePacket(AVPacket *pkt, bool autoOpenMenuSub = false)
        {
            if (!fmt || !pkt)
                return;

            // Re-publish when MPEG-PS/TS discovers late feature audio/subtitle tracks mid-stream.
            if (fmt->nb_streams > publishedStreamCount)
                publishStreams();

            // Reopen dvdsub decoder if DVDNAV_SPU_CLUT_CHANGE updated the 16-color palette.
            if (clutDirty && activeSub >= 0 && sCtx && sCtx->codec_id == AV_CODEC_ID_DVD_SUBTITLE) {
                clutDirty = false;
                openSubtitle(activeSub);
            }

            // Lazy-open newly discovered DVD/Blu-ray streams mid-stream (e.g. menu -> feature).
            if (activeVideo < 0 && unsigned(pkt->stream_index) < fmt->nb_streams &&
                fmt->streams[pkt->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                if (openVideo(pkt->stream_index))
                    publishStreams();
            }
            if (activeAudio < 0 && unsigned(pkt->stream_index) < fmt->nb_streams &&
                fmt->streams[pkt->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                if (openAudio(pkt->stream_index))
                    publishStreams();
            }
            if (autoOpenMenuSub && unsigned(pkt->stream_index) < fmt->nb_streams &&
                fmt->streams[pkt->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
                const int wantSub = findMenuSubStream();
                const int targetSub = wantSub >= 0 ? wantSub : pkt->stream_index;
                if (activeSub != targetSub && openSubtitle(targetSub))
                    publishStreams();
            }

            if (pkt->stream_index == activeVideo && vCtx) {
                if (avcodec_send_packet(vCtx, pkt) == 0) {
                    AVStream *st = fmt->streams[activeVideo];
                    while (!self->abort.load(std::memory_order_acquire) && avcodec_receive_frame(vCtx, vFrame) == 0) {
                        presentDecodedFrame(vFrame, st);
                        av_frame_unref(vFrame);
                    }
                }
            } else if (pkt->stream_index == activeAudio && aCtx) {
                if (self->filtersDirty.load(std::memory_order_relaxed))
                    syncAudioFilters();
                if (avcodec_send_packet(aCtx, pkt) == 0) {
                    AVStream *st = fmt->streams[activeAudio];
                    while (!self->abort.load(std::memory_order_acquire) && avcodec_receive_frame(aCtx, aFrame) == 0) {
                        if (aFrame->pts != AV_NOPTS_VALUE && st->time_base.den > 0) {
                            const double ptsSec = std::max(0.0, double(aFrame->pts) * av_q2d(st->time_base));
                            if (!hasAudioClock || std::abs(ptsSec - clockSec()) > 1.0)
                                anchorClock(ptsSec, true);
                        }
                        if (!ensureSwr(AVSampleFormat(aFrame->format), aFrame->sample_rate, aFrame->ch_layout)) {
                            av_frame_unref(aFrame);
                            continue;
                        }
                        const int est = swr_get_out_samples(swr, aFrame->nb_samples) + 32;
                        if (int(resampBuf.size()) < est * kOutChannels)
                            resampBuf.resize(size_t(est) * kOutChannels);
                        uint8_t *dst[1] = {reinterpret_cast<uint8_t *>(resampBuf.data())};
                        const int n = swr_convert(swr, dst, est,
                                                  const_cast<const uint8_t **>(aFrame->extended_data),
                                                  aFrame->nb_samples);
                        av_frame_unref(aFrame);
                        if (n > 0) {
                            dsp.process(resampBuf.data(), n, [&](const float *pcm, int frames) {
                                int off = 0;
                                while (off < frames && !self->abort.load(std::memory_order_acquire)) {
                                    if (self->out.hasError() || self->seekTargetMs.load(std::memory_order_acquire) >= 0 ||
                                        self->reqTitle.load(std::memory_order_acquire) >= 0 ||
                                        self->reqChapter.load(std::memory_order_acquire) >= 0) {
                                        return false;
                                    }
                                    if (self->paused.load(std::memory_order_acquire)) {
                                        QMutexLocker lock(&self->wakeMutex);
                                        self->wakeCond.wait(&self->wakeMutex, 30);
                                        continue;
                                    }
                                    const int w = self->out.writeFrames(pcm + size_t(off) * kOutChannels, frames - off);
                                    off += w;
                                    if (self->dummyOutput)
                                        self->out.drainDummy(std::max(512, w));
                                    if (off < frames) {
                                        QMutexLocker lock(&self->wakeMutex);
                                        self->wakeCond.wait(&self->wakeMutex, 6);
                                    }
                                }
                                return !self->abort.load(std::memory_order_acquire) && !self->out.hasError();
                            });
                        }
                    }
                }
            } else if (pkt->stream_index == activeSub && sCtx) {
                AVSubtitle sub{};
                int gotSub = 0;
                const bool isMenu = autoOpenMenuSub;
                std::vector<uint8_t> patchedBuf;
                std::array<uint8_t, 4> origAlpha{0, 0, 0, 0};
                bool hasOrigAlpha = false;
                AVPacket decodePkt = *pkt;
#ifdef KONOS_HAS_DVDNAV
                if (isMenu && sCtx->codec_id == AV_CODEC_ID_DVD_SUBTITLE &&
                    patchDvdMenuSpuPacket(pkt->data, pkt->size, patchedBuf, origAlpha, hasOrigAlpha)) {
                    decodePkt.buf = nullptr;
                    decodePkt.data = patchedBuf.data();
                    decodePkt.size = pkt->size;
                }
#endif
                if (avcodec_decode_subtitle2(sCtx, &sub, &gotSub, &decodePkt) >= 0 && gotSub) {
                    auto freeSub = qScopeGuard([&] { avsubtitle_free(&sub); });
                    qint64 baseMs = self->currentTimeMs.load(std::memory_order_relaxed);
                    if (!isMenu && unsigned(activeSub) < fmt->nb_streams) {
                        const AVStream *sst = fmt->streams[activeSub];
                        double subSec = -1.0;
                        if (sub.pts != AV_NOPTS_VALUE)
                            subSec = double(sub.pts) * 1e-6;
                        else if (pkt->pts != AV_NOPTS_VALUE && sst->time_base.den > 0)
                            subSec = double(pkt->pts) * av_q2d(sst->time_base);
                        if (subSec >= 0.0 && lastVideoPts > 0.0 && std::abs(subSec - lastVideoPts) < 60.0)
                            baseMs = std::max<qint64>(0, baseMs + qint64(std::llround((subSec - lastVideoPts) * 1000.0)));
                    }
                    const QSize canvas(sCtx->width > 0 ? sCtx->width : self->decodedVideoW.load(),
                                       sCtx->height > 0 ? sCtx->height : self->decodedVideoH.load());
#ifdef KONOS_HAS_DVDNAV
                    if (isMenu && sCtx->codec_id == AV_CODEC_ID_DVD_SUBTITLE) {
                        MenuSpu spu;
                        spu.canvas = canvas;
                        for (unsigned i = 0; i < sub.num_rects; ++i) {
                            const AVSubtitleRect *r = sub.rects[i];
                            if (!r || r->type != SUBTITLE_BITMAP || r->w <= 0 || r->h <= 0 || !r->data[0] || !r->data[1])
                                continue;
                            MenuSpuRect mr;
                            mr.x = r->x;
                            mr.y = r->y;
                            mr.w = r->w;
                            mr.h = r->h;
                            mr.pixels.resize(size_t(r->w) * size_t(r->h));
                            for (int y = 0; y < r->h; ++y) {
                                std::memcpy(mr.pixels.data() + size_t(y) * size_t(r->w),
                                            r->data[0] + size_t(y) * size_t(r->linesize[0]), size_t(r->w));
                            }
                            const auto *pal = reinterpret_cast<const uint32_t *>(r->data[1]);
                            const int nCol = std::min(4, std::max(0, r->nb_colors));
                            for (int c = 0; c < nCol; ++c) {
                                const uint32_t a =
                                    hasOrigAlpha ? (uint32_t(origAlpha[c]) * 17u) : ((pal[c] >> 24) & 0xFFu);
                                mr.normalPal[c] = premultiplyArgb(a, pal[c]);
                            }
                            spu.rects.append(std::move(mr));
                        }
                        if (!spu.rects.isEmpty()) {
                            spu.valid = true;
                            QMutexLocker lock(&self->dvdMutex);
                            self->menuSpu = std::move(spu);
                            self->compositeMenuSpuLocked();
                        }
                        return;
                    }
#endif
                    QList<NativeSubtitleRenderer::BitmapRect> rects;
                    for (unsigned i = 0; i < sub.num_rects; ++i) {
                        QImage img = bitmapRectToImage(sub.rects[i]);
                        if (!img.isNull())
                            rects.append({std::move(img), sub.rects[i]->x, sub.rects[i]->y});
                    }
                    const qint64 startMs = baseMs + qint64(sub.start_display_time);
                    const qint64 endMs = (sub.end_display_time > sub.start_display_time &&
                                          sub.end_display_time < 600000u)
                                             ? (baseMs + qint64(sub.end_display_time))
                                             : (startMs + 8000);
                    if (self->gen != self->owner->m_sessionGen.load(std::memory_order_acquire))
                        return;
                    self->owner->m_subRenderer.pushBitmapCue(startMs, endMs, std::move(rects), canvas);
                    QMetaObject::invokeMethod(
                        self->owner,
                        [o = self->owner, g = self->gen] {
                            if (o->m_sessionGen == g)
                                emit o->subtitleOverlayUpdated();
                        },
                        Qt::QueuedConnection);
                }
            }
        }
    };

    // -----------------------------------------------------------------------
    // Engine B: DVD (libdvdnav 7.0 + custom AVIOContext + FFmpeg MPEG-PS)
    void runDvd()
    {
#ifndef KONOS_HAS_DVDNAV
        postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
        return;
#else
        dvdnav_t *nav = nullptr;
        const QByteArray target = QFile::encodeName(parsed.path);
        if (dvdnav_open(&nav, target.constData()) != DVDNAV_STATUS_OK || !nav) {
            postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
            return;
        }
        dvdnav_set_readahead_flag(nav, 1);
        dvdnav_set_PGC_positioning_flag(nav, 1);

        {
            QMutexLocker lock(&dvdMutex);
            dvdNav = nav;
            hasPci = false;
        }

        if (abort.load(std::memory_order_acquire) || gen != owner->m_sessionGen.load(std::memory_order_acquire)) {
            dvdnav_close(nav);
            return;
        }
        if (!out.open({kOutSampleRate, kOutChannels}, deviceId, dummyOutput))
            out.open({kOutSampleRate, kOutChannels}, {}, true);
        if (abort.load(std::memory_order_acquire) || gen != owner->m_sessionGen.load(std::memory_order_acquire)) {
            dvdnav_close(nav);
            out.close();
            return;
        }
        out.setVolume(PipeWireOut::volumePercentToGain(owner->m_volume.load(std::memory_order_relaxed)));
        out.setMuted(abort.load(std::memory_order_acquire) ? true : owner->m_muted.load(std::memory_order_relaxed));
        out.setStereoMode(owner->m_stereoMode.load(std::memory_order_relaxed));
        {
            QMutexLocker lock(&owner->m_cbMutex);
            if (!abort.load(std::memory_order_acquire) && gen == owner->m_sessionGen.load(std::memory_order_acquire))
                out.setPcmTap(owner->m_pcmTap);
        }

        auto cleanupNav = qScopeGuard([&] {
            {
                QMutexLocker lock(&dvdMutex);
                dvdNav = nullptr;
                hasPci = false;
            }
            if (gen == owner->m_sessionGen.load(std::memory_order_acquire))
                owner->m_subRenderer.setMenuHighlight({}, false);
            dvdnav_close(nav);
            out.close();
        });

        // Cache the DVD's full title table once on open instead of rescanning up to 99 titles per cell.
        QList<TitleInfo> cachedTitles;
        {
            QMutexLocker lock(&dvdMutex);
            int32_t nTitles = 0;
            if (dvdnav_get_number_of_titles(nav, &nTitles) == DVDNAV_STATUS_OK && nTitles > 0) {
                for (int32_t i = 1; i <= nTitles && !abort.load(std::memory_order_acquire); ++i) {
                    uint64_t *chTimes = nullptr;
                    uint64_t dur90 = 0;
                    dvdnav_describe_title_chapters(nav, i, &chTimes, &dur90);
                    if (chTimes)
                        free(chTimes);
                    const qint64 durMs = qint64(dur90 / 90);
                    QString name = QObject::tr("Title %1").arg(i);
                    if (durMs > 0) {
                        name += QString("\t%1").arg(
                            QTime(0, 0).addMSecs(int(durMs)).toString(durMs >= 3600000 ? "h:mm:ss" : "m:ss"));
                    }
                    cachedTitles.append({int(i - 1), name, durMs});
                }
            }
        }
        if (abort.load(std::memory_order_acquire))
            return;

        auto refreshDvdTitlesAndChapters = [&](bool *outInMenu = nullptr) {
            int32_t curTitle = 0, curPart = 0;
            bool menu = false;
            QList<NativeVideoPlayer::ChapterInfo> cList;
            qint64 titleDurMs = 0;
            {
                QMutexLocker lock(&dvdMutex);
                dvdnav_current_title_info(nav, &curTitle, &curPart);
                menu = !dvdnav_is_domain_vts(nav) || (hasPci && lastPci.hli.hl_gi.btn_ns > 0);
                if (!menu && curTitle > 0) {
                    uint64_t *chTimes = nullptr;
                    uint64_t dur90 = 0;
                    const uint32_t nCh = dvdnav_describe_title_chapters(nav, curTitle, &chTimes, &dur90);
                    titleDurMs = qint64(dur90 / 90);
                    qint64 accumMs = 0;
                    for (uint32_t c = 0; c < nCh; ++c) {
                        cList.append({int(c), QObject::tr("Chapter %1").arg(c + 1), accumMs});
                        if (chTimes)
                            accumMs = qint64(chTimes[c] / 90);
                    }
                    if (chTimes)
                        free(chTimes);
                }
            }
            if (outInMenu)
                *outInMenu = menu;

            const QList<TitleInfo> tList = cachedTitles;
            const int titleIdx = curTitle > 0 ? int(curTitle - 1) : -1;
            const int chapIdx = curPart > 0 ? int(curPart - 1) : -1;
            QMetaObject::invokeMethod(
                owner,
                [o = owner, g = gen, tList, cList, titleIdx, chapIdx, titleDurMs, menu] {
                    if (o->m_sessionGen != g)
                        return;
                    {
                        QMutexLocker lock(&o->m_metaMutex);
                        o->m_titles = tList;
                        o->m_chapters = cList;
                        o->m_currentTitle = titleIdx;
                        o->m_currentChapter = chapIdx;
                    }
                    o->m_length.store(titleDurMs, std::memory_order_release);
                    o->m_seekable.store(!menu && titleDurMs > 0, std::memory_order_release);
                    o->setInMenu(menu);
                    if (!menu)
                        o->m_subRenderer.setMenuHighlight({}, false);
                    emit o->lengthChanged(titleDurMs);
                    emit o->chaptersChanged();
                },
                Qt::QueuedConnection);
        };

        auto clearDvdOverlay = [&](bool clearTrack) {
            if (clearTrack) {
                QMutexLocker lock(&dvdMutex);
                menuSpu = {};
                activeHighlightBtn = 0;
                hasPci = false;
            }
            if (gen == owner->m_sessionGen.load(std::memory_order_acquire)) {
                owner->m_subRenderer.setMenuHighlight({}, false);
                if (clearTrack)
                    owner->m_subRenderer.clearTrack();
                else
                    owner->m_subRenderer.clearDynamicCues();
            }
            QMetaObject::invokeMethod(
                owner,
                [o = owner, g = gen] {
                    if (o->m_sessionGen == g)
                        emit o->subtitleOverlayUpdated();
                },
                Qt::QueuedConnection);
        };

        struct DvdReaderState {
            Session *self = nullptr;
            dvdnav_t *nav = nullptr;
            DiscAvPipeline *pipe = nullptr;
            std::function<void(bool *)> onVtsOrCellChange;
            std::function<void(bool)> clearOverlay;
            bool inMenu = false;
            bool deliveredAnyBlock = false;
            bool stillPending = false;
            int stillLength = 0;
            bool waitPending = false;
            bool vtsChanged = false;
            bool hopFlush = false;
            bool eof = false;
        };

        auto readBlock = [](void *opaque, uint8_t *buf, int bufSize) -> int {
            auto *rs = static_cast<DvdReaderState *>(opaque);
            if (bufSize < DVD_VIDEO_LB_LEN)
                return AVERROR(EINVAL);
            if (rs->stillPending || rs->waitPending || rs->vtsChanged || rs->eof)
                return AVERROR_EOF;

            while (!rs->self->abort.load(std::memory_order_acquire)) {
                rs->self->drainDvdCommands();
                int event = 0, len = 0;
                dvdnav_status_t st;
                {
                    QMutexLocker lock(&rs->self->dvdMutex);
                    st = dvdnav_get_next_block(rs->nav, buf, &event, &len);
                }
                if (st == DVDNAV_STATUS_ERR)
                    return AVERROR_EOF;

                switch (event) {
                case DVDNAV_BLOCK_OK:
                    rs->deliveredAnyBlock = true;
                    return len > 0 ? len : DVD_VIDEO_LB_LEN;
                case DVDNAV_NOP:
                    continue;
                case DVDNAV_NAV_PACKET: {
                    const bool wasInMenu = rs->inMenu;
                    bool nowInMenu = false;
                    {
                        QMutexLocker lock(&rs->self->dvdMutex);
                        if (const pci_t *pci = dvdnav_get_current_nav_pci(rs->nav)) {
                            const unsigned hliStatus = pci->hli.hl_gi.hli_ss & 0x3u;
                            if (hliStatus == 1u || hliStatus == 3u) {
                                rs->self->lastPci = *pci;
                                rs->self->hasPci = true;
                            } else if (hliStatus == 2u) {
                                if (rs->self->hasPci) {
                                    // Reuse previous VOBU's highlight info (hli_ss == 2).
                                    rs->self->lastPci.pci_gi = pci->pci_gi;
                                    rs->self->lastPci.nsml_agli = pci->nsml_agli;
                                } else if (pci->hli.hl_gi.btn_ns > 0) {
                                    // Recover PCI after a VTS/still clear when the cell starts with hli_ss == 2.
                                    rs->self->lastPci = *pci;
                                    rs->self->hasPci = true;
                                }
                            } else if (pci->hli.hl_gi.btn_ns > 0) {
                                // Some non-compliant discs populate btn_ns while leaving hli_ss == 0.
                                rs->self->lastPci = *pci;
                                rs->self->lastPci.hli.hl_gi.hli_ss = 1u;
                                rs->self->hasPci = true;
                            } else {
                                rs->self->lastPci = *pci;
                                rs->self->hasPci = false;
                            }
                        }
                        const bool hasButtons = rs->self->hasPci && rs->self->lastPci.hli.hl_gi.btn_ns > 0;
                        nowInMenu = !dvdnav_is_domain_vts(rs->nav) || hasButtons;
                        rs->inMenu = nowInMenu;
                        if (nowInMenu && hasButtons) {
                            uint32_t btn = 0;
                            if (dvdnav_get_current_highlight(rs->nav, reinterpret_cast<int32_t *>(&btn)) !=
                                    DVDNAV_STATUS_OK ||
                                btn == 0 || btn > rs->self->lastPci.hli.hl_gi.btn_ns) {
                                const uint32_t forced = rs->self->lastPci.hli.hl_gi.fosl_btnn & 0x3Fu;
                                btn = (forced > 0 && forced <= rs->self->lastPci.hli.hl_gi.btn_ns) ? forced : 1u;
                            }
                            if (btn != rs->self->activeHighlightBtn)
                                rs->self->updateDvdHighlightLocked(btn);
                        } else if (nowInMenu && !hasButtons && rs->self->activeHighlightBtn != 0) {
                            rs->self->updateDvdHighlightLocked(0);
                        }
                    }
                    if (nowInMenu != wasInMenu) {
                        QMetaObject::invokeMethod(
                            rs->self->owner,
                            [o = rs->self->owner, g = rs->self->gen, nowInMenu] {
                                if (o->m_sessionGen == g)
                                    o->setInMenu(nowInMenu);
                            },
                            Qt::QueuedConnection);
                    }
                    if (wasInMenu && !nowInMenu) {
                        rs->clearOverlay(true);
                        if (rs->deliveredAnyBlock) {
                            rs->vtsChanged = true;
                            return AVERROR_EOF;
                        }
                    }
                    continue;
                }
                case DVDNAV_HIGHLIGHT: {
                    const auto *hl = reinterpret_cast<const dvdnav_highlight_event_t *>(buf);
                    QMutexLocker lock(&rs->self->dvdMutex);
                    if (hl->display && hl->buttonN > 0 && (rs->inMenu || rs->self->hasPci))
                        rs->self->updateDvdHighlightLocked(hl->buttonN);
                    else
                        rs->self->updateDvdHighlightLocked(0);
                    continue;
                }
                case DVDNAV_SPU_STREAM_CHANGE: {
                    const auto *spuEv = reinterpret_cast<const dvdnav_spu_stream_change_event_t *>(buf);
                    const int phys = (spuEv->physical_wide >= 0 && spuEv->physical_wide < 32)
                                         ? spuEv->physical_wide
                                         : ((spuEv->physical_letterbox >= 0 && spuEv->physical_letterbox < 32)
                                                ? spuEv->physical_letterbox
                                                : ((spuEv->physical_pan_scan >= 0 && spuEv->physical_pan_scan < 32)
                                                       ? spuEv->physical_pan_scan
                                                       : -1));
                    rs->pipe->wantedSpuPhys = phys;
                    continue;
                }
                case DVDNAV_SPU_CLUT_CHANGE: {
                    const auto *raw = reinterpret_cast<const uint32_t *>(buf);
                    std::array<uint32_t, 16> nextClut{};
                    for (int i = 0; i < 16; ++i)
                        nextClut[i] = NativeDiscPlayer::dvdClutToArgb(raw[i], 0xFF);
                    rs->pipe->clut = nextClut;
                    rs->pipe->hasClut = true;
                    rs->pipe->clutDirty = true;
                    {
                        QMutexLocker lock(&rs->self->dvdMutex);
                        rs->self->dvdClut = nextClut;
                        rs->self->hasDvdClut = true;
                        if (rs->self->menuSpu.valid)
                            rs->self->compositeMenuSpuLocked();
                    }
                    continue;
                }
                case DVDNAV_VTS_CHANGE: {
                    const bool wasInMenu = rs->inMenu;
                    rs->onVtsOrCellChange(&rs->inMenu);
                    if (wasInMenu || !rs->inMenu)
                        rs->clearOverlay(true);
                    if (rs->deliveredAnyBlock) {
                        // Return EOF so runDvd() drains the outgoing cell and cleanly reopens
                        // FFmpeg's MPEG-PS demuxer for the new VTS (aspect/audio/SPU streams).
                        rs->vtsChanged = true;
                        return AVERROR_EOF;
                    }
                    continue;
                }
                case DVDNAV_CELL_CHANGE: {
                    const bool wasInMenu = rs->inMenu;
                    rs->onVtsOrCellChange(&rs->inMenu);
                    // Only clear when actually exiting menu domain; intra-menu cell loops
                    // (e.g. animated DVD menus) keep the active menu SPU highlight alive.
                    if (wasInMenu && !rs->inMenu) {
                        rs->clearOverlay(true);
                        if (rs->deliveredAnyBlock) {
                            rs->vtsChanged = true;
                            return AVERROR_EOF;
                        }
                    }
                    continue;
                }
                case DVDNAV_HOP_CHANNEL:
                    rs->hopFlush = true;
                    if (rs->deliveredAnyBlock) {
                        rs->vtsChanged = true;
                        return AVERROR_EOF;
                    }
                    continue;
                case DVDNAV_WAIT:
                    // Never skip before flushing decoded video frames to the screen.
                    rs->waitPending = true;
                    return AVERROR_EOF;
                case DVDNAV_STILL_FRAME: {
                    // Never sleep inside readBlock(): return EOF first so av_read_frame()
                    // and drainVideo() render the still/menu I-frame BEFORE waiting!
                    const auto *still = reinterpret_cast<const dvdnav_still_event_t *>(buf);
                    rs->stillPending = true;
                    rs->stillLength = still->length;
                    return AVERROR_EOF;
                }
                case DVDNAV_STOP:
                    rs->eof = true;
                    return AVERROR_EOF;
                default:
                    continue;
                }
            }
            return AVERROR_EOF;
        };

        bool announcedStart = false;
        std::array<uint32_t, 16> savedClut{};
        bool savedHasClut = false;
        int savedWantedSpuPhys = -1;
        QElapsedTimer timeClock;
        timeClock.start();
        qint64 lastEmitMs = -1;

        auto waitForDvdStill = [&](int stillLen) {
            QElapsedTimer stillTimer;
            stillTimer.start();
            while (!abort.load(std::memory_order_acquire) &&
                   !stillInterrupt.load(std::memory_order_acquire) &&
                   reqTitle.load(std::memory_order_acquire) < 0 &&
                   reqChapter.load(std::memory_order_acquire) < 0) {
                if (drainDvdCommands())
                    break;
                if (stillLen != 0xFF && stillTimer.elapsed() >= qint64(stillLen) * 1000)
                    break;
                QMutexLocker lock(&wakeMutex);
                wakeCond.wait(&wakeMutex, 25);
            }
            drainDvdCommands();
            if (!abort.load(std::memory_order_acquire) &&
                reqTitle.load(std::memory_order_acquire) < 0 &&
                reqChapter.load(std::memory_order_acquire) < 0) {
                QMutexLocker lock(&dvdMutex);
                dvdnav_still_skip(nav);
            }
            stillInterrupt.store(false, std::memory_order_release);
            // Clear the outgoing still/menu SPU overlay & highlight before reopening
            // so menu button outlines never linger onto the feature or next menu.
            clearDvdOverlay(true);
        };

        // Outer loop re-creates the MPEG-PS demuxer cleanly across VTS / menu transitions.
        while (!abort.load(std::memory_order_acquire)) {
            drainDvdCommands();
            // Consume pending title/chapter jumps before reopening MPEG-PS so a request that
            // broke out of waitForDvdStill() immediately advances libdvdnav out of the still!
            if (const int t = reqTitle.exchange(-1, std::memory_order_acq_rel); t >= 0) {
                {
                    QMutexLocker lock(&dvdMutex);
                    dvdnav_title_play(nav, t + 1);
                    stillInterrupt.store(false, std::memory_order_release);
                }
                clearDvdOverlay(true);
            }
            if (const int c = reqChapter.exchange(-1, std::memory_order_acq_rel); c >= 0) {
                {
                    QMutexLocker lock(&dvdMutex);
                    int32_t curT = 1, curP = 1;
                    dvdnav_current_title_info(nav, &curT, &curP);
                    if (curT > 0)
                        dvdnav_part_play(nav, curT, c + 1);
                    stillInterrupt.store(false, std::memory_order_release);
                }
                clearDvdOverlay(true);
            }

            DiscAvPipeline pipe(this);
            pipe.clut = savedClut;
            pipe.hasClut = savedHasClut;
            pipe.wantedSpuPhys = savedWantedSpuPhys;
            AVFormatContext *fmt = nullptr;
            AVIOContext *avio = nullptr;
            AVPacket *pkt = av_packet_alloc();

            auto cleanupVts = qScopeGuard([&] {
                savedClut = pipe.clut;
                savedHasClut = pipe.hasClut;
                savedWantedSpuPhys = pipe.wantedSpuPhys;
                pipe.closeDecoders();
                av_packet_free(&pkt);
                if (fmt) {
                    fmt->pb = nullptr;
                    avformat_close_input(&fmt);
                }
                if (avio) {
                    av_freep(&avio->buffer);
                    avio_context_free(&avio);
                }
            });

            bool initInMenu = false;
            {
                QMutexLocker lock(&dvdMutex);
                initInMenu = !dvdnav_is_domain_vts(nav) || (hasPci && lastPci.hli.hl_gi.btn_ns > 0);
            }
            if (!initInMenu)
                clearDvdOverlay(true);
            DvdReaderState rState{this, nav, &pipe, refreshDvdTitlesAndChapters, clearDvdOverlay, initInMenu, false,
                                  false, 0, false, false, false, false};

            // Small 4 KB (2 DVD sectors) IO buffer keeps menu/still transitions instant.
            // IMPORTANT: Do NOT set AVFMT_FLAG_NOBUFFER here — 1-frame DVD still menus rely
            // on avformat_find_stream_info() buffering the probed I-frame & SPU packets so
            // av_read_frame() can deliver them to the decoder before DVDNAV_STILL_FRAME waits!
            constexpr int kDvdIoBuf = 4096;
            unsigned char *ioBuf = static_cast<unsigned char *>(av_malloc(kDvdIoBuf));
            avio = avio_alloc_context(ioBuf, kDvdIoBuf, 0, &rState, readBlock, nullptr, nullptr);
            if (!avio) {
                av_free(ioBuf);
                postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
                return;
            }

            fmt = avformat_alloc_context();
            fmt->pb = avio;
            fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
            fmt->probesize = 65536;
            fmt->max_analyze_duration = 300000;
            fmt->interrupt_callback.opaque = &abort;
            fmt->interrupt_callback.callback = [](void *opaque) -> int {
                return static_cast<const std::atomic<bool> *>(opaque)->load(std::memory_order_acquire) ? 1 : 0;
            };
            const AVInputFormat *mpegPs = av_find_input_format("mpeg");
            if (avformat_open_input(&fmt, nullptr, mpegPs, nullptr) < 0) {
                if (rState.eof) {
                    QMetaObject::invokeMethod(
                        owner,
                        [o = owner, g = gen] {
                            if (o->m_sessionGen != g)
                                return;
                            o->setState(NativeDiscPlayer::Ended);
                            emit o->endReached();
                        },
                        Qt::QueuedConnection);
                    return;
                }
                if (rState.stillPending) {
                    // A still frame that immediately follows DVDNAV_WAIT has 0 new video bytes
                    // because its I-frame and menu SPU were already flushed on DVDNAV_WAIT.
                    waitForDvdStill(rState.stillLength);
                    continue;
                }
                if (rState.waitPending) {
                    QMutexLocker lock(&dvdMutex);
                    dvdnav_wait_skip(nav);
                    continue;
                }
                if (rState.vtsChanged) {
                    stillInterrupt.store(false, std::memory_order_release);
                    continue;
                }
                postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
                return;
            }
            avformat_find_stream_info(fmt, nullptr);
            pipe.fmt = fmt;
            {
                QMutexLocker lock(&dvdMutex);
                rState.inMenu = !dvdnav_is_domain_vts(nav) || (hasPci && lastPci.hli.hl_gi.btn_ns > 0);
            }

            const int bestV = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
            const int bestA = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, bestV, nullptr, 0);
            if (bestV >= 0)
                pipe.openVideo(bestV);
            if (bestA >= 0)
                pipe.openAudio(bestA);
            if (rState.inMenu) {
                const int menuSub = pipe.findMenuSubStream();
                if (menuSub >= 0)
                    pipe.openSubtitle(menuSub);
            } else {
                clearDvdOverlay(true);
            }
            pipe.publishStreams();
            refreshDvdTitlesAndChapters(&rState.inMenu);

            if (startMs > 0 && !rState.inMenu) {
                {
                    QMutexLocker lock(&dvdMutex);
                    if (dvdnav_jump_to_sector_by_time(nav, uint64_t(startMs) * 90ULL, 0) != DVDNAV_STATUS_OK)
                        dvdnav_time_search(nav, uint64_t(startMs) * 90ULL);
                }
                pipe.flushAll();
                avformat_flush(fmt);
                avio_flush(avio);
                currentTimeMs.store(startMs, std::memory_order_release);
                startMs = 0;
            }

            if (!announcedStart) {
                announcedStart = true;
                if (startPaused) {
                    paused.store(true, std::memory_order_release);
                    out.setPaused(true);
                    postState(NativeDiscPlayer::Paused);
                } else {
                    postState(NativeDiscPlayer::Playing);
                }
            }

            bool reopenVts = false;
            while (!abort.load(std::memory_order_acquire)) {
                drainDvdCommands();
                if (const int t = reqTitle.exchange(-1, std::memory_order_acq_rel); t >= 0) {
                    {
                        QMutexLocker lock(&dvdMutex);
                        dvdnav_title_play(nav, t + 1);
                        stillInterrupt.store(true, std::memory_order_release);
                    }
                    pipe.flushAll();
                    reopenVts = true;
                    break;
                }
                if (const int c = reqChapter.exchange(-1, std::memory_order_acq_rel); c >= 0) {
                    {
                        QMutexLocker lock(&dvdMutex);
                        int32_t curT = 1, curP = 1;
                        dvdnav_current_title_info(nav, &curT, &curP);
                        if (curT > 0)
                            dvdnav_part_play(nav, curT, c + 1);
                        stillInterrupt.store(true, std::memory_order_release);
                    }
                    pipe.flushAll();
                    avformat_flush(fmt);
                    avio_flush(avio);
                    refreshDvdTitlesAndChapters(&rState.inMenu);
                }
                if (const qint64 sk = seekTargetMs.exchange(-1, std::memory_order_acq_rel); sk >= 0) {
                    {
                        QMutexLocker lock(&dvdMutex);
                        if (dvdnav_jump_to_sector_by_time(nav, uint64_t(sk) * 90ULL, 0) != DVDNAV_STATUS_OK)
                            dvdnav_time_search(nav, uint64_t(sk) * 90ULL);
                    }
                    pipe.flushAll();
                    avformat_flush(fmt);
                    avio_flush(avio);
                    currentTimeMs.store(sk, std::memory_order_release);
                    QMetaObject::invokeMethod(
                        owner,
                        [o = owner, g = gen, sk] {
                            if (o->m_sessionGen != g)
                                return;
                            o->m_lastTime.store(sk, std::memory_order_release);
                            emit o->seeked(sk);
                            emit o->timeChanged(sk);
                        },
                        Qt::QueuedConnection);
                }
                if (const int reqA = switchAudio.exchange(-2, std::memory_order_acq_rel); reqA != -2) {
                    pipe.openAudio(reqA);
                    pipe.publishStreams();
                }
                if (const int reqV = switchVideo.exchange(-2, std::memory_order_acq_rel); reqV != -2) {
                    pipe.openVideo(reqV);
                    pipe.publishStreams();
                }
                if (const int reqS = switchSub.exchange(-2, std::memory_order_acq_rel); reqS != -2) {
                    pipe.openSubtitle(reqS);
                    pipe.publishStreams();
                }

                if (paused.load(std::memory_order_acquire)) {
                    QMutexLocker lock(&wakeMutex);
                    wakeCond.wait(&wakeMutex, 30);
                    continue;
                }

                const int rr = av_read_frame(fmt, pkt);
                if (rr < 0) {
                    if (rState.stillPending) {
                        // First flush the MPEG-2 decoder so the still/menu I-frame is ON SCREEN!
                        pipe.drainVideo();
                        waitForDvdStill(rState.stillLength);
                        rState.stillPending = false;
                        rState.stillLength = 0;
                        // Reopen MPEG-PS cleanly for the next cell/menu so no stale demuxer
                        // EOF state carries over across consecutive still frames.
                        reopenVts = true;
                        break;
                    }
                    if (rState.waitPending) {
                        // DVDNAV_WAIT asks the player to flush decoded frames to screen before
                        // continuing — preserve active menu SPU, PCI, and button highlight!
                        pipe.drainVideo();
                        {
                            QMutexLocker lock(&dvdMutex);
                            dvdnav_wait_skip(nav);
                        }
                        rState.waitPending = false;
                        reopenVts = true;
                        break;
                    }
                    if (rState.vtsChanged) {
                        if (!rState.hopFlush)
                            pipe.drainVideo();
                        stillInterrupt.store(false, std::memory_order_release);
                        clearDvdOverlay(true);
                        reopenVts = true;
                        break;
                    }
                    if (rState.eof) {
                        pipe.drainVideo();
                        QMetaObject::invokeMethod(
                            owner,
                            [o = owner, g = gen] {
                                if (o->m_sessionGen != g)
                                    return;
                                o->setState(NativeDiscPlayer::Ended);
                                emit o->endReached();
                            },
                            Qt::QueuedConnection);
                        return;
                    }
                    // Recover from transient MPEG-PS EOF between cells.
                    reopenVts = true;
                    break;
                }

                pipe.decodePacket(pkt, rState.inMenu);
                av_packet_unref(pkt);

                if (timeClock.elapsed() >= 250) {
                    timeClock.restart();
                    int64_t t90 = 0;
                    {
                        QMutexLocker lock(&dvdMutex);
                        t90 = dvdnav_get_current_time(nav);
                    }
                    const qint64 ms = std::max<qint64>(0, t90 / 90);
                    currentTimeMs.store(ms, std::memory_order_release);
                    if (ms != lastEmitMs) {
                        lastEmitMs = ms;
                        QMetaObject::invokeMethod(
                            owner,
                            [o = owner, g = gen, ms] {
                                if (o->m_sessionGen != g)
                                    return;
                                o->m_lastTime.store(ms, std::memory_order_release);
                                emit o->timeChanged(ms);
                            },
                            Qt::QueuedConnection);
                    }
                }
            }
            if (!reopenVts)
                break;
        }
#endif
    }

    // -----------------------------------------------------------------------
    // Engine C: Blu-ray (libbluray 1.5 + custom AVIOContext + FFmpeg MPEG-TS)
    void runBluray()
    {
#ifndef KONOS_HAS_BLURAY
        postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
        return;
#else
        const QByteArray rootPath = QFile::encodeName(parsed.path);
        BLURAY *bd = bd_open(rootPath.constData(), nullptr);
        if (!bd) {
            postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
            return;
        }

        if (abort.load(std::memory_order_acquire) || gen != owner->m_sessionGen.load(std::memory_order_acquire)) {
            bd_close(bd);
            return;
        }
        if (!out.open({kOutSampleRate, kOutChannels}, deviceId, dummyOutput))
            out.open({kOutSampleRate, kOutChannels}, {}, true);
        if (abort.load(std::memory_order_acquire) || gen != owner->m_sessionGen.load(std::memory_order_acquire)) {
            bd_close(bd);
            out.close();
            return;
        }
        out.setVolume(PipeWireOut::volumePercentToGain(owner->m_volume.load(std::memory_order_relaxed)));
        out.setMuted(abort.load(std::memory_order_acquire) ? true : owner->m_muted.load(std::memory_order_relaxed));
        out.setStereoMode(owner->m_stereoMode.load(std::memory_order_relaxed));
        {
            QMutexLocker lock(&owner->m_cbMutex);
            if (!abort.load(std::memory_order_acquire) && gen == owner->m_sessionGen.load(std::memory_order_acquire))
                out.setPcmTap(owner->m_pcmTap);
        }

        const uint32_t nTitles = bd_get_titles(bd, TITLES_RELEVANT, 0);
        if (nTitles == 0 || abort.load(std::memory_order_acquire)) {
            bd_close(bd);
            out.close();
            if (!abort.load(std::memory_order_acquire))
                postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
            return;
        }

        QList<TitleInfo> titleList;
        for (uint32_t i = 0; i < nTitles && !abort.load(std::memory_order_acquire); ++i) {
            BLURAY_TITLE_INFO *ti = bd_get_title_info(bd, i, 0);
            const qint64 durMs = ti ? qint64(ti->duration / 90) : 0;
            QString name = QObject::tr("Title %1").arg(i + 1);
            if (durMs > 0) {
                name += QString("\t%1").arg(
                    QTime(0, 0).addMSecs(int(durMs)).toString(durMs >= 3600000 ? "h:mm:ss" : "m:ss"));
            }
            titleList.append({int(i), name, durMs});
            if (ti)
                bd_free_title_info(ti);
        }
        if (abort.load(std::memory_order_acquire)) {
            bd_close(bd);
            out.close();
            return;
        }

        int curTitle = bd_get_main_title(bd);
        if (curTitle < 0 || uint32_t(curTitle) >= nTitles)
            curTitle = 0;

        auto publishTitleChapters = [&](int titleIdx) {
            QList<NativeVideoPlayer::ChapterInfo> cList;
            qint64 durMs = 0;
            if (BLURAY_TITLE_INFO *ti = bd_get_title_info(bd, uint32_t(titleIdx), 0)) {
                durMs = qint64(ti->duration / 90);
                for (uint32_t c = 0; c < ti->chapter_count; ++c) {
                    const auto &ch = ti->chapters[c];
                    QString name = (ch.chapter_name && *ch.chapter_name) ? QString::fromUtf8(ch.chapter_name)
                                                                         : QObject::tr("Chapter %1").arg(c + 1);
                    cList.append({int(c), name, qint64(ch.start / 90)});
                }
                bd_free_title_info(ti);
            }
            QMetaObject::invokeMethod(
                owner,
                [o = owner, g = gen, titleList, cList, titleIdx, durMs] {
                    if (o->m_sessionGen != g)
                        return;
                    {
                        QMutexLocker lock(&o->m_metaMutex);
                        o->m_titles = titleList;
                        o->m_chapters = cList;
                        o->m_currentTitle = titleIdx;
                        o->m_currentChapter = cList.isEmpty() ? -1 : 0;
                    }
                    o->m_length.store(durMs, std::memory_order_release);
                    o->m_seekable.store(durMs > 0, std::memory_order_release);
                    o->setInMenu(false);
                    emit o->lengthChanged(durMs);
                    emit o->chaptersChanged();
                },
                Qt::QueuedConnection);
        };

        auto cleanupBd = qScopeGuard([&] {
            bd_close(bd);
            out.close();
        });

        while (!abort.load(std::memory_order_acquire)) {
            if (!bd_select_title(bd, uint32_t(curTitle))) {
                postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
                return;
            }
            publishTitleChapters(curTitle);

            DiscAvPipeline pipe(this);
            AVFormatContext *fmt = nullptr;
            AVIOContext *avio = nullptr;
            AVPacket *pkt = av_packet_alloc();
            auto cleanupTitle = qScopeGuard([&] {
                pipe.closeDecoders();
                av_packet_free(&pkt);
                if (fmt) {
                    fmt->pb = nullptr;
                    avformat_close_input(&fmt);
                }
                if (avio) {
                    av_freep(&avio->buffer);
                    avio_context_free(&avio);
                }
            });

            struct BdIoCtx {
                BLURAY *bd = nullptr;
                Session *self = nullptr;
            } bdIo{bd, this};
            auto bdRead = [](void *opaque, uint8_t *buf, int len) -> int {
                auto *ctx = static_cast<BdIoCtx *>(opaque);
                if (ctx->self->abort.load(std::memory_order_acquire))
                    return AVERROR_EXIT;
                const int r = bd_read(ctx->bd, buf, len);
                return r > 0 ? r : AVERROR_EOF;
            };
            auto bdSeek = [](void *opaque, int64_t offset, int whence) -> int64_t {
                auto *ctx = static_cast<BdIoCtx *>(opaque);
                if (ctx->self->abort.load(std::memory_order_acquire))
                    return AVERROR_EXIT;
                BLURAY *b = ctx->bd;
                if (whence == AVSEEK_SIZE)
                    return int64_t(bd_get_title_size(b));
                whence &= ~AVSEEK_FORCE;
                if (whence == SEEK_CUR)
                    offset += int64_t(bd_tell(b));
                else if (whence == SEEK_END)
                    offset += int64_t(bd_get_title_size(b));
                if (offset < 0)
                    return AVERROR(EINVAL);
                return bd_seek(b, uint64_t(offset));
            };

            unsigned char *ioBuf = static_cast<unsigned char *>(av_malloc(65536));
            avio = avio_alloc_context(ioBuf, 65536, 0, &bdIo, bdRead, nullptr, bdSeek);
            if (!avio) {
                av_free(ioBuf);
                postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
                return;
            }
            fmt = avformat_alloc_context();
            fmt->pb = avio;
            fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
            fmt->interrupt_callback.opaque = &abort;
            fmt->interrupt_callback.callback = [](void *opaque) -> int {
                return static_cast<const std::atomic<bool> *>(opaque)->load(std::memory_order_acquire) ? 1 : 0;
            };
            const AVInputFormat *mpegTs = av_find_input_format("mpegts");
            if (avformat_open_input(&fmt, nullptr, mpegTs, nullptr) < 0) {
                if (!abort.load(std::memory_order_acquire))
                    postError(QObject::tr("Could not open “%1”.").arg(parsed.path));
                return;
            }
            avformat_find_stream_info(fmt, nullptr);
            pipe.fmt = fmt;

            const int bestV = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
            const int bestA = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, bestV, nullptr, 0);
            if (bestV >= 0)
                pipe.openVideo(bestV);
            if (bestA >= 0)
                pipe.openAudio(bestA);
            pipe.publishStreams();

            // Apply initial resume seek AFTER probing so mpegts probe doesn't rewind to 0.
            if (startMs > 0) {
                bd_seek_time(bd, uint64_t(startMs) * 90ULL);
                avformat_flush(fmt);
                avio_flush(avio);
                currentTimeMs.store(qint64(bd_tell_time(bd) / 90), std::memory_order_release);
                startMs = 0;
            }

            if (startPaused || paused.load(std::memory_order_acquire)) {
                paused.store(true, std::memory_order_release);
                out.setPaused(true);
                postState(NativeDiscPlayer::Paused);
                startPaused = false;
            } else {
                postState(NativeDiscPlayer::Playing);
            }

            QElapsedTimer timeClock;
            timeClock.start();
            qint64 lastEmitMs = -1;
            int lastChapter = -1;
            bool switchedTitle = false;

            while (!abort.load(std::memory_order_acquire)) {
                if (const int t = reqTitle.exchange(-1, std::memory_order_acq_rel);
                    t >= 0 && uint32_t(t) < nTitles && t != curTitle) {
                    curTitle = t;
                    switchedTitle = true;
                    break;
                }
                if (const int c = reqChapter.exchange(-1, std::memory_order_acq_rel); c >= 0) {
                    bd_seek_chapter(bd, unsigned(c));
                    pipe.flushAll();
                    avformat_flush(fmt);
                    avio_flush(avio);
                    const qint64 ms = qint64(bd_tell_time(bd) / 90);
                    currentTimeMs.store(ms, std::memory_order_release);
                    lastChapter = c;
                    QMetaObject::invokeMethod(
                        owner,
                        [o = owner, g = gen, c, ms] {
                            if (o->m_sessionGen != g)
                                return;
                            {
                                QMutexLocker lock(&o->m_metaMutex);
                                o->m_currentChapter = c;
                            }
                            o->m_lastTime.store(ms, std::memory_order_release);
                            emit o->seeked(ms);
                            emit o->timeChanged(ms);
                            emit o->chaptersChanged();
                        },
                        Qt::QueuedConnection);
                }
                if (const qint64 sk = seekTargetMs.exchange(-1, std::memory_order_acq_rel); sk >= 0) {
                    bd_seek_time(bd, uint64_t(sk) * 90ULL);
                    pipe.flushAll();
                    avformat_flush(fmt);
                    avio_flush(avio);
                    const qint64 actualMs = qint64(bd_tell_time(bd) / 90);
                    currentTimeMs.store(actualMs, std::memory_order_release);
                    QMetaObject::invokeMethod(
                        owner,
                        [o = owner, g = gen, actualMs] {
                            if (o->m_sessionGen != g)
                                return;
                            o->m_lastTime.store(actualMs, std::memory_order_release);
                            emit o->seeked(actualMs);
                            emit o->timeChanged(actualMs);
                        },
                        Qt::QueuedConnection);
                }
                if (const int reqA = switchAudio.exchange(-2, std::memory_order_acq_rel); reqA != -2) {
                    pipe.openAudio(reqA);
                    pipe.publishStreams();
                }
                if (const int reqV = switchVideo.exchange(-2, std::memory_order_acq_rel); reqV != -2) {
                    pipe.openVideo(reqV);
                    pipe.publishStreams();
                }
                if (const int reqS = switchSub.exchange(-2, std::memory_order_acq_rel); reqS != -2) {
                    pipe.openSubtitle(reqS);
                    pipe.publishStreams();
                }

                if (paused.load(std::memory_order_acquire)) {
                    QMutexLocker lock(&wakeMutex);
                    wakeCond.wait(&wakeMutex, 30);
                    continue;
                }

                const int rr = av_read_frame(fmt, pkt);
                if (rr < 0) {
                    pipe.drainVideo();
                    out.setFinished(true);
                    while (!abort.load(std::memory_order_acquire) && !out.isDrained()) {
                        if (dummyOutput)
                            out.drainDummy(2048);
                        else {
                            QMutexLocker lock(&wakeMutex);
                            wakeCond.wait(&wakeMutex, 12);
                        }
                    }
                    if (abort.load(std::memory_order_acquire))
                        return;
                    QMetaObject::invokeMethod(
                        owner,
                        [o = owner, g = gen] {
                            if (o->m_sessionGen != g)
                                return;
                            o->setState(NativeDiscPlayer::Ended);
                            emit o->endReached();
                        },
                        Qt::QueuedConnection);
                    return;
                }
                pipe.decodePacket(pkt);
                av_packet_unref(pkt);

                if (timeClock.elapsed() >= 250) {
                    timeClock.restart();
                    const qint64 ms = qint64(bd_tell_time(bd) / 90);
                    const int curCh = int(bd_get_current_chapter(bd));
                    const bool chChanged = (curCh != lastChapter);
                    lastChapter = curCh;
                    currentTimeMs.store(ms, std::memory_order_release);
                    if (ms != lastEmitMs || chChanged) {
                        lastEmitMs = ms;
                        QMetaObject::invokeMethod(
                            owner,
                            [o = owner, g = gen, ms, curCh, chChanged] {
                                if (o->m_sessionGen != g)
                                    return;
                                {
                                    QMutexLocker lock(&o->m_metaMutex);
                                    o->m_currentChapter = curCh;
                                }
                                o->m_lastTime.store(ms, std::memory_order_release);
                                emit o->timeChanged(ms);
                                if (chChanged)
                                    emit o->chaptersChanged();
                            },
                            Qt::QueuedConnection);
                    }
                }
            }
            if (!switchedTitle)
                break;
        }
#endif
    }
};

// ---------------------------------------------------------------------------
// NativeDiscPlayer public interface

NativeDiscPlayer::NativeDiscPlayer(QObject *parent) : QObject(parent)
{
    m_volume.store(prefs().integer("audio/volume"), std::memory_order_relaxed);
    int sm = prefs().integer("audio/stereoMode");
    if (sm < 1 || sm > 5)
        sm = 1;
    m_stereoMode.store(sm, std::memory_order_relaxed);
    m_deviceId = prefs().string("audio/device");
    m_deinterlace = prefs().string("video/deinterlace");
}

NativeDiscPlayer::~NativeDiscPlayer()
{
    stopSession(true);
    const QList<Session *> retiring = m_retiring;
    m_retiring.clear();
    for (Session *s : retiring) {
        if (!s)
            continue;
        s->disconnect(this);
        s->out.setPcmTap({});
        s->requestAbort();
        s->wait();
        delete s;
    }
}

bool NativeDiscPlayer::hasCdio()
{
#ifdef KONOS_HAS_CDIO
    return true;
#else
    return false;
#endif
}

bool NativeDiscPlayer::hasDvdNav()
{
#ifdef KONOS_HAS_DVDNAV
    return true;
#else
    return false;
#endif
}

bool NativeDiscPlayer::hasBluray()
{
#ifdef KONOS_HAS_BLURAY
    return true;
#else
    return false;
#endif
}

NativeDiscPlayer::ParsedLocation NativeDiscPlayer::parseLocation(const QString &location)
{
    ParsedLocation out;
    if (location.startsWith(QLatin1String("cdda://"))) {
        out.kind = Kind::AudioCd;
        QString rest = location.mid(7);
        if (const int hash = rest.indexOf('#'); hash >= 0) {
            out.cdTrack = std::max(1, rest.mid(hash + 1).toInt());
            rest.truncate(hash);
        }
        out.path = QUrl::fromPercentEncoding(rest.toUtf8());
    } else if (location.startsWith(QLatin1String("dvd://")) || location.startsWith(QLatin1String("dvdsimple://"))) {
        out.kind = Kind::Dvd;
        const QString rest = location.section(QStringLiteral("://"), 1);
        out.path = QUrl::fromPercentEncoding(rest.toUtf8());
    } else if (location.startsWith(QLatin1String("bluray://"))) {
        out.kind = Kind::BluRay;
        const QString rest = location.section(QStringLiteral("://"), 1);
        out.path = QUrl::fromPercentEncoding(rest.toUtf8());
    }
    return out;
}

bool NativeDiscPlayer::canHandle(const QString &location)
{
    const ParsedLocation p = parseLocation(location);
    if (p.path.isEmpty())
        return false;
    switch (p.kind) {
    case Kind::AudioCd:
        return hasCdio();
    case Kind::Dvd:
        return hasDvdNav();
    case Kind::BluRay:
        return hasBluray();
    case Kind::None:
        return false;
    }
    return false;
}

uint32_t NativeDiscPlayer::dvdClutToArgb(uint32_t ycrcb, uint8_t alpha)
{
    const double y = double((ycrcb >> 16) & 0xFFu) - 16.0;
    const double cr = double((ycrcb >> 8) & 0xFFu) - 128.0;
    const double cb = double(ycrcb & 0xFFu) - 128.0;
    const int r = std::clamp(int(std::lround(1.164 * y + 1.596 * cr)), 0, 255);
    const int g = std::clamp(int(std::lround(1.164 * y - 0.813 * cr - 0.391 * cb)), 0, 255);
    const int b = std::clamp(int(std::lround(1.164 * y + 2.018 * cb)), 0, 255);
    return (uint32_t(alpha) << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
}

void NativeDiscPlayer::setFrameCallback(NativeVideoPlayer::FrameCallback cb)
{
    QMutexLocker lock(&m_cbMutex);
    m_frameCallback = std::move(cb);
}

void NativeDiscPlayer::setPcmTap(PipeWireOut::PcmTap tap)
{
    {
        QMutexLocker lock(&m_cbMutex);
        m_pcmTap = tap;
    }
    for (Session *s : m_retiring) {
        if (s)
            s->out.setPcmTap({});
    }
    if (m_session)
        m_session->out.setPcmTap(std::move(tap));
}

void NativeDiscPlayer::stopSession(bool waitSync)
{
    m_sessionGen.fetch_add(1, std::memory_order_acq_rel);
    if (m_session) {
        Session *s = m_session;
        m_session = nullptr;
        s->out.setMuted(true);
        s->out.setPcmTap({});
        s->requestAbort();
        if (waitSync) {
            s->wait();
            delete s;
        } else {
            m_retiring.append(s);
            connect(s, &QThread::finished, this, [this, s] {
                if (m_retiring.removeAll(s) > 0)
                    s->deleteLater();
            });
            if (s->isFinished() && m_retiring.removeAll(s) > 0) {
                s->disconnect(this);
                s->wait();
                delete s;
            }
        }
    }
    m_hwDecode.store(false, std::memory_order_relaxed);
    setInMenu(false);
}

void NativeDiscPlayer::setState(State s)
{
    if (m_state == s)
        return;
    m_state = s;
    emit stateChanged(s);
}

void NativeDiscPlayer::setInMenu(bool inMenu)
{
    const bool prev = m_inMenu.exchange(inMenu, std::memory_order_acq_rel);
    if (prev != inMenu)
        emit discMenuChanged(inMenu);
}

void NativeDiscPlayer::applyOutputGain()
{
    if (m_session) {
        m_session->out.setVolume(PipeWireOut::volumePercentToGain(m_volume.load(std::memory_order_relaxed)));
        m_session->out.setMuted(m_muted.load(std::memory_order_relaxed));
    }
}

void NativeDiscPlayer::pushFilterSpecToSession()
{
    if (!m_session)
        return;
    const QString spec = NativeAudioDsp::buildFilterSpec(m_rate, fx().data(), kOutSampleRate);
    {
        QMutexLocker lock(&m_session->filterMutex);
        m_session->wantedFilterSpec = spec;
    }
    m_session->filtersDirty.store(true, std::memory_order_release);
}

void NativeDiscPlayer::startSession(const QString &location, qint64 startMs, bool paused)
{
    const ParsedLocation parsed = parseLocation(location);
    // Wait synchronously if reopening the same optical device so exclusive drive locks release cleanly.
    const bool sameDevice = (m_session && m_session->parsed.path == parsed.path);
    stopSession(sameDevice);
    for (int i = m_retiring.size() - 1; i >= 0; --i) {
        Session *r = m_retiring.at(i);
        if (r && r->parsed.path == parsed.path) {
            m_retiring.removeAt(i);
            r->disconnect(this);
            r->out.setPcmTap({});
            r->requestAbort();
            r->wait();
            delete r;
        }
    }
    m_kind = parsed.kind;
    auto *s = new Session;
    s->owner = this;
    s->gen = m_sessionGen.load(std::memory_order_acquire);
    s->parsed = parsed;
    s->startMs = std::max<qint64>(0, startMs);
    s->startPaused = paused;
    s->dummyOutput = m_dummyOutput.load(std::memory_order_relaxed) ||
                     prefs().string("audio/output") == QLatin1String("dummy");
    s->wantHwDecode = prefs().flag("video/hw");
    s->deviceId = m_deviceId;
    s->rate.store(m_rate, std::memory_order_relaxed);
    s->audioDelayMs.store(m_audioDelayMs, std::memory_order_relaxed);
    s->wantedFilterSpec = NativeAudioDsp::buildFilterSpec(m_rate, fx().data(), kOutSampleRate);
    s->deinterlaceMode = m_deinterlace;
    m_session = s;
    s->start();
}

void NativeDiscPlayer::open(const QString &location, qint64 startMs, bool startPaused)
{
    stopSession();
    m_subRenderer.resetAll();
    m_location = location;
    m_kind = parseLocation(location).kind;
    m_length.store(0, std::memory_order_release);
    m_lastTime.store(std::max<qint64>(0, startMs), std::memory_order_release);
    m_seekable.store(false, std::memory_order_release);
    m_deferredPlay = false;
    {
        QMutexLocker lock(&m_metaMutex);
        m_titles.clear();
        m_chapters.clear();
        m_tracks.clear();
        m_currentTitle = -1;
        m_currentChapter = -1;
        m_selectedAudio = -1;
        m_selectedVideo = -1;
        m_selectedSub = -1;
    }

    emit mediaChanged();
    if (startPaused) {
        m_deferredPlay = true;
        setState(Paused);
        emit timeChanged(m_lastTime.load(std::memory_order_acquire));
        return;
    }
    startSession(location, startMs, false);
}

void NativeDiscPlayer::play()
{
    if (m_location.isEmpty())
        return;
    if (m_deferredPlay) {
        m_deferredPlay = false;
        startSession(m_location, m_lastTime.load(std::memory_order_acquire), false);
        return;
    }
    if (!m_session || m_state == Stopped || m_state == Ended || m_state == Error) {
        startSession(m_location, 0, false);
        return;
    }
    m_session->paused.store(false, std::memory_order_release);
    m_session->out.setPaused(false);
    m_session->requestWake();
    setState(Playing);
}

void NativeDiscPlayer::pause()
{
    if (m_deferredPlay)
        return;
    if (m_session && m_state != Paused && m_state != Stopped && m_state != Ended && m_state != Idle) {
        m_session->paused.store(true, std::memory_order_release);
        m_session->out.setPaused(true);
        setState(Paused);
    }
}

void NativeDiscPlayer::stop()
{
    m_deferredPlay = false;
    stopSession();
    m_subRenderer.resetAll();
    m_lastTime.store(0, std::memory_order_release);
    setState(Stopped);
}

void NativeDiscPlayer::seek(qint64 ms)
{
    const qint64 len = m_length.load(std::memory_order_acquire);
    const qint64 clamped = len > 0 ? std::clamp<qint64>(ms, 0, len) : std::max<qint64>(0, ms);
    m_lastTime.store(clamped, std::memory_order_release);
    if (m_deferredPlay) {
        emit seeked(clamped);
        emit timeChanged(clamped);
        return;
    }
    if (m_session) {
        m_session->seekTargetMs.store(clamped, std::memory_order_release);
        m_session->requestWake();
    }
}

void NativeDiscPlayer::setVolume(int percent)
{
    percent = std::clamp(percent, 0, 125);
    if (m_volume.exchange(percent, std::memory_order_relaxed) == percent)
        return;
    applyOutputGain();
}

void NativeDiscPlayer::setMuted(bool muted)
{
    if (m_muted.exchange(muted, std::memory_order_relaxed) == muted)
        return;
    applyOutputGain();
}

void NativeDiscPlayer::setRate(float rate)
{
    rate = std::clamp(rate, 0.25f, 4.0f);
    if (std::abs(m_rate - rate) < 0.001f)
        return;
    const float prev = m_rate;
    m_rate = rate;
    if (m_session) {
        if (m_kind == Kind::AudioCd)
            m_session->updateCdRate(prev, rate);
        else
            m_session->rate.store(rate, std::memory_order_release);
    }
    pushFilterSpecToSession();
}

void NativeDiscPlayer::setAudioDelay(qint64 ms)
{
    m_audioDelayMs = ms;
    if (m_session)
        m_session->audioDelayMs.store(ms, std::memory_order_relaxed);
}

void NativeDiscPlayer::setStereoMode(int mode)
{
    if (mode < 1 || mode > 5)
        mode = 1;
    m_stereoMode.store(mode, std::memory_order_relaxed);
    if (m_session)
        m_session->out.setStereoMode(mode);
}

void NativeDiscPlayer::setAudioDevice(const QString &id)
{
    if (m_deviceId == id)
        return;
    m_deviceId = id;
    if (m_session && !m_location.isEmpty()) {
        const qint64 pos = time();
        const bool wasPaused = (m_state == Paused);
        startSession(m_location, pos, wasPaused);
    }
}

void NativeDiscPlayer::setDeinterlace(const QString &mode)
{
    m_deinterlace = mode;
    if (m_session) {
        QMutexLocker lock(&m_session->filterMutex);
        m_session->deinterlaceMode = mode;
    }
}

void NativeDiscPlayer::markFiltersDirty()
{
    pushFilterSpecToSession();
}

void NativeDiscPlayer::navigate(Nav nav)
{
    if (m_session)
        m_session->handleNavigate(nav);
}

bool NativeDiscPlayer::discMenu()
{
    return m_session && m_session->handleDiscMenu();
}

void NativeDiscPlayer::pointerOnVideo(QPointF framePos, bool click)
{
    if (m_session)
        m_session->handlePointer(framePos, click);
}

QList<NativeDiscPlayer::TitleInfo> NativeDiscPlayer::titles() const
{
    QMutexLocker lock(&m_metaMutex);
    return m_titles;
}

int NativeDiscPlayer::currentTitle() const
{
    QMutexLocker lock(&m_metaMutex);
    return m_currentTitle;
}

void NativeDiscPlayer::setTitle(int index)
{
    if (m_session && index >= 0) {
        m_session->reqTitle.store(index, std::memory_order_release);
        m_session->requestWake();
    }
}

QList<NativeVideoPlayer::ChapterInfo> NativeDiscPlayer::chapters() const
{
    QMutexLocker lock(&m_metaMutex);
    return m_chapters;
}

int NativeDiscPlayer::currentChapter() const
{
    QMutexLocker lock(&m_metaMutex);
    return m_currentChapter;
}

void NativeDiscPlayer::setChapter(int index)
{
    if (m_session && index >= 0) {
        m_session->reqChapter.store(index, std::memory_order_release);
        m_session->requestWake();
    }
}

QList<NativeVideoPlayer::StreamTrack> NativeDiscPlayer::tracks() const
{
    QMutexLocker lock(&m_metaMutex);
    return m_tracks;
}

int NativeDiscPlayer::audioTrack() const
{
    QMutexLocker lock(&m_metaMutex);
    return m_selectedAudio;
}

int NativeDiscPlayer::videoTrack() const
{
    QMutexLocker lock(&m_metaMutex);
    return m_selectedVideo;
}

int NativeDiscPlayer::subtitleTrack() const
{
    QMutexLocker lock(&m_metaMutex);
    return m_selectedSub;
}

void NativeDiscPlayer::setAudioTrack(int streamId)
{
    {
        QMutexLocker lock(&m_metaMutex);
        m_selectedAudio = streamId;
    }
    if (m_session) {
        m_session->switchAudio.store(streamId, std::memory_order_release);
        m_session->requestWake();
    }
    emit tracksChanged();
}

void NativeDiscPlayer::setVideoTrack(int streamId)
{
    {
        QMutexLocker lock(&m_metaMutex);
        m_selectedVideo = streamId;
    }
    if (m_session) {
        m_session->switchVideo.store(streamId, std::memory_order_release);
        m_session->requestWake();
    }
    emit tracksChanged();
}

void NativeDiscPlayer::setSubtitleTrack(int streamId)
{
    {
        QMutexLocker lock(&m_metaMutex);
        m_selectedSub = streamId;
    }
    if (m_session) {
        m_session->switchSub.store(streamId, std::memory_order_release);
        m_session->requestWake();
    }
    emit tracksChanged();
}

NativeSubtitleRenderer::Overlay NativeDiscPlayer::renderSubtitleOverlay(qint64 timeMs, QSize targetPx)
{
    return m_subRenderer.render(timeMs, targetPx);
}

qint64 NativeDiscPlayer::time() const
{
    if (m_session && !m_deferredPlay)
        return m_session->currentTimeMs.load(std::memory_order_acquire);
    return m_lastTime.load(std::memory_order_acquire);
}
