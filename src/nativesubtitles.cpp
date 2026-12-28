#include "nativesubtitles.h"

#include <QFile>
#include <QPainter>

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef KONOS_HAS_LIBASS
#include <ass/ass.h>
#endif

namespace {

#ifdef KONOS_HAS_LIBASS
void quietAssLog(int, const char *, va_list, void *)
{
    // Suppress noisy libass fontconfig diagnostics in normal output.
}

// Blend a linked list of libass monochrome alpha bitmaps into a tight
// ARGB32_Premultiplied QImage and compute its normalized bounding rect.
void compositeAssImages(ASS_Image *head, QSize targetPx, QImage &outImage, QRectF &outNormRect)
{
    int minX = targetPx.width(), minY = targetPx.height();
    int maxX = 0, maxY = 0;
    for (ASS_Image *img = head; img; img = img->next) {
        if (img->w <= 0 || img->h <= 0 || !img->bitmap)
            continue;
        const uint8_t alpha = uint8_t(255u - (img->color & 0xFFu));
        if (alpha == 0)
            continue;
        minX = std::min(minX, img->dst_x);
        minY = std::min(minY, img->dst_y);
        maxX = std::max(maxX, img->dst_x + img->w);
        maxY = std::max(maxY, img->dst_y + img->h);
    }

    minX = std::clamp(minX, 0, targetPx.width());
    minY = std::clamp(minY, 0, targetPx.height());
    maxX = std::clamp(maxX, 0, targetPx.width());
    maxY = std::clamp(maxY, 0, targetPx.height());

    if (maxX <= minX || maxY <= minY) {
        outImage = QImage();
        outNormRect = QRectF();
        return;
    }

    const int bw = maxX - minX;
    const int bh = maxY - minY;
    QImage canvas(bw, bh, QImage::Format_ARGB32_Premultiplied);
    canvas.fill(Qt::transparent);

    for (ASS_Image *img = head; img; img = img->next) {
        if (img->w <= 0 || img->h <= 0 || !img->bitmap)
            continue;
        const uint32_t col = img->color;
        const uint32_t srcR = (col >> 24) & 0xFFu;
        const uint32_t srcG = (col >> 16) & 0xFFu;
        const uint32_t srcB = (col >> 8) & 0xFFu;
        const uint32_t srcA = 255u - (col & 0xFFu); // libass stores inverted alpha
        if (srcA == 0)
            continue;

        const int x0 = std::max(0, minX - img->dst_x);
        const int y0 = std::max(0, minY - img->dst_y);
        const int x1 = std::min(img->w, maxX - img->dst_x);
        const int y1 = std::min(img->h, maxY - img->dst_y);
        if (x1 <= x0 || y1 <= y0)
            continue;

        const int spanW = x1 - x0;
        for (int y = y0; y < y1; ++y) {
            const uint8_t *srcRow = img->bitmap + size_t(y) * size_t(img->stride) + x0;
            auto *dstRow = reinterpret_cast<uint32_t *>(canvas.scanLine(img->dst_y + y - minY)) + (img->dst_x + x0 - minX);
            for (int x = 0; x < spanW; ++x) {
                const uint32_t cov = srcRow[x];
                if (cov == 0)
                    continue;
                // Effective source alpha k in [0..255].
                const uint32_t k = (cov * srcA + 127u) / 255u;
                if (k == 0)
                    continue;
                const uint32_t sR = (srcR * k + 127u) / 255u;
                const uint32_t sG = (srcG * k + 127u) / 255u;
                const uint32_t sB = (srcB * k + 127u) / 255u;

                const uint32_t dst = dstRow[x];
                if (dst == 0 || k == 255u) {
                    dstRow[x] = (k << 24) | (sR << 16) | (sG << 8) | sB;
                } else {
                    const uint32_t invK = 255u - k;
                    const uint32_t dA = (dst >> 24) & 0xFFu;
                    const uint32_t dR = (dst >> 16) & 0xFFu;
                    const uint32_t dG = (dst >> 8) & 0xFFu;
                    const uint32_t dB = dst & 0xFFu;
                    const uint32_t oA = std::min(255u, k + (dA * invK + 127u) / 255u);
                    const uint32_t oR = std::min(255u, sR + (dR * invK + 127u) / 255u);
                    const uint32_t oG = std::min(255u, sG + (dG * invK + 127u) / 255u);
                    const uint32_t oB = std::min(255u, sB + (dB * invK + 127u) / 255u);
                    dstRow[x] = (oA << 24) | (oR << 16) | (oG << 8) | oB;
                }
            }
        }
    }

    outImage = std::move(canvas);
    outNormRect = QRectF(double(minX) / double(targetPx.width()), double(minY) / double(targetPx.height()),
                         double(bw) / double(targetPx.width()), double(bh) / double(targetPx.height()));
}
#endif

} // namespace

