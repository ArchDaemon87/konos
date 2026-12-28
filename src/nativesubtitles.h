#pragma once

#include <QByteArray>
#include <QImage>
#include <QList>
#include <QMutex>
#include <QRectF>
#include <QSize>
#include <QString>

#include <atomic>
#include <cstdint>

struct ass_library;
struct ass_renderer;
struct ass_track;

// Native subtitle renderer for Konos 2.0:
//  - Renders styled ASS/SSA subtitles (external files or embedded MKV/MP4
//    tracks with attached fonts) via libass at native display resolution.
//  - Renders decoded bitmap subtitles (Blu-ray PGS, DVD VobSub, DVB, XSUB)
//    into premultiplied RGBA overlays with normalized video-rect placement.
// Thread-safe: demux thread feeds fonts/packets/bitmaps while GUI paints.
class NativeSubtitleRenderer {
public:
    enum class Mode { None, Ass, Bitmap };

    struct Overlay {
        QImage image;    // Format_ARGB32_Premultiplied (null when nothing is on screen)
        QRectF normRect; // normalized [0..1] rectangle inside the displayed video rect
        quint64 serial = 0;
    };

    struct BitmapRect {
        QImage image; // Format_ARGB32_Premultiplied
        int x = 0, y = 0;
    };

    NativeSubtitleRenderer();
    ~NativeSubtitleRenderer();

    NativeSubtitleRenderer(const NativeSubtitleRenderer &) = delete;
    NativeSubtitleRenderer &operator=(const NativeSubtitleRenderer &) = delete;

    static bool hasLibass();

    void resetAll();
    void clearTrack();
    void clearDynamicCues(); // called on seek to clear stale bitmap cues

    Mode mode() const;
    bool isActive() const { return mode() != Mode::None; }

    // Embedded MKV/MP4 font attachments (valid across track switches within the same file).
    void clearFonts();
    void addFontAttachment(const QString &name, const QByteArray &data);

    // Styled ASS/SSA mode.
    void setVideoStorageSize(QSize size);
    bool loadAssFile(const QString &path);
    bool loadAssMemory(const QByteArray &scriptData);
    bool initAssStream(const QByteArray &codecPrivate);
    void feedAssChunk(const QByteArray &assChunk, qint64 startMs, qint64 durationMs);

    // Decoded bitmap mode (PGS, VobSub, DVB, XSUB).
    void initBitmapMode(QSize canvasSize);
    void pushBitmapCue(qint64 startMs, qint64 endMs, QList<BitmapRect> rects, QSize canvasSize);

    // Interactive DVD menu button highlight rectangle (normalized [0..1] in video frame).
    void setMenuHighlight(const QRectF &normRect, bool visible);
    void setMenuOverlay(QSize canvasSize, QList<BitmapRect> rects, const QRectF &highlightRect, bool highlightVisible);
    bool hasMenuHighlight() const;

    // Render the active subtitle overlay for the given media timestamp (ms) and
    // target pixel size (physical display pixels of the video rect).
    Overlay render(qint64 timeMs, QSize targetPx);

private:
    struct BitmapCue {
        qint64 startMs = 0;
        qint64 endMs = 0;
        QList<BitmapRect> rects;
        QSize canvasSize;
        quint64 id = 0;
    };

    void destroyAssTrackLocked();
    void ensureAssLibOnlyLocked();
    void ensureAssLibraryLocked();
    Overlay renderAssLocked(qint64 timeMs, QSize targetPx);
    Overlay renderBitmapLocked(qint64 timeMs);

    mutable QMutex m_mutex;
    std::atomic<Mode> m_mode{Mode::None};
    QSize m_storageSize;
    quint64 m_nextSerial = 1;

    // libass state
    ass_library *m_assLib = nullptr;
    ass_renderer *m_assRenderer = nullptr;
    ass_track *m_assTrack = nullptr;
    bool m_assIsDynamic = false;
    QSize m_lastAssTarget;
    QSize m_lastAssStorage;
    QImage m_lastAssImage;
    QRectF m_lastAssRect;
    quint64 m_assSerial = 0;
    bool m_assDirty = true;

    // Bitmap cue queue
    QSize m_bitmapCanvas;
    QList<BitmapCue> m_bitmapCues;
    quint64 m_nextCueId = 1;
    quint64 m_cachedBitmapCueId = 0;
    QImage m_cachedBitmapImage;
    QRectF m_cachedBitmapRect;
    quint64 m_bitmapSerial = 0;

    // Interactive DVD menu highlight box (cached across repaints)
    QRectF m_menuHighlightRect;
    std::atomic<bool> m_menuHighlightVisible{false};
    quint64 m_menuHighlightSerial = 0;
    quint64 m_cachedHiBaseSerial = 0;
    quint64 m_cachedHiSerial = 0;
    quint64 m_cachedHiOutSerial = 0;
    QSize m_cachedHiTarget;
    QImage m_cachedHiImage;
    QRectF m_cachedHiRect;
};
