#pragma once

#include <QElapsedTimer>
#include <QOpenGLBuffer>
#include <QOpenGLFunctions>
#include <QOpenGLWidget>
#include <QPixmap>
#include <optional>

class Player;

class QOpenGLShaderProgram;

// Paints the current video frame, album art for audio, or the idle screen.
// Frames arrive as planar YUV; colour conversion, scaling, the aspect-ratio
// override and crop all happen in one shader pass on the GPU.
class VideoWidget : public QOpenGLWidget, protected QOpenGLFunctions {
    Q_OBJECT
public:
    explicit VideoWidget(Player *player, QWidget *parent = nullptr);
    ~VideoWidget() override;

    static QStringList aspectRatios();
    void setAspectRatio(const QString &ratio);
    QString aspectRatio() const { return m_aspect; }
    // Picture transforms, done while painting (no reopening). Rotation is in
    // quarter turns clockwise; zoom 0 = fit the window, else a scale on top of it.
    void setRotation(int quarterTurns);
    int rotation() const { return m_rotation; }
    void setFlip(bool horizontal, bool vertical);
    bool flipH() const { return m_flipH; }
    bool flipV() const { return m_flipV; }
    void setZoom(double zoom);
    double zoom() const { return m_zoom; }
    static QList<QPair<QString, double>> zoomLevels();
    // Tone-maps HDR (PQ, BT.2020) pictures to SDR: for videos that look washed out.
    void setHdrToneMapping(bool on);
    bool hdrToneMapping() const { return m_hdr; }
    QImage snapshot() const;
    // Maps a widget position to video frame pixels; null if outside the picture.
    std::optional<QPointF> framePoint(const QPoint &pos) const;
    void updateAnimTimer();

signals:
    void clicked(const QPoint &pos);
    // The now-playing view's links (audio only): the track's album and artist.
    void albumClicked();
    void artistClicked();
    void doubleClicked();
    void contextMenuRequested(const QPoint &globalPos);
    void mouseMoved(const QPoint &pos);
    void wheelScrolled(int delta);
    void wheelScrolledSideways(int delta); // positive: to the right

protected:
    void initializeGL() override;
    void paintGL() override;
    void showEvent(QShowEvent *) override;
    void hideEvent(QHideEvent *) override;
    void changeEvent(QEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;
    void mouseDoubleClickEvent(QMouseEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void wheelEvent(QWheelEvent *) override;

private:
    // What the pointer is on in the now-playing view: the title/artist/album
    // links or the music player's visualizer / spinning-record toggle pills.
    enum Link { NoLink, TitleLink, ArtistLink, AlbumLink, VisualizerToggle, VinylToggle };
    Link linkAt(const QPoint &pos) const;
    void paintMusicToggles(class QPainter &p, qreal topY, bool overlayCorner);
    void toggleVisualizer();
    void showVisualizerMenu(const QPoint &globalPos);
    bool stepVinyl(qint64 nowNs);
    bool stepSpectrum(qint64 nowNs);
    void onFrameSwapped();
    bool isRendered() const;
    void releaseVideoVram();
    int frameIntervalMs() const;
    void syncRefreshRate();
    void loadArtwork();
    void ensureVinylCache(int radiusPx, qreal dpr) const;
    void paintVinyl(class QPainter &p, const QRectF &art) const;
    void paintSpectrum(class QPainter &p) const;
    void paintSubtitles(class QPainter &p, const QString &text) const;
    void paintSubOverlayGL(const QImage &img, const QRectF &target, const QRectF &normRect, quint64 serial,
                           bool applyTransform);
    bool paintVideo();
    void releaseGL();
    void paintAudio(class QPainter &p);
    void paintIdle(class QPainter &p);
    QRectF videoRect(const QSizeF &source) const;
    QRectF sourceRect(const QSize &frame) const;
    QSizeF orientedSize(const QSizeF &source) const; // width and height swap at 90° and 270°
    QPointF sourceCorner(QPointF screen) const;      // see the .cpp
    QPointF screenFromSource(QPointF src) const;

    Player *m_player;
    QString m_aspect = "Auto";
    int m_rotation = 0;
    bool m_flipH = false, m_flipV = false, m_hdr = false;
    double m_zoom = 0;
    QPixmap m_art;
    mutable QPixmap m_artScaled;
    mutable QSize m_artScaledPx;
    mutable qreal m_artScaledDpr = 0;
    mutable QPixmap m_vinylCache;
    mutable int m_vinylCacheRadius = 0;
    mutable qreal m_vinylCacheDpr = 0;
    mutable bool m_vinylCacheDark = true;
    struct SubtitleCache {
        QString text;
        QSize targetSize;
        qreal dpr = 0;
        QString font;
        QRgb color = 0;
        QRgb outline = 0;
        int size = 0;
        int sizePixels = 0;
        int outlineThickness = 0;
        int bgOpacity = 0;
        int margin = 0;
        QImage image;
        QPointF offset;
    };
    mutable SubtitleCache m_subCache;
    struct AudioTextCache {
        int width = 0;
        QString rawTitle, rawArtist, rawAlbum;
        QString title, artist, album, dot;
        int titleWidth = 0, artistWidth = 0, albumWidth = 0, dotWidth = 0;
    };
    mutable AudioTextCache m_audioText;
    struct SpectrumColors {
        bool valid = false;
        QColor base, mid, top, peak;
    };
    mutable SpectrumColors m_specColors;
    struct ToggleCache {
        bool valid = false;
        QString visLabel, vinylLabel;
        int visW = 0, vinylW = 0;
    };
    mutable ToggleCache m_toggleCache;
    bool m_visPrefOn = false;
    bool m_vinylPrefOn = true;
    QString m_artPath;
    QPoint m_pressPos;

    // Where the title, artist, album, and music toggles were last painted.
    QRectF m_titleRect, m_artistRect, m_albumRect, m_visRect, m_vinylRect;
    Link m_hoverLink = NoLink;
    // Vsync-paced animation state for the spinning record and visualizer
    // (driven by QOpenGLWidget::frameSwapped, with m_animTimer as fallback watchdog).
    class QTimer *m_animTimer = nullptr;
    QElapsedTimer m_animClock;
    bool m_animRunning = false;
    qint64 m_lastAnimSwapNs = 0;
    qreal m_vinylOut = 0.0;   // 0: behind the cover, 1: half out
    qreal m_vinylAngle = 0.0; // degrees, 33⅓ rpm while playing
    qint64 m_vinylStepNs = 0; // monotonic ns of the last presented vinyl step

    // Native monitor-synced vector FFT spectrum analyzer.
    class AudioSpectrum *m_spectrum = nullptr;
    qint64 m_spectrumStepNs = 0;
    bool m_spectrumVisible = false;
    QString m_lastSubText;
    QMetaObject::Connection m_screenConn;

    QOpenGLShaderProgram *m_program = nullptr;
    QOpenGLShaderProgram *m_subProgram = nullptr;
    QOpenGLBuffer m_vbo{QOpenGLBuffer::VertexBuffer};
    QOpenGLBuffer m_subVbo{QOpenGLBuffer::VertexBuffer};
    GLfloat m_lastVerts[16]{};
    bool m_vertsValid = false;
    GLfloat m_lastSubVerts[16]{};
    bool m_subVertsValid = false;
    int m_maxTexSize = 4096;
    QMetaObject::Connection m_glDestroyConn;
    int m_locScaleY = -1, m_locScaleC = -1, m_locCoef = -1, m_locHdr = -1;
    int m_locAdj1 = -1, m_locAdj2 = -1, m_locTexelY = -1, m_locPixMode = -1, m_locTexSizeY = -1;
    GLuint m_textures[3] = {0, 0, 0};
    GLuint m_pbos[3] = {0, 0, 0};
    GLuint m_subTex = 0;
    QSize m_subTexSize;
    quint64 m_uploadedSubSerial = 0;
    bool m_pboSupported = false;
    bool m_norm16Supported = true;
    bool m_norm16FallbackQueued = false;
    QSize m_planeSizes[3];
    GLint m_planeFormats[3] = {0, 0, 0};
    quint64 m_uploaded = 0; // serial of the frame currently in the textures
};