NativeSubtitleRenderer::NativeSubtitleRenderer() = default;

NativeSubtitleRenderer::~NativeSubtitleRenderer()
{
    QMutexLocker lock(&m_mutex);
    destroyAssTrackLocked();
#ifdef KONOS_HAS_LIBASS
    if (m_assRenderer) {
        ass_renderer_done(m_assRenderer);
        m_assRenderer = nullptr;
    }
    if (m_assLib) {
        ass_library_done(m_assLib);
        m_assLib = nullptr;
    }
#endif
}

bool NativeSubtitleRenderer::hasLibass()
{
#ifdef KONOS_HAS_LIBASS
    return true;
#else
    return false;
#endif
}

NativeSubtitleRenderer::Mode NativeSubtitleRenderer::mode() const
{
    return m_mode.load(std::memory_order_acquire);
}

void NativeSubtitleRenderer::ensureAssLibOnlyLocked()
{
#ifdef KONOS_HAS_LIBASS
    if (!m_assLib) {
        m_assLib = ass_library_init();
        if (m_assLib) {
            ass_set_message_cb(m_assLib, quietAssLog, nullptr);
            ass_set_extract_fonts(m_assLib, 1);
        }
    }
#endif
}

void NativeSubtitleRenderer::ensureAssLibraryLocked()
{
#ifdef KONOS_HAS_LIBASS
    ensureAssLibOnlyLocked();
    if (m_assLib && !m_assRenderer) {
        m_assRenderer = ass_renderer_init(m_assLib);
        if (m_assRenderer) {
            ass_set_fonts(m_assRenderer, nullptr, "sans-serif", ASS_FONTPROVIDER_AUTODETECT, nullptr, 1);
            ass_set_hinting(m_assRenderer, ASS_HINTING_LIGHT);
        }
    }
#endif
}

void NativeSubtitleRenderer::destroyAssTrackLocked()
{
#ifdef KONOS_HAS_LIBASS
    if (m_assTrack) {
        ass_free_track(m_assTrack);
        m_assTrack = nullptr;
    }
#endif
    m_assIsDynamic = false;
    m_lastAssImage = QImage();
    m_lastAssRect = QRectF();
    m_lastAssTarget = QSize();
    m_lastAssStorage = QSize();
    m_assDirty = true;
}

void NativeSubtitleRenderer::resetAll()
{
    QMutexLocker lock(&m_mutex);
    destroyAssTrackLocked();
    m_bitmapCues.clear();
    m_cachedBitmapCueId = 0;
    m_cachedBitmapImage = QImage();
    m_cachedBitmapRect = QRectF();
    m_menuHighlightRect = QRectF();
    m_menuHighlightVisible.store(false, std::memory_order_release);
    m_cachedHiImage = QImage();
    m_cachedHiTarget = QSize();
    m_mode.store(Mode::None, std::memory_order_release);
    m_storageSize = QSize();
#ifdef KONOS_HAS_LIBASS
    // libass requires destroying ASS_Renderer before ass_clear_fonts() to avoid UAF.
    if (m_assRenderer) {
        ass_renderer_done(m_assRenderer);
        m_assRenderer = nullptr;
    }
    if (m_assLib)
        ass_clear_fonts(m_assLib);
#endif
}

void NativeSubtitleRenderer::clearTrack()
{
    QMutexLocker lock(&m_mutex);
    destroyAssTrackLocked();
    m_bitmapCues.clear();
    m_cachedBitmapCueId = 0;
    m_cachedBitmapImage = QImage();
    m_cachedBitmapRect = QRectF();
    m_cachedHiImage = QImage();
    m_cachedHiTarget = QSize();
    m_mode.store(Mode::None, std::memory_order_release);
}

void NativeSubtitleRenderer::clearDynamicCues()
{
    QMutexLocker lock(&m_mutex);
    m_bitmapCues.clear();
    m_cachedBitmapCueId = 0;
    m_cachedBitmapImage = QImage();
    m_cachedBitmapRect = QRectF();
    m_cachedHiImage = QImage();
    m_cachedHiTarget = QSize();
#ifdef KONOS_HAS_LIBASS
    if (m_assIsDynamic && m_assTrack)
        ass_flush_events(m_assTrack);
#endif
    m_assDirty = true;
}

void NativeSubtitleRenderer::clearFonts()
{
    QMutexLocker lock(&m_mutex);
#ifdef KONOS_HAS_LIBASS
    // Destroy track and renderer before clearing fonts per libass API contract.
    destroyAssTrackLocked();
    if (m_assRenderer) {
        ass_renderer_done(m_assRenderer);
        m_assRenderer = nullptr;
    }
    if (m_assLib)
        ass_clear_fonts(m_assLib);
#endif
    if (m_mode.load(std::memory_order_relaxed) == Mode::Ass)
        m_mode.store(Mode::None, std::memory_order_release);
}

void NativeSubtitleRenderer::addFontAttachment(const QString &name, const QByteArray &data)
{
    if (data.isEmpty())
        return;
#ifdef KONOS_HAS_LIBASS
    QMutexLocker lock(&m_mutex);
    ensureAssLibOnlyLocked();
    if (!m_assLib)
        return;
    const QByteArray fname = (name.isEmpty() ? QStringLiteral("embedded.ttf") : name).toUtf8();
    ass_add_font(m_assLib, fname.constData(), data.constData(), int(data.size()));
    if (m_assRenderer)
        ass_set_fonts(m_assRenderer, nullptr, "sans-serif", ASS_FONTPROVIDER_AUTODETECT, nullptr, 1);
    m_assDirty = true;
#else
    Q_UNUSED(name);
    Q_UNUSED(data);
#endif
}

void NativeSubtitleRenderer::setVideoStorageSize(QSize size)
{
    QMutexLocker lock(&m_mutex);
    if (size.isValid() && size != m_storageSize) {
        m_storageSize = size;
        m_assDirty = true;
    }
}

bool NativeSubtitleRenderer::loadAssFile(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly) || f.size() > 50 * 1024 * 1024)
        return false;
    return loadAssMemory(f.readAll());
}

bool NativeSubtitleRenderer::loadAssMemory(const QByteArray &scriptData)
{
    if (scriptData.isEmpty())
        return false;
#ifdef KONOS_HAS_LIBASS
    QMutexLocker lock(&m_mutex);
    destroyAssTrackLocked();
    m_bitmapCues.clear();
    ensureAssLibraryLocked();
    if (!m_assLib || !m_assRenderer)
        return false;
    // ass_read_memory takes non-const char* (modifies temporary buffer in older versions).
    QByteArray copy = scriptData;
    m_assTrack = ass_read_memory(m_assLib, copy.data(), copy.size(), nullptr);
    if (!m_assTrack) {
        m_mode.store(Mode::None, std::memory_order_release);
        return false;
    }
    m_mode.store(Mode::Ass, std::memory_order_release);
    m_assDirty = true;
    return true;
#else
    Q_UNUSED(scriptData);
    return false;
#endif
}

bool NativeSubtitleRenderer::initAssStream(const QByteArray &codecPrivate)
{
#ifdef KONOS_HAS_LIBASS
    QMutexLocker lock(&m_mutex);
    destroyAssTrackLocked();
    m_bitmapCues.clear();
    ensureAssLibraryLocked();
    if (!m_assLib || !m_assRenderer)
        return false;
    m_assTrack = ass_new_track(m_assLib);
    if (!m_assTrack) {
        m_mode.store(Mode::None, std::memory_order_release);
        return false;
    }
    if (!codecPrivate.isEmpty()) {
        QByteArray copy = codecPrivate;
        ass_process_codec_private(m_assTrack, copy.data(), int(copy.size()));
    }
    m_assIsDynamic = true;
    m_mode.store(Mode::Ass, std::memory_order_release);
    m_assDirty = true;
    return true;
#else
    Q_UNUSED(codecPrivate);
    return false;
#endif
}

void NativeSubtitleRenderer::feedAssChunk(const QByteArray &assChunk, qint64 startMs, qint64 durationMs)
{
    if (assChunk.isEmpty())
        return;
#ifdef KONOS_HAS_LIBASS
    QMutexLocker lock(&m_mutex);
    if (m_mode.load(std::memory_order_relaxed) != Mode::Ass || !m_assTrack)
        return;
    QByteArray copy = assChunk;
    // FFmpeg's AVSubtitleRect::ass starts with "Dialogue:" or "ReadOrder,Layer,...".
    if (copy.startsWith("Dialogue:") || copy.startsWith("Comment:")) {
        ass_process_data(m_assTrack, copy.data(), int(copy.size()));
    } else {
        ass_process_chunk(m_assTrack, copy.data(), int(copy.size()), startMs, std::max<qint64>(1, durationMs));
    }
    m_assDirty = true;
#else
    Q_UNUSED(startMs);
    Q_UNUSED(durationMs);
#endif
}

void NativeSubtitleRenderer::initBitmapMode(QSize canvasSize)
{
    QMutexLocker lock(&m_mutex);
    destroyAssTrackLocked();
    m_bitmapCues.clear();
    m_cachedBitmapCueId = 0;
    m_cachedBitmapImage = QImage();
    m_cachedBitmapRect = QRectF();
    m_bitmapCanvas = canvasSize.isValid() ? canvasSize : QSize(1920, 1080);
    m_mode.store(Mode::Bitmap, std::memory_order_release);
}

void NativeSubtitleRenderer::pushBitmapCue(qint64 startMs, qint64 endMs, QList<BitmapRect> rects, QSize canvasSize)
{
    QMutexLocker lock(&m_mutex);
    if (m_mode.load(std::memory_order_relaxed) != Mode::Bitmap)
        return;
    // Cap any open previous cue (e.g. Blu-ray PGS cues stay active until the next
    // display set or clear packet arrives at startMs).
    for (BitmapCue &prev : m_bitmapCues) {
        if (prev.startMs <= startMs && prev.endMs > startMs)
            prev.endMs = startMs;
    }
    // Trim expired cues to keep memory bounded while preserving PGS lookahead.
    while (m_bitmapCues.size() >= 96)
        m_bitmapCues.removeFirst();

    if (rects.isEmpty()) {
        // Explicit clear packet (standard PGS hide event).
        m_cachedBitmapCueId = 0;
        return;
    }
    BitmapCue cue;
    cue.startMs = std::max<qint64>(0, startMs);
    cue.endMs = endMs > startMs ? endMs : (cue.startMs + 10000);
    cue.rects = std::move(rects);
    cue.canvasSize = canvasSize.isValid() ? canvasSize : m_bitmapCanvas;
    cue.id = m_nextCueId++;
    m_bitmapCues.append(std::move(cue));
}

NativeSubtitleRenderer::Overlay NativeSubtitleRenderer::renderAssLocked(qint64 timeMs, QSize targetPx)
{
#ifdef KONOS_HAS_LIBASS
    if (!m_assRenderer || !m_assTrack || targetPx.width() < 2 || targetPx.height() < 2)
        return {};

    const QSize wantStorage = m_storageSize.isValid() ? m_storageSize : targetPx;
    const bool sizeChanged = (targetPx != m_lastAssTarget || wantStorage != m_lastAssStorage);
    if (sizeChanged) {
        ass_set_frame_size(m_assRenderer, targetPx.width(), targetPx.height());
        ass_set_storage_size(m_assRenderer, wantStorage.width(), wantStorage.height());
        m_lastAssTarget = targetPx;
        m_lastAssStorage = wantStorage;
        m_assDirty = true;
    }

    int detectChange = 0;
    ASS_Image *head = ass_render_frame(m_assRenderer, m_assTrack, std::max<qint64>(0, timeMs), &detectChange);
    if (detectChange == 0 && !m_assDirty && !sizeChanged)
        return {m_lastAssImage, m_lastAssRect, m_assSerial};

    m_assDirty = false;
    if (!head) {
        m_lastAssImage = QImage();
        m_lastAssRect = QRectF();
        m_assSerial = m_nextSerial++;
        return {{}, {}, m_assSerial};
    }

    compositeAssImages(head, targetPx, m_lastAssImage, m_lastAssRect);
    m_assSerial = m_nextSerial++;
    return {m_lastAssImage, m_lastAssRect, m_assSerial};
#else
    Q_UNUSED(timeMs);
    Q_UNUSED(targetPx);
    return {};
#endif
}

NativeSubtitleRenderer::Overlay NativeSubtitleRenderer::renderBitmapLocked(qint64 timeMs)
{
    const BitmapCue *active = nullptr;
    for (int i = m_bitmapCues.size() - 1; i >= 0; --i) {
        const BitmapCue &c = m_bitmapCues.at(i);
        if (timeMs >= c.startMs && timeMs < c.endMs) {
            active = &c;
            break;
        }
    }
    if (!active) {
        if (m_cachedBitmapCueId != 0) {
            m_cachedBitmapCueId = 0;
            m_cachedBitmapImage = QImage();
            m_cachedBitmapRect = QRectF();
            m_bitmapSerial = m_nextSerial++;
        }
        return {{}, {}, m_bitmapSerial};
    }
    if (active->id == m_cachedBitmapCueId && !m_cachedBitmapImage.isNull())
        return {m_cachedBitmapImage, m_cachedBitmapRect, m_bitmapSerial};

    const int cw = std::max(2, active->canvasSize.width());
    const int ch = std::max(2, active->canvasSize.height());
    int minX = cw, minY = ch, maxX = 0, maxY = 0;
    for (const BitmapRect &r : active->rects) {
        if (r.image.isNull())
            continue;
        minX = std::min(minX, r.x);
        minY = std::min(minY, r.y);
        maxX = std::max(maxX, r.x + r.image.width());
        maxY = std::max(maxY, r.y + r.image.height());
    }
    minX = std::clamp(minX, 0, cw);
    minY = std::clamp(minY, 0, ch);
    maxX = std::clamp(maxX, 0, cw);
    maxY = std::clamp(maxY, 0, ch);
    if (maxX <= minX || maxY <= minY) {
        m_cachedBitmapCueId = active->id;
        m_cachedBitmapImage = QImage();
        m_cachedBitmapRect = QRectF();
        m_bitmapSerial = m_nextSerial++;
        return {{}, {}, m_bitmapSerial};
    }

    const int bw = maxX - minX;
    const int bh = maxY - minY;
    QImage comp(bw, bh, QImage::Format_ARGB32_Premultiplied);
    comp.fill(Qt::transparent);
    QPainter p(&comp);
    for (const BitmapRect &r : active->rects) {
        if (!r.image.isNull())
            p.drawImage(r.x - minX, r.y - minY, r.image);
    }
    p.end();

    m_cachedBitmapCueId = active->id;
    m_cachedBitmapImage = std::move(comp);
    m_cachedBitmapRect =
        QRectF(double(minX) / double(cw), double(minY) / double(ch), double(bw) / double(cw), double(bh) / double(ch));
    m_bitmapSerial = m_nextSerial++;
    return {m_cachedBitmapImage, m_cachedBitmapRect, m_bitmapSerial};
}

void NativeSubtitleRenderer::setMenuHighlight(const QRectF &normRect, bool visible)
{
    QMutexLocker lock(&m_mutex);
    const bool nextVis = visible && normRect.isValid() && normRect.width() > 0.001 && normRect.height() > 0.001;
    if (m_menuHighlightVisible.load(std::memory_order_relaxed) == nextVis && m_menuHighlightRect == normRect)
        return;
    m_menuHighlightVisible.store(nextVis, std::memory_order_release);
    m_menuHighlightRect = nextVis ? normRect : QRectF();
    m_menuHighlightSerial = m_nextSerial++;
}

void NativeSubtitleRenderer::setMenuOverlay(QSize canvasSize, QList<BitmapRect> rects, const QRectF &highlightRect,
                                            bool highlightVisible)
{
    QMutexLocker lock(&m_mutex);
    destroyAssTrackLocked();
    m_bitmapCues.clear();
    m_cachedBitmapCueId = 0;
    m_cachedBitmapImage = QImage();
    m_cachedBitmapRect = QRectF();
    m_bitmapCanvas = canvasSize.isValid() ? canvasSize : QSize(720, 480);
    m_mode.store(Mode::Bitmap, std::memory_order_release);
    if (!rects.isEmpty()) {
        BitmapCue cue;
        cue.startMs = 0;
        cue.endMs = qint64(1) << 50;
        cue.rects = std::move(rects);
        cue.canvasSize = m_bitmapCanvas;
        cue.id = m_nextCueId++;
        m_bitmapCues.append(std::move(cue));
    }
    const bool nextVis =
        highlightVisible && highlightRect.isValid() && highlightRect.width() > 0.001 && highlightRect.height() > 0.001;
    m_menuHighlightVisible.store(nextVis, std::memory_order_release);
    m_menuHighlightRect = nextVis ? highlightRect : QRectF();
    m_menuHighlightSerial = m_nextSerial++;
    m_cachedHiImage = QImage();
    m_cachedHiTarget = QSize();
}

bool NativeSubtitleRenderer::hasMenuHighlight() const
{
    return m_menuHighlightVisible.load(std::memory_order_acquire);
}

NativeSubtitleRenderer::Overlay NativeSubtitleRenderer::render(qint64 timeMs, QSize targetPx)
{
    QMutexLocker lock(&m_mutex);
    Overlay base;
    const Mode curMode = m_mode.load(std::memory_order_relaxed);
    if (curMode == Mode::Ass)
        base = renderAssLocked(timeMs, targetPx);
    else if (curMode == Mode::Bitmap)
        base = renderBitmapLocked(timeMs);

    if (!m_menuHighlightVisible.load(std::memory_order_relaxed) || targetPx.width() < 8 || targetPx.height() < 8)
        return base;

    // Return cached highlight / merged overlay image when nothing changed.
    const quint64 baseKey = base.image.isNull() ? 0 : base.serial;
    if (!m_cachedHiImage.isNull() && m_cachedHiBaseSerial == baseKey && m_cachedHiSerial == m_menuHighlightSerial &&
        m_cachedHiTarget == targetPx) {
        return {m_cachedHiImage, m_cachedHiRect, m_cachedHiOutSerial};
    }

    // Composite interactive DVD menu button highlight box at display resolution.
    if (base.image.isNull()) {
        const int bw = std::max(8, int(std::lround(m_menuHighlightRect.width() * targetPx.width())));
        const int bh = std::max(8, int(std::lround(m_menuHighlightRect.height() * targetPx.height())));
        QImage hi(bw, bh, QImage::Format_ARGB32_Premultiplied);
        hi.fill(Qt::transparent);
        QPainter p(&hi);
        p.setRenderHint(QPainter::Antialiasing, true);
        const qreal penW = std::clamp(qreal(targetPx.height()) * 0.0045, 2.0, 5.0);
        p.setBrush(QColor(255, 255, 255, 42));
        p.setPen(QPen(QColor(255, 255, 255, 220), penW));
        const qreal inset = penW * 0.5 + 1.0;
        p.drawRoundedRect(QRectF(inset, inset, bw - inset * 2.0, bh - inset * 2.0), 6.0, 6.0);
        p.end();
        m_cachedHiBaseSerial = 0;
        m_cachedHiSerial = m_menuHighlightSerial;
        m_cachedHiOutSerial = m_nextSerial++;
        m_cachedHiTarget = targetPx;
        m_cachedHiImage = std::move(hi);
        m_cachedHiRect = m_menuHighlightRect;
        return {m_cachedHiImage, m_cachedHiRect, m_cachedHiOutSerial};
    }

    // Merge highlight rectangle with active SPU bitmap overlay.
    const QRectF merged = base.normRect.united(m_menuHighlightRect);
    const int mw = std::max(8, int(std::lround(merged.width() * targetPx.width())));
    const int mh = std::max(8, int(std::lround(merged.height() * targetPx.height())));
    QImage comp(mw, mh, QImage::Format_ARGB32_Premultiplied);
    comp.fill(Qt::transparent);
    QPainter p(&comp);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);
    p.setRenderHint(QPainter::Antialiasing, true);
    auto toLocal = [&](const QRectF &r) {
        return QRectF(((r.x() - merged.x()) / merged.width()) * mw, ((r.y() - merged.y()) / merged.height()) * mh,
                      (r.width() / merged.width()) * mw, (r.height() / merged.height()) * mh);
    };
    p.drawImage(toLocal(base.normRect), base.image);
    const QRectF hRect = toLocal(m_menuHighlightRect);
    const qreal penW = std::clamp(qreal(targetPx.height()) * 0.0045, 2.0, 5.0);
    p.setBrush(QColor(255, 255, 255, 42));
    p.setPen(QPen(QColor(255, 255, 255, 220), penW));
    p.drawRoundedRect(hRect.adjusted(penW * 0.5, penW * 0.5, -penW * 0.5, -penW * 0.5), 6.0, 6.0);
    p.end();
    m_cachedHiBaseSerial = baseKey;
    m_cachedHiSerial = m_menuHighlightSerial;
    m_cachedHiOutSerial = m_nextSerial++;
    m_cachedHiTarget = targetPx;
    m_cachedHiImage = std::move(comp);
    m_cachedHiRect = merged;
    return {m_cachedHiImage, m_cachedHiRect, m_cachedHiOutSerial};
}
