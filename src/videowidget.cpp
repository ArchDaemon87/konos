#include "videowidget.h"
#include "audiospectrum.h"
#include "effects.h"
#include "locations.h"
#include "player.h"
#include "prefs.h"
#include "theme.h"

#include <QConicalGradient>
#include <QEvent>
#include <QImageReader>
#include <QMenu>
#include <QMouseEvent>
#include <QOpenGLContext>
#include <QRadialGradient>
#include <QScreen>
#include <QTextLayout>
#include <QTimer>
#include <QWindow>

#include <cmath>
#include <cstring>
#include <QOpenGLShaderProgram>
#include <QPainter>
#include <QPainterPath>

VideoWidget::VideoWidget(Player *player, QWidget *parent) : QOpenGLWidget(parent), m_player(player)
{
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setAcceptDrops(false); // the main window handles drops
    setAccessibleName(tr("Player"));
    m_visPrefOn = !prefs().string("audio/visualizer").isEmpty();
    m_vinylPrefOn = prefs().flag("music/spinningRecord");
    m_animClock.start();

    connect(player, &Player::frameReady, this, qOverload<>(&QWidget::update));
    connect(player, &Player::metaChanged, this, [this] {
        loadArtwork();
        update();
    });
    connect(player, &Player::mediaChanged, this, [this] {
        m_subCache.image = QImage();
        m_subCache.text.clear();
        m_uploadedSubSerial = 0;
        m_audioText.width = 0;
        m_norm16FallbackQueued = false;
        loadArtwork();
        updateAnimTimer();
        update();
    });
    connect(player, &Player::stateChanged, this, [this] {
        updateAnimTimer();
        update();
    });
    connect(&theme(), &Theme::changed, this, [this] {
        m_vinylCache = QPixmap();
        m_specColors.valid = false;
        m_toggleCache.valid = false;
        update();
    });

    m_spectrum = new AudioSpectrum(this);
    // Drive continuous animations 1:1 from QOpenGLWidget::frameSwapped so every
    // frame is phase-locked to Wayland/compositor vsync with zero timer beating.
    // m_animTimer serves only as a fallback watchdog if frameSwapped doesn't fire.
    m_animTimer = new QTimer(this);
    m_animTimer->setSingleShot(true);
    m_animTimer->setTimerType(Qt::PreciseTimer);
    m_animTimer->setInterval(24);
    connect(m_animTimer, &QTimer::timeout, this, [this] {
        if (m_animRunning && isRendered())
            update();
    });
    connect(this, &QOpenGLWidget::frameSwapped, this, &VideoWidget::onFrameSwapped);
    m_player->setPcmTap([spec = m_spectrum](const float *mono, int frames, int rate) {
        spec->pushDirectSamples(mono, frames, rate);
    });
    connect(player, &Player::videoSizeChanged, this, [this](const QSize &sz) {
        if (!sz.isEmpty() && !m_player->visualizerActive()) {
            // Release music-only pixmaps while watching video.
            m_art = QPixmap();
            m_artScaled = QPixmap();
            m_artScaledPx = QSize();
            m_vinylCache = QPixmap();
            m_artPath.clear();
        } else if (sz.isEmpty()) {
            releaseVideoVram();
        }
        updateAnimTimer();
    });
    connect(player, &Player::visualizerChanged, this, [this] {
        updateAnimTimer();
        update();
    });
    connect(player, &Player::seeked, this, [this] {
        if (m_player->isNativeSubtitleActive())
            update();
    });
    connect(player, &Player::timeChanged, this, [this](qint64 ms) {
        if (!isVisible() || !m_player->isNativeSubtitleActive())
            return;
        if (m_player->hasSubtitleOverlay()) {
            // While video is actively playing, frameReady already repaints at video FPS.
            if (!m_player->hasVideo() || !m_player->isPlaying())
                update();
            return;
        }
        const QString text = m_player->activeSubtitleText(ms);
        if (text != m_lastSubText)
            update();
    });
    connect(&fx(), &Effects::changed, this, [this](Effects::Group g) {
        if (g == Effects::Crop || g == Effects::VideoAdjust ||
            (g == Effects::SubtitleStyle && m_player->isNativeSubtitleActive()))
            update();
    });
    connect(&prefs(), &Prefs::changed, this, [this](const QString &key) {
        if (key == "music/spinningRecord") {
            m_vinylPrefOn = prefs().flag("music/spinningRecord");
            updateAnimTimer();
            update();
        } else if (key == "audio/visualizer") {
            m_visPrefOn = !prefs().string("audio/visualizer").isEmpty();
            update();
        }
    });
}

int VideoWidget::frameIntervalMs() const
{
    QScreen *scr = (window() && window()->windowHandle()) ? window()->windowHandle()->screen() : screen();
    const qreal hz = scr ? scr->refreshRate() : 60.0;
    if (hz >= 30.0 && hz <= 360.0)
        return qMax(4, qRound(1000.0 / hz));
    return 16;
}

void VideoWidget::syncRefreshRate()
{
    const int watchdogMs = frameIntervalMs() + 10;
    if (m_animTimer && m_animTimer->interval() != watchdogMs)
        m_animTimer->setInterval(watchdogMs);
}

void VideoWidget::showEvent(QShowEvent *e)
{
    QOpenGLWidget::showEvent(e);
    if (QWindow *win = window() ? window()->windowHandle() : nullptr) {
        disconnect(m_screenConn);
        m_screenConn = connect(win, &QWindow::screenChanged, this, [this] { syncRefreshRate(); });
    }
    syncRefreshRate();
    updateAnimTimer();
}

void VideoWidget::hideEvent(QHideEvent *e)
{
    m_animRunning = false;
    m_animTimer->stop();
    m_vinylStepNs = 0;
    m_spectrumStepNs = 0;
    m_spectrum->setActive(false);
    QOpenGLWidget::hideEvent(e);
}

void VideoWidget::changeEvent(QEvent *e)
{
    QOpenGLWidget::changeEvent(e);
    if (e->type() == QEvent::LanguageChange || e->type() == QEvent::FontChange) {
        m_toggleCache.valid = false;
        m_audioText.width = 0;
        m_subCache.text.clear();
        m_subCache.image = QImage();
        update();
    }
}

bool VideoWidget::isRendered() const
{
    return isVisible() && !(window() && window()->isMinimized());
}

void VideoWidget::updateAnimTimer()
{
    const bool rendered = isRendered();
    const bool playingVideo = m_player->hasVideo() && !m_player->visualizerActive();
    const bool activePlayback = m_player->isPlaying() || m_player->state() == Player::Paused;

    // Visualizer capture & animation demand.
    const bool keepCapture = rendered && m_player->visualizerActive() && activePlayback;
    const bool wantSpecAnim = keepCapture && m_player->isPlaying();
    m_spectrum->setDirectFeed(m_player->isUsingNativeAudio() || m_player->isUsingNativeVideo() ||
                              m_player->isUsingNativeDisc());
    m_spectrum->setActive(keepCapture);
    m_spectrum->setPlaying(wantSpecAnim);
    if (!keepCapture &&
        (!m_player->hasMedia() || m_player->hasVideo() || locations::isVideo(m_player->location()))) {
        m_spectrumVisible = false;
    } else if (wantSpecAnim) {
        m_spectrumVisible = true;
    }

    // Vinyl animation demand.
    bool wantVinylAnim = false;
    if (!rendered || playingVideo) {
        if (playingVideo) {
            m_vinylOut = 0.0;
            m_vinylAngle = 0.0;
        }
    } else {
        const bool enabled = m_vinylPrefOn;
        const bool spinning = enabled && m_player->isPlaying();
        const qreal target = enabled && activePlayback ? 1.0 : 0.0;
        wantVinylAnim = spinning || !qFuzzyCompare(m_vinylOut + 1.0, target + 1.0);
    }

    if (rendered && (wantSpecAnim || m_spectrumVisible || wantVinylAnim)) {
        if (!m_animRunning) {
            m_animRunning = true;
            m_lastAnimSwapNs = 0;
            m_vinylStepNs = 0;
            m_spectrumStepNs = 0;
            m_animTimer->start(frameIntervalMs() + 10);
            update();
        }
    } else {
        m_animRunning = false;
        m_animTimer->stop();
        m_lastAnimSwapNs = 0;
        m_vinylStepNs = 0;
        m_spectrumStepNs = 0;
    }
}

void VideoWidget::onFrameSwapped()
{
    if (!m_animRunning || !isRendered())
        return;
    // Cap animation cadence so high-Hz/unthrottled displays don't burn 240-1000+ FPS,
    // while keeping slight headroom below 60 Hz / 120 Hz vsync periods so normal monitors run 1:1.
    const qint64 minIntervalNs = m_spectrumVisible ? 7'500'000LL : 14'000'000LL;
    const qint64 nowNs = m_animClock.nsecsElapsed();
    const qint64 elapsedNs = m_lastAnimSwapNs > 0 ? (nowNs - m_lastAnimSwapNs) : minIntervalNs;
    if (elapsedNs >= minIntervalNs) {
        m_lastAnimSwapNs = nowNs;
        m_animTimer->start(frameIntervalMs() + 10);
        QMetaObject::invokeMethod(this, qOverload<>(&QWidget::update), Qt::QueuedConnection);
    } else {
        const int waitMs = qMax(1, int((minIntervalNs - elapsedNs + 999'999LL) / 1'000'000LL));
        m_animTimer->start(waitMs);
    }
}

void VideoWidget::releaseVideoVram()
{
    if (!context() || !context()->isValid())
        return;
    bool any = !m_subTexSize.isEmpty();
    for (int i = 0; i < 3; ++i)
        if (!m_planeSizes[i].isEmpty())
            any = true;
    if (!any)
        return;
    makeCurrent();
    if (QOpenGLContext::currentContext() != context())
        return;
    glActiveTexture(GL_TEXTURE0);
    if (m_pboSupported)
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    for (int i = 0; i < 3; ++i) {
        if (m_textures[i] && !m_planeSizes[i].isEmpty()) {
            glBindTexture(GL_TEXTURE_2D, m_textures[i]);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 0, 0, 0, GL_RED, GL_UNSIGNED_BYTE, nullptr);
            m_planeSizes[i] = QSize();
            m_planeFormats[i] = 0;
        }
    }
    if (m_subTex && !m_subTexSize.isEmpty()) {
        glBindTexture(GL_TEXTURE_2D, m_subTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        m_subTexSize = QSize();
        m_uploadedSubSerial = 0;
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    if (m_pboSupported) {
        for (int i = 0; i < 3; ++i) {
            if (m_pbos[i]) {
                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, m_pbos[i]);
                glBufferData(GL_PIXEL_UNPACK_BUFFER, 0, nullptr, GL_STREAM_DRAW);
            }
        }
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }
    m_uploaded = 0;
    doneCurrent();
}

void VideoWidget::loadArtwork()
{
    const QString path = m_player->artworkPath();
    if (path == m_artPath)
        return;
    m_artPath = path;
    m_artScaled = QPixmap();
    m_artScaledPx = QSize();
    m_vinylCache = QPixmap();
    if (m_artPath.isEmpty()) {
        m_art = QPixmap();
        return;
    }
    QImageReader reader(m_artPath);
    reader.setAutoTransform(true);
    const QSize full = reader.size();
    if (full.isValid() && (full.width() > 720 || full.height() > 720))
        reader.setScaledSize(full.scaled(720, 720, Qt::KeepAspectRatio));
    const QImage img = reader.read();
    m_art = img.isNull() ? QPixmap() : QPixmap::fromImage(img);
}

VideoWidget::~VideoWidget()
{
    if (m_player)
        m_player->setPcmTap({});
    // Disconnect before ~QOpenGLWidget destroys its context: otherwise the
    // aboutToBeDestroyed lambda fires after VideoWidget's members (including
    // m_vbo) have already been destroyed, crashing in QOpenGLBuffer::destroy().
    disconnect(m_glDestroyConn);
    if (context() && context()->isValid()) {
        makeCurrent();
        releaseGL();
        doneCurrent();
    }
}

#ifndef GL_RED
#define GL_RED 0x1903
#endif
#ifndef GL_RG
#define GL_RG 0x8227
#endif
#ifndef GL_R8
#define GL_R8 0x8229
#endif
#ifndef GL_RG8
#define GL_RG8 0x822B
#endif
#ifndef GL_R16
#define GL_R16 0x822A
#endif
#ifndef GL_RG16
#define GL_RG16 0x822C
#endif
#ifndef GL_PIXEL_UNPACK_BUFFER
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#endif

static const char *vertexShader = R"(
attribute vec2 position;
attribute vec2 texcoord;
varying vec2 uv;
void main()
{
    uv = texcoord;
    gl_Position = vec4(position, 0.0, 1.0);
})";

// Limited-range YUV (I420, NV12, 10-bit P010, 10-bit I0AL) to RGB with
// automatic 5-tap Catmull-Rom GPU upscaling, luminance-preserving ACES filmic
// HDR tone-mapping, and GPU image adjustments (sharpen, brightness, contrast,
// saturation, hue, gamma).
static const char *fragmentShader = R"(
#ifdef GL_ES
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif
#endif
varying vec2 uv;
uniform sampler2D planeY;
uniform sampler2D planeU;
uniform sampler2D planeV;
uniform vec2 scaleY;
uniform vec2 scaleC;
uniform vec4 coef;     // r = v, g = u, g = v, b = u
uniform float hdr;     // 1: PQ / BT.2020 -> SDR filmic tone-map
uniform vec4 adj1;     // brightness, contrast, saturation, gamma
uniform vec2 adj2;     // hueRadians, sharpen
uniform vec2 texelY;   // 1 pixel step in Y texture coordinates
uniform vec2 texSizeY; // Y texture dimensions in pixels
uniform vec3 pixMode;  // x: 1=semi-planar (NV12/P010), y: sample scale (1 or 65535/1023), z: 1=Catmull-Rom upscale
vec3 pqToLinear(vec3 e)
{
    vec3 p = pow(clamp(e, 1e-6, 1.0), vec3(1.0 / 78.84375));
    return pow(max(p - 0.8359375, 1e-6) / (18.8515625 - 18.6875 * p), vec3(1.0 / 0.1593017578125));
}
float sampleCatmullRomY(vec2 p)
{
    vec2 samplePos = p * texSizeY;
    vec2 texPos1 = floor(samplePos - 0.5) + 0.5;
    vec2 f = samplePos - texPos1;
    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);
    vec2 w12 = w1 + w2;
    vec2 offset12 = w2 / max(w12, vec2(1e-5));
    vec2 tc0  = vec2(clamp((texPos1.x - 1.0) * texelY.x, 0.0, scaleY.y), clamp((texPos1.y - 1.0) * texelY.y, 0.0, 1.0));
    vec2 tc3  = vec2(clamp((texPos1.x + 2.0) * texelY.x, 0.0, scaleY.y), clamp((texPos1.y + 2.0) * texelY.y, 0.0, 1.0));
    vec2 tc12 = vec2(clamp((texPos1.x + offset12.x) * texelY.x, 0.0, scaleY.y), clamp((texPos1.y + offset12.y) * texelY.y, 0.0, 1.0));
    float res = 0.0;
    res += texture2D(planeY, vec2(tc12.x, tc0.y)).r  * (w12.x * w0.y);
    res += texture2D(planeY, vec2(tc0.x,  tc12.y)).r * (w0.x  * w12.y);
    res += texture2D(planeY, vec2(tc12.x, tc12.y)).r * (w12.x * w12.y);
    res += texture2D(planeY, vec2(tc3.x,  tc12.y)).r * (w3.x  * w12.y);
    res += texture2D(planeY, vec2(tc12.x, tc3.y)).r  * (w12.x * w3.y);
    float wSum = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return clamp((res / max(wSum, 1e-5)) * pixMode.y, 0.0, 1.0);
}
void main()
{
    vec2 yuv = vec2(min(uv.x * scaleY.x, scaleY.y), uv.y);
    float y = pixMode.z > 0.5 ? sampleCatmullRomY(yuv) : clamp(texture2D(planeY, yuv).r * pixMode.y, 0.0, 1.0);
    if (adj2.y > 0.001) {
        float n = (texture2D(planeY, vec2(min(yuv.x + texelY.x, scaleY.y), yuv.y)).r
                 + texture2D(planeY, vec2(max(yuv.x - texelY.x, 0.0), yuv.y)).r
                 + texture2D(planeY, vec2(yuv.x, min(yuv.y + texelY.y, 1.0))).r
                 + texture2D(planeY, vec2(yuv.x, max(yuv.y - texelY.y, 0.0))).r) * pixMode.y;
        y = clamp(y + (y - 0.25 * n) * adj2.y * 1.6, 0.0, 1.0);
    }
    vec2 c = vec2(min(uv.x * scaleC.x, scaleC.y), uv.y);
    float u, v;
    if (pixMode.x > 0.5) {
        vec2 uvPair = texture2D(planeU, c).rg * pixMode.y;
        u = uvPair.x - 0.5;
        v = uvPair.y - 0.5;
    } else {
        u = texture2D(planeU, c).r * pixMode.y - 0.5;
        v = texture2D(planeV, c).r * pixMode.y - 0.5;
    }
    y = 1.164383 * (y - 0.062745);
    vec3 rgb = clamp(vec3(y + coef.x * v, y - coef.y * u - coef.z * v, y + coef.w * u), 0.0, 1.0);
    if (hdr > 0.5) {
        // PQ -> linear light (1.0 = 203 nit SDR reference white), BT.2020 -> BT.709,
        // then luminance-preserving ACES filmic roll-off for saturated highlights.
        vec3 l = pqToLinear(rgb) * (10000.0 / 203.0);
        l = mat3(1.6605, -0.1246, -0.0182, -0.5876, 1.1329, -0.1006, -0.0728, -0.0083, 1.1187) * l;
        l = max(l, vec3(0.0));
        float lum = max(dot(l, vec3(0.2126, 0.7152, 0.0722)), 1e-6);
        float mapped = (lum * (2.51 * lum + 0.03)) / (lum * (2.43 * lum + 0.59) + 0.14);
        vec3 outL = l * (mapped / lum);
        float hi = clamp((lum - 1.0) / 4.0, 0.0, 0.35);
        outL = mix(outL, vec3(mapped), hi);
        rgb = pow(clamp(outL, 0.0, 1.0), vec3(1.0 / 2.2));
    }
    rgb = ((rgb - 0.5) * adj1.y + 0.5) * adj1.x;
    if (abs(adj1.z - 1.0) > 0.001) {
        float luma = dot(rgb, vec3(0.2126, 0.7152, 0.0722));
        rgb = mix(vec3(luma), rgb, adj1.z);
    }
    if (abs(adj2.x) > 0.001) {
        float cs = cos(adj2.x);
        float sn = sin(adj2.x);
        vec3 k = vec3(0.57735027);
        rgb = rgb * cs + cross(k, rgb) * sn + k * dot(k, rgb) * (1.0 - cs);
    }
    rgb = clamp(rgb, 0.0, 1.0);
    if (abs(adj1.w - 1.0) > 0.001)
        rgb = pow(rgb, vec3(1.0 / max(adj1.w, 0.01)));
    gl_FragColor = vec4(rgb, 1.0);
})";

static const char *subFragmentShader = R"(
#ifdef GL_ES
precision mediump float;
#endif
varying vec2 uv;
uniform sampler2D subTex;
void main()
{
    gl_FragColor = texture2D(subTex, uv).bgra;
})";

void VideoWidget::initializeGL()
{
    initializeOpenGLFunctions();
    m_program = new QOpenGLShaderProgram;
    m_program->addShaderFromSourceCode(QOpenGLShader::Vertex, vertexShader);
    m_program->addShaderFromSourceCode(QOpenGLShader::Fragment, fragmentShader);
    m_program->bindAttributeLocation("position", 0);
    m_program->bindAttributeLocation("texcoord", 1);
    if (!m_program->link()) {
        qWarning() << "video shader failed to link:" << m_program->log();
        delete m_program;
        m_program = nullptr;
        return;
    }
    m_program->bind();
    m_program->setUniformValue("planeY", 0);
    m_program->setUniformValue("planeU", 1);
    m_program->setUniformValue("planeV", 2);
    m_locScaleY = m_program->uniformLocation("scaleY");
    m_locScaleC = m_program->uniformLocation("scaleC");
    m_locCoef = m_program->uniformLocation("coef");
    m_locHdr = m_program->uniformLocation("hdr");
    m_locAdj1 = m_program->uniformLocation("adj1");
    m_locAdj2 = m_program->uniformLocation("adj2");
    m_locTexelY = m_program->uniformLocation("texelY");
    m_locTexSizeY = m_program->uniformLocation("texSizeY");
    m_locPixMode = m_program->uniformLocation("pixMode");
    m_program->release();

    m_vbo.create();
    m_vbo.setUsagePattern(QOpenGLBuffer::StreamDraw);
    m_vbo.bind();
    m_vbo.allocate(16 * int(sizeof(GLfloat)));
    m_vbo.release();

    m_subProgram = new QOpenGLShaderProgram;
    m_subProgram->addShaderFromSourceCode(QOpenGLShader::Vertex, vertexShader);
    m_subProgram->addShaderFromSourceCode(QOpenGLShader::Fragment, subFragmentShader);
    m_subProgram->bindAttributeLocation("position", 0);
    m_subProgram->bindAttributeLocation("texcoord", 1);
    if (m_subProgram->link()) {
        m_subProgram->bind();
        m_subProgram->setUniformValue("subTex", 0);
        m_subProgram->release();
        m_subVbo.create();
        m_subVbo.setUsagePattern(QOpenGLBuffer::StreamDraw);
        m_subVbo.bind();
        m_subVbo.allocate(16 * int(sizeof(GLfloat)));
        m_subVbo.release();
        glGenTextures(1, &m_subTex);
        glBindTexture(GL_TEXTURE_2D, m_subTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    } else {
        delete m_subProgram;
        m_subProgram = nullptr;
    }
    m_subTexSize = QSize();
    m_uploadedSubSerial = 0;

    glGenTextures(3, m_textures);
    for (GLuint t : m_textures) {
        glBindTexture(GL_TEXTURE_2D, t);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    }
    glGenBuffers(3, m_pbos);
    // Probe PBO support once at context initialization instead of calling glGetError() per frame.
    while (glGetError() != GL_NO_ERROR) {}
    m_pboSupported = false;
    m_norm16Supported = !context()->isOpenGLES() || context()->hasExtension("GL_EXT_texture_norm16");
    m_player->setAllow10Bit(m_norm16Supported);
    if (m_pbos[0]) {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, m_pbos[0]);
        glBufferData(GL_PIXEL_UNPACK_BUFFER, 64, nullptr, GL_STREAM_DRAW);
        m_pboSupported = (glGetError() == GL_NO_ERROR);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }
    GLint maxTex = 4096;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTex);
    m_maxTexSize = qMax(2048, int(maxTex));
    m_vertsValid = false;
    m_subVertsValid = false;
    m_uploaded = 0;
    disconnect(m_glDestroyConn);
    m_glDestroyConn = connect(context(), &QOpenGLContext::aboutToBeDestroyed, this, [this] {
        if (context() && context()->isValid()) {
            makeCurrent();
            releaseGL();
            doneCurrent();
        }
    }, Qt::DirectConnection);
}

void VideoWidget::releaseGL()
{
    const bool hasCtx = context() && QOpenGLContext::currentContext() == context();
    if (hasCtx && (m_textures[0] || m_textures[1] || m_textures[2]))
        glDeleteTextures(3, m_textures);
    m_textures[0] = m_textures[1] = m_textures[2] = 0;
    if (hasCtx && (m_pbos[0] || m_pbos[1] || m_pbos[2]))
        glDeleteBuffers(3, m_pbos);
    m_pbos[0] = m_pbos[1] = m_pbos[2] = 0;
    if (hasCtx && m_subTex)
        glDeleteTextures(1, &m_subTex);
    m_subTex = 0;
    m_subTexSize = QSize();
    m_uploadedSubSerial = 0;
    m_pboSupported = false;
    m_vertsValid = false;
    m_subVertsValid = false;
    if (hasCtx && m_vbo.isCreated())
        m_vbo.destroy();
    if (hasCtx && m_subVbo.isCreated())
        m_subVbo.destroy();
    delete m_program;
    m_program = nullptr;
    delete m_subProgram;
    m_subProgram = nullptr;
    for (int i = 0; i < 3; ++i) {
        m_planeSizes[i] = QSize();
        m_planeFormats[i] = 0;
    }
    m_uploaded = 0;
}

bool VideoWidget::paintVideo()
{
    if (!m_program)
        return false;
    bool painted = false;
    m_player->withFrame([&](const Player::Frame &f) {
        const bool semiPlanar = f.format == Player::PixelFormat::NV12 || f.format == Player::PixelFormat::P010;
        const bool is16 = f.format == Player::PixelFormat::P010 || f.format == Player::PixelFormat::I0AL;
        if (is16 && !m_norm16Supported) {
            // If playback negotiated 10-bit before initializeGL() probed GL_EXT_texture_norm16,
            // restart once in place so vmemSetup() renegotiates 8-bit NV12/I420.
            if (!m_norm16FallbackQueued) {
                m_norm16FallbackQueued = true;
                m_player->setAllow10Bit(false);
                QMetaObject::invokeMethod(m_player, &Player::restart, Qt::QueuedConnection);
            }
            return;
        }
        const int planeCount = semiPlanar ? 2 : 3;
        const int yTexW = is16 ? (f.pitches[0] / 2) : f.pitches[0];
        const int cTexW = semiPlanar ? (is16 ? (f.pitches[1] / 4) : (f.pitches[1] / 2))
                                     : (is16 ? (f.pitches[1] / 2) : f.pitches[1]);

        // Upload only new pictures; repaints for UI changes reuse the textures.
        // Uses modern GL_R8/GL_RG8/GL_R16/GL_RG16 with async PBO buffer orphaning.
        if (f.serial != m_uploaded) {
            glActiveTexture(GL_TEXTURE0);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            for (int i = 0; i < planeCount; ++i) {
                const bool isChroma = i > 0;
                const QSize size(isChroma ? cTexW : yTexW, isChroma ? f.size.height() / 2 : f.size.height());
                const GLint internalFmt = (isChroma && semiPlanar) ? (is16 ? GL_RG16 : GL_RG8)
                                                                   : (is16 ? GL_R16 : GL_R8);
                const GLenum dataFmt = (isChroma && semiPlanar) ? GL_RG : GL_RED;
                const GLenum dataType = is16 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE;
                const size_t bytes = size_t(f.pitches[i]) * size_t(size.height());

                glBindTexture(GL_TEXTURE_2D, m_textures[i]);
                const bool usePbo = m_pboSupported && m_pbos[i];
                if (usePbo) {
                    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, m_pbos[i]);
                    glBufferData(GL_PIXEL_UNPACK_BUFFER, GLsizeiptr(bytes), f.planes[i], GL_STREAM_DRAW);
                }
                const void *srcPtr = usePbo ? nullptr : static_cast<const void *>(f.planes[i]);
                if (size != m_planeSizes[i] || internalFmt != m_planeFormats[i]) {
                    glTexImage2D(GL_TEXTURE_2D, 0, internalFmt, size.width(), size.height(), 0, dataFmt, dataType,
                                 srcPtr);
                    m_planeSizes[i] = size;
                    m_planeFormats[i] = internalFmt;
                } else {
                    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, size.width(), size.height(), dataFmt, dataType, srcPtr);
                }
            }
            if (m_pboSupported)
                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            if (semiPlanar && !m_planeSizes[2].isEmpty()) {
                // Switching from 3-plane I420 to 2-plane NV12/P010: release unused V-plane VRAM.
                glBindTexture(GL_TEXTURE_2D, m_textures[2]);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 0, 0, 0, GL_RED, GL_UNSIGNED_BYTE, nullptr);
                m_planeSizes[2] = QSize();
                m_planeFormats[2] = 0;
                if (m_pboSupported && m_pbos[2]) {
                    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, m_pbos[2]);
                    glBufferData(GL_PIXEL_UNPACK_BUFFER, 0, nullptr, GL_STREAM_DRAW);
                    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
                }
            }
            // Back to the default: Qt's text drawing uploads its glyphs with
            // this setting too, and garbles them at 1.
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            m_uploaded = f.serial;
        }

        if (width() <= 0 || height() <= 0)
            return;
        const qreal w = width(), h = height();
        const QRectF src = sourceRect(f.displaySize);
        const QRectF target = videoRect(orientedSize(src.size()));
        const GLfloat l = GLfloat(2 * target.left() / w - 1);
        const GLfloat r = GLfloat(2 * target.right() / w - 1);
        const GLfloat t = GLfloat(1 - 2 * target.top() / h);
        const GLfloat b = GLfloat(1 - 2 * target.bottom() / h);
        GLfloat texcoord[8];
        // Each screen corner (top-left, top-right, bottom-left, bottom-right)
        // samples the source corner that rotation and flips bring there.
        for (int i = 0; i < 4; ++i) {
            const QPointF s = sourceCorner(QPointF(i % 2, i / 2));
            texcoord[2 * i] = GLfloat((src.left() + s.x() * src.width()) / f.displaySize.width());
            texcoord[2 * i + 1] = GLfloat((src.top() + s.y() * src.height()) / f.displaySize.height());
        }

        const GLfloat verts[16] = {
            l, t, texcoord[0], texcoord[1],
            r, t, texcoord[2], texcoord[3],
            l, b, texcoord[4], texcoord[5],
            r, b, texcoord[6], texcoord[7],
        };

        m_program->bind();
        for (int i = 0; i < planeCount; ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, m_textures[i]);
        }
        glActiveTexture(GL_TEXTURE0);
        const float wy = float(f.size.width()), wc = float(f.size.width() / 2);
        const float hy = float(qMax(1, f.size.height()));
        const float yTexWf = float(qMax(1, yTexW)), cTexWf = float(qMax(1, cTexW));
        const qreal dpr = devicePixelRatioF();
        const QSizeF orientedSrc = orientedSize(src.size());
        const bool upscaling = (target.width() * dpr > orientedSrc.width() * 1.05) ||
                               (target.height() * dpr > orientedSrc.height() * 1.05);
        const float sampleScale = f.format == Player::PixelFormat::I0AL ? (65535.0f / 1023.0f) : 1.0f;
        m_program->setUniformValue(m_locScaleY, wy / yTexWf, (wy - 0.5f) / yTexWf);
        m_program->setUniformValue(m_locScaleC, wc / cTexWf, (wc - 0.5f) / cTexWf);
        m_program->setUniformValue(m_locHdr, m_hdr ? 1.0f : 0.0f);
        const EffectsData &ed = fx().data();
        m_program->setUniformValue(m_locAdj1, ed.brightness, ed.contrast, ed.saturation, ed.gamma);
        m_program->setUniformValue(m_locAdj2, ed.hue * (3.14159265f / 180.0f), ed.sharpen);
        m_program->setUniformValue(m_locTexelY, 1.0f / yTexWf, 1.0f / hy);
        m_program->setUniformValue(m_locTexSizeY, yTexWf, hy);
        m_program->setUniformValue(m_locPixMode, semiPlanar ? 1.0f : 0.0f, sampleScale, upscaling ? 1.0f : 0.0f);
        if (m_hdr) // BT.2020 non-constant luminance
            m_program->setUniformValue(m_locCoef, 1.678674f, 0.187326f, 0.650424f, 2.141772f);
        else if (f.bt709)
            m_program->setUniformValue(m_locCoef, 1.792741f, 0.213249f, 0.532909f, 2.112402f);
        else
            m_program->setUniformValue(m_locCoef, 1.596027f, 0.391762f, 0.812968f, 2.017232f);
        m_vbo.bind();
        if (!m_vertsValid || std::memcmp(m_lastVerts, verts, sizeof(verts)) != 0) {
            std::memcpy(m_lastVerts, verts, sizeof(verts));
            m_vertsValid = true;
            m_vbo.allocate(verts, int(sizeof(verts)));
        }
        m_program->enableAttributeArray(0);
        m_program->enableAttributeArray(1);
        m_program->setAttributeBuffer(0, GL_FLOAT, 0, 2, 4 * int(sizeof(GLfloat)));
        m_program->setAttributeBuffer(1, GL_FLOAT, 2 * int(sizeof(GLfloat)), 2, 4 * int(sizeof(GLfloat)));
        glDisable(GL_BLEND);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        m_program->disableAttributeArray(0);
        m_program->disableAttributeArray(1);
        m_vbo.release();
        m_program->release();
        painted = true;
    });
    return painted;
}

QStringList VideoWidget::aspectRatios()
{
    return {"Auto", "16:9", "4:3", "16:10", "21:9", "2.35:1", "2.39:1", "1:1", "5:4", "Fill", "Stretch"};
}

void VideoWidget::setAspectRatio(const QString &ratio)
{
    m_aspect = ratio;
    update();
}

void VideoWidget::setRotation(int quarterTurns)
{
    m_rotation = ((quarterTurns % 4) + 4) % 4;
    update();
}

void VideoWidget::setFlip(bool horizontal, bool vertical)
{
    m_flipH = horizontal;
    m_flipV = vertical;
    update();
}

QList<QPair<QString, double>> VideoWidget::zoomLevels()
{
    return {{tr("Fit to Window"), 0}, {"125%", 1.25}, {"150%", 1.5}, {"200%", 2.0}, {"300%", 3.0}};
}

void VideoWidget::setZoom(double zoom)
{
    m_zoom = zoom;
    update();
}

void VideoWidget::setHdrToneMapping(bool on)
{
    m_hdr = on;
    update();
}

QSizeF VideoWidget::orientedSize(const QSizeF &source) const
{
    return m_rotation % 2 ? source.transposed() : source;
}

// Screen position (0..1 in the picture) to source position (0..1): undo the
// clockwise rotation, then the flips (which apply to the picture as shown).
QPointF VideoWidget::sourceCorner(QPointF p) const
{
    if (m_flipH)
        p.setX(1 - p.x());
    if (m_flipV)
        p.setY(1 - p.y());
    for (int i = 0; i < m_rotation; ++i) // one clockwise quarter turn back
        p = QPointF(p.y(), 1 - p.x());
    return p;
}

QPointF VideoWidget::screenFromSource(QPointF p) const
{
    for (int i = 0; i < m_rotation; ++i) // one clockwise quarter turn forward
        p = QPointF(1 - p.y(), p.x());
    if (m_flipV)
        p.setY(1 - p.y());
    if (m_flipH)
        p.setX(1 - p.x());
    return p;
}

QRectF VideoWidget::videoRect(const QSizeF &source) const
{
    const QSizeF area = size();
    if (m_aspect == "Stretch" || source.isEmpty())
        return QRectF(QPointF(0, 0), area);
    double ar = source.width() / source.height();
    if (m_aspect != "Auto" && m_aspect != "Fill") {
        const QStringList parts = m_aspect.split(':');
        if (parts.size() == 2 && parts[1].toDouble() > 0)
            ar = parts[0].toDouble() / parts[1].toDouble();
    }
    if (m_aspect != "Auto" && m_aspect != "Fill" && m_rotation % 2)
        ar = 1 / ar; // a forced ratio describes the unrotated picture
    QSizeF target(area.width(), area.width() / ar);
    if (m_aspect == "Fill" ? target.height() < area.height() : target.height() > area.height())
        target = QSizeF(area.height() * ar, area.height());
    if (m_zoom > 0)
        target *= m_zoom;
    return QRectF(QPointF((area.width() - target.width()) / 2, (area.height() - target.height()) / 2), target);
}

QRectF VideoWidget::sourceRect(const QSize &frame) const
{
    const EffectsData &e = fx().data();
    QRectF src(0, 0, frame.width(), frame.height());
    src.adjust(e.cropLeft, e.cropTop, -e.cropRight, -e.cropBottom);
    if (src.width() < 16 || src.height() < 16)
        src = QRectF(0, 0, frame.width(), frame.height());
    return src;
}

std::optional<QPointF> VideoWidget::framePoint(const QPoint &pos) const
{
    const QSize frame = m_player->videoSize();
    if (frame.isEmpty())
        return std::nullopt;
    const QRectF src = sourceRect(frame);
    const QRectF target = videoRect(orientedSize(src.size()));
    if (!target.contains(pos))
        return std::nullopt;
    const QPointF s = sourceCorner(QPointF((pos.x() - target.x()) / target.width(), (pos.y() - target.y()) / target.height()));
    return QPointF(src.x() + s.x() * src.width(), src.y() + s.y() * src.height());
}

void VideoWidget::paintSubOverlayGL(const QImage &img, const QRectF &target, const QRectF &normRect, quint64 serial,
                                    bool applyTransform)
{
    if (img.isNull() || !normRect.isValid() || target.width() <= 0 || target.height() <= 0 || width() <= 0 ||
        height() <= 0)
        return;
    if (!m_subProgram || !m_subTex || !m_subVbo.isCreated() || img.format() != QImage::Format_ARGB32_Premultiplied) {
        const QRectF dst(target.x() + normRect.x() * target.width(), target.y() + normRect.y() * target.height(),
                         normRect.width() * target.width(), normRect.height() * target.height());
        glBindTexture(GL_TEXTURE_2D, 0);
        glEnable(GL_BLEND);
        QPainter p(this);
        p.setClipRect(rect());
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        p.drawImage(dst, img);
        return;
    }

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, m_subTex);
    if (serial == 0 || serial != m_uploadedSubSerial || img.size() != m_subTexSize) {
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        if (img.size() != m_subTexSize) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, img.width(), img.height(), 0, GL_RGBA, GL_UNSIGNED_BYTE,
                         img.constBits());
            m_subTexSize = img.size();
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, img.width(), img.height(), GL_RGBA, GL_UNSIGNED_BYTE,
                            img.constBits());
        }
        m_uploadedSubSerial = serial;
    }

    const qreal w = width(), h = height();
    const QPointF srcPts[4] = {
        normRect.topLeft(),
        normRect.topRight(),
        normRect.bottomLeft(),
        normRect.bottomRight(),
    };
    const GLfloat uvs[8] = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f};
    GLfloat verts[16];
    for (int i = 0; i < 4; ++i) {
        const QPointF sp = applyTransform ? screenFromSource(srcPts[i]) : srcPts[i];
        const qreal px = target.x() + sp.x() * target.width();
        const qreal py = target.y() + sp.y() * target.height();
        verts[4 * i + 0] = GLfloat(2.0 * px / w - 1.0);
        verts[4 * i + 1] = GLfloat(1.0 - 2.0 * py / h);
        verts[4 * i + 2] = uvs[2 * i];
        verts[4 * i + 3] = uvs[2 * i + 1];
    }

    m_subProgram->bind();
    m_subVbo.bind();
    if (!m_subVertsValid || std::memcmp(m_lastSubVerts, verts, sizeof(verts)) != 0) {
        std::memcpy(m_lastSubVerts, verts, sizeof(verts));
        m_subVertsValid = true;
        m_subVbo.write(0, verts, int(sizeof(verts)));
    }
    m_subProgram->enableAttributeArray(0);
    m_subProgram->enableAttributeArray(1);
    m_subProgram->setAttributeBuffer(0, GL_FLOAT, 0, 2, 4 * int(sizeof(GLfloat)));
    m_subProgram->setAttributeBuffer(1, GL_FLOAT, 2 * int(sizeof(GLfloat)), 2, 4 * int(sizeof(GLfloat)));
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisable(GL_BLEND);
    glBindTexture(GL_TEXTURE_2D, 0);
    m_subProgram->disableAttributeArray(0);
    m_subProgram->disableAttributeArray(1);
    m_subVbo.release();
    m_subProgram->release();
}

void VideoWidget::paintGL()
{
    // Fullscreen: pure black around a video, theme backdrop for music & visualizer.
    const bool isVis = m_player->visualizerActive();
    const QColor bg = (window()->isFullScreen() && !isVis) ? QColor(Qt::black) : theme().pal().videoBg;
    glClearColor(GLfloat(bg.redF()), GLfloat(bg.greenF()), GLfloat(bg.blueF()), 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    m_titleRect = m_artistRect = m_albumRect = m_visRect = m_vinylRect = QRectF();
    if (paintVideo()) {
        if (m_player->hasSubtitleOverlay()) {
            m_lastSubText.clear();
            const QSize frame = m_player->videoSize();
            const QRectF fullTarget = frame.isEmpty() ? QRectF(rect()) : videoRect(orientedSize(sourceRect(frame).size()));
            const bool inMenu = m_player->inDiscMenu();
            const bool transformed = (m_rotation != 0 || m_flipH || m_flipV);
            const QRectF target = (inMenu || transformed) ? fullTarget : fullTarget.intersected(QRectF(rect()));
            const qreal dpr = devicePixelRatioF();
            QSize targetPx(qMax(2, qRound(target.width() * dpr)), qMax(2, qRound(target.height() * dpr)));
            if (transformed && (m_rotation % 2))
                targetPx.transpose();
            if (targetPx.width() > m_maxTexSize || targetPx.height() > m_maxTexSize)
                targetPx.scale(m_maxTexSize, m_maxTexSize, Qt::KeepAspectRatio);
            const NativeSubtitleRenderer::Overlay ov = m_player->renderSubtitleOverlay(m_player->time(), targetPx);
            if (!ov.image.isNull() && ov.normRect.isValid())
                paintSubOverlayGL(ov.image, target, ov.normRect, ov.serial, transformed);
        } else if (m_player->isNativeSubtitleActive()) {
            const QString subText = m_player->activeSubtitleText(m_player->time());
            m_lastSubText = subText;
            if (!subText.isEmpty()) {
                glBindTexture(GL_TEXTURE_2D, 0);
                glEnable(GL_BLEND);
                QPainter p(this);
                p.setRenderHint(QPainter::Antialiasing);
                paintSubtitles(p, subText);
            }
        } else {
            m_lastSubText.clear();
        }
        return;
    }

    if (m_animRunning) {
        const qint64 nowNs = m_animClock.nsecsElapsed();
        const bool vinylActive = stepVinyl(nowNs);
        const bool specActive = stepSpectrum(nowNs);
        if (!vinylActive && !specActive) {
            m_animRunning = false;
            m_animTimer->stop();
        } else {
            m_animTimer->start(frameIntervalMs() + 10);
        }
    }

    QPainter p(this);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    if (m_player->hasMedia() && m_player->state() != Player::Error) {
        if (m_spectrumVisible)
            paintSpectrum(p);
        paintAudio(p);
    } else {
        paintIdle(p);
    }
}

void VideoWidget::paintSubtitles(QPainter &p, const QString &text) const
{
    if (text.isEmpty())
        return;
    const QSize frame = m_player->videoSize();
    const QRectF rawTarget = frame.isEmpty() ? QRectF(rect()) : videoRect(orientedSize(sourceRect(frame).size()));
    const QRectF target = rawTarget.intersected(QRectF(rect()));
    if (target.width() < 40 || target.height() < 40)
        return;

    const EffectsData &ed = fx().data();
    const QSize targetSz = target.size().toSize();
    const qreal dpr = devicePixelRatioF();
    const QString fontFamily = ed.subFont.isEmpty() ? font().family() : ed.subFont;
    const bool hit = !m_subCache.image.isNull() && m_subCache.text == text && m_subCache.targetSize == targetSz &&
                     qFuzzyCompare(m_subCache.dpr, dpr) && m_subCache.font == fontFamily &&
                     m_subCache.color == ed.subColor.rgba() && m_subCache.outline == ed.subOutline.rgba() &&
                     m_subCache.size == ed.subSize && m_subCache.sizePixels == ed.subSizePixels &&
                     m_subCache.outlineThickness == ed.subOutlineThickness &&
                     m_subCache.bgOpacity == ed.subBackgroundOpacity && m_subCache.margin == ed.subMargin;
    if (!hit) {
        const int px = ed.subSizePixels > 0 ? qBound(10, ed.subSizePixels, 140)
                                            : qBound(14, qRound(target.height() / qMax(6, ed.subSize)), 96);
        QFont f(fontFamily);
        f.setPixelSize(px);
        f.setWeight(QFont::DemiBold);
        const QFontMetricsF fm(f);
        const qreal maxW = qMax(80.0, target.width() * 0.90);

        struct Line {
            QString text;
            qreal width = 0;
        };
        QList<Line> lines;
        const QStringList paragraphs = text.split('\n');
        for (const QString &para : paragraphs) {
            QTextLayout layout(para, f);
            layout.beginLayout();
            while (true) {
                QTextLine line = layout.createLine();
                if (!line.isValid())
                    break;
                line.setLineWidth(maxW);
                const QString seg = para.mid(line.textStart(), line.textLength()).trimmed();
                if (!seg.isEmpty())
                    lines.append({seg, fm.horizontalAdvance(seg)});
            }
            layout.endLayout();
        }
        if (lines.isEmpty())
            return;

        const qreal lineH = fm.height() * 1.12;
        const qreal totalH = lines.size() * lineH;
        qreal blockW = 0.0;
        for (const Line &l : lines)
            blockW = qMax(blockW, l.width);

        const qreal strokeW = ed.subOutlineThickness > 0 ? qMax(1.0, ed.subOutlineThickness * 0.9) : 0.0;
        const qreal padX = ed.subBackgroundOpacity > 0 ? qMax(10.0, px * 0.45) : (strokeW + 4.0);
        const qreal padY = ed.subBackgroundOpacity > 0 ? qMax(5.0, px * 0.22) : (strokeW + 4.0);
        const qreal boxW = blockW + padX * 2.0;
        const qreal boxH = totalH + padY * 2.0;
        const qreal bottomPad = qMax(20.0, target.height() * 0.045) + ed.subMargin;
        const qreal topY = qMax(padY + 4.0, target.height() - bottomPad - totalH);

        QImage img(qMax(1, int(std::ceil(boxW * dpr))), qMax(1, int(std::ceil(boxH * dpr))),
                   QImage::Format_ARGB32_Premultiplied);
        img.setDevicePixelRatio(dpr);
        img.fill(Qt::transparent);

        QPainter ip(&img);
        ip.setRenderHint(QPainter::Antialiasing, true);
        if (ed.subBackgroundOpacity > 0) {
            ip.setPen(Qt::NoPen);
            ip.setBrush(QColor(0, 0, 0, qBound(0, ed.subBackgroundOpacity, 255)));
            ip.drawRoundedRect(QRectF(0.0, 0.0, boxW, boxH), 6.0, 6.0);
        }
        QPainterPath textPath;
        for (int i = 0; i < lines.size(); ++i) {
            const qreal x = (boxW - lines[i].width) * 0.5;
            const qreal baselineY = padY + i * lineH + fm.ascent();
            textPath.addText(x, baselineY, f, lines[i].text);
        }
        if (strokeW > 0.0) {
            QPen outlinePen(ed.subOutline, strokeW, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
            ip.strokePath(textPath, outlinePen);
        }
        ip.fillPath(textPath, ed.subColor);
        ip.end();

        m_subCache.text = text;
        m_subCache.targetSize = targetSz;
        m_subCache.dpr = dpr;
        m_subCache.font = fontFamily;
        m_subCache.color = ed.subColor.rgba();
        m_subCache.outline = ed.subOutline.rgba();
        m_subCache.size = ed.subSize;
        m_subCache.sizePixels = ed.subSizePixels;
        m_subCache.outlineThickness = ed.subOutlineThickness;
        m_subCache.bgOpacity = ed.subBackgroundOpacity;
        m_subCache.margin = ed.subMargin;
        m_subCache.image = std::move(img);
        m_subCache.offset = QPointF((target.width() - boxW) * 0.5, topY - padY);
    }

    p.drawImage(target.topLeft() + m_subCache.offset, m_subCache.image);
}

void VideoWidget::paintAudio(QPainter &p)
{
    // Audio-only media: album art (or a note) with title and artist.
    const Palette &c = theme().pal();
    p.setRenderHint(QPainter::Antialiasing);
    if (m_artPath != m_player->artworkPath())
        loadArtwork();
    const int side = qMin(qMin(width(), height()) / 2, 360);
    if (side <= 0)
        return;
    const QRectF art((width() - side) / 2.0, (height() - side) / 2.0 - 40, side, side);
    if (m_vinylOut > 0.001)
        paintVinyl(p, art); // before the sleeve: only the part past its edge shows
    if (!m_art.isNull()) {
        const qreal dpr = devicePixelRatioF();
        const QSize targetPx(qRound(side * dpr), qRound(side * dpr));
        if (m_artScaled.isNull() || m_artScaledPx != targetPx || !qFuzzyCompare(m_artScaledDpr, dpr)) {
            // Pre-bake the 12px rounded corners once so every animation frame
            // blits a single texture without an OpenGL stencil clip pass.
            QPixmap scaled = m_art.scaled(targetPx, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
            scaled = scaled.copy((scaled.width() - targetPx.width()) / 2, (scaled.height() - targetPx.height()) / 2,
                                 targetPx.width(), targetPx.height());
            scaled.setDevicePixelRatio(dpr);
            QPixmap rounded(targetPx);
            rounded.setDevicePixelRatio(dpr);
            rounded.fill(Qt::transparent);
            QPainter rp(&rounded);
            rp.setRenderHint(QPainter::Antialiasing);
            QPainterPath roundClip;
            roundClip.addRoundedRect(QRectF(0, 0, side, side), 12, 12);
            rp.setClipPath(roundClip);
            rp.drawPixmap(0, 0, scaled);
            rp.end();
            m_artScaled = rounded;
            m_artScaledPx = targetPx;
            m_artScaledDpr = dpr;
        }
        p.drawPixmap(art.topLeft(), m_artScaled);
    } else {
        QPainterPath clip;
        clip.addRoundedRect(art, 12, 12);
        p.fillPath(clip, theme().tone(QColor(0x1c, 0x1c, 0x1c)));
        const int is = side / 3;
        p.drawPixmap(QPointF(art.center().x() - is / 2.0, art.center().y() - is / 2.0),
                     theme().pixmap("note", theme().accent(), is, devicePixelRatioF()));
    }
    QFont titleFont = font();
    titleFont.setPixelSize(20);
    titleFont.setWeight(QFont::Medium);
    QFont subFont = font();
    subFont.setPixelSize(15);
    subFont.setWeight(QFont::Normal);

    const QString rawTitle = m_player->title();
    const QString rawArtist = m_player->artist();
    const QString rawAlbum = m_player->album();
    if (m_audioText.width != width() || m_audioText.rawTitle != rawTitle || m_audioText.rawArtist != rawArtist ||
        m_audioText.rawAlbum != rawAlbum) {
        const QFontMetrics titleFm(titleFont);
        const QFontMetrics fm(subFont);
        const int room = qMax(60, (width() - 80) / 2);
        m_audioText.width = width();
        m_audioText.rawTitle = rawTitle;
        m_audioText.rawArtist = rawArtist;
        m_audioText.rawAlbum = rawAlbum;
        m_audioText.title = titleFm.elidedText(rawTitle, Qt::ElideRight, qMax(40, width() - 80));
        m_audioText.titleWidth = titleFm.horizontalAdvance(m_audioText.title);
        m_audioText.artist = fm.elidedText(rawArtist, Qt::ElideRight, room);
        m_audioText.album = fm.elidedText(rawAlbum, Qt::ElideRight, room);
        m_audioText.dot = m_audioText.artist.isEmpty() || m_audioText.album.isEmpty() ? QString() : QStringLiteral("  ·  ");
        m_audioText.artistWidth = m_audioText.artist.isEmpty() ? 0 : fm.horizontalAdvance(m_audioText.artist);
        m_audioText.albumWidth = m_audioText.album.isEmpty() ? 0 : fm.horizontalAdvance(m_audioText.album);
        m_audioText.dotWidth = fm.horizontalAdvance(m_audioText.dot);
    }

    p.setFont(titleFont);
    p.setPen(theme().tone(QColor(0xe6, 0xe6, 0xe6)));
    m_titleRect = QRectF((width() - m_audioText.titleWidth) / 2.0, art.bottom() + 20, m_audioText.titleWidth, 30);
    p.drawText(m_titleRect, Qt::AlignCenter, m_audioText.title);
    if (m_hoverLink == TitleLink)
        p.drawLine(QPointF(m_titleRect.left(), m_titleRect.bottom() - 2),
                   QPointF(m_titleRect.right(), m_titleRect.bottom() - 2));

    // Artist and album under the title, each a link to its page.
    p.setFont(subFont);
    const QString &artist = m_audioText.artist;
    const QString &album = m_audioText.album;
    const QString &dot = m_audioText.dot;
    const int artistWidth = m_audioText.artistWidth;
    const int albumWidth = m_audioText.albumWidth;
    const int dotWidth = m_audioText.dotWidth;
    const QRectF line(0, m_titleRect.bottom() + 4, width(), 24);
    qreal x = (width() - (artistWidth + dotWidth + albumWidth)) / 2.0;
    if (artistWidth > 0) {
        m_artistRect = QRectF(x, line.top(), artistWidth, line.height());
        p.setPen(m_hoverLink == ArtistLink ? theme().accent().lighter(120) : theme().accent());
        p.drawText(m_artistRect, Qt::AlignCenter, artist);
        if (m_hoverLink == ArtistLink)
            p.drawLine(QPointF(x, line.bottom() - 3), QPointF(x + artistWidth, line.bottom() - 3));
        x += artistWidth;
    }
    if (dotWidth > 0) {
        p.setPen(c.textMuted);
        p.drawText(QRectF(x, line.top(), dotWidth, line.height()), Qt::AlignCenter, dot);
        x += dotWidth;
    }
    if (albumWidth > 0) {
        m_albumRect = QRectF(x, line.top(), albumWidth, line.height());
        p.setPen(m_hoverLink == AlbumLink ? c.text : c.textDim);
        p.drawText(m_albumRect, Qt::AlignCenter, album);
        if (m_hoverLink == AlbumLink)
            p.drawLine(QPointF(x, line.bottom() - 3), QPointF(x + albumWidth, line.bottom() - 3));
    }

    paintMusicToggles(p, line.bottom() + 18, false);
}

void VideoWidget::paintMusicToggles(QPainter &p, qreal topY, bool overlayCorner)
{
    const Palette &c = theme().pal();
    const bool visOn = m_visPrefOn;
    const bool vinylOn = m_vinylPrefOn;
    const int rad = theme().radius();
    const qreal dpr = devicePixelRatioF();

    QFont f = font();
    f.setPixelSize(12);
    f.setWeight(QFont::Medium);
    p.setFont(f);

    constexpr int iconSize = 15;
    constexpr int padX = 12;
    constexpr int gap = 7;
    constexpr int pillH = 30;
    if (!m_toggleCache.valid) {
        const QFontMetrics fm(f);
        m_toggleCache.visLabel = tr("Visualizer");
        m_toggleCache.vinylLabel = tr("Spinning Record");
        m_toggleCache.visW = padX * 2 + iconSize + gap + fm.horizontalAdvance(m_toggleCache.visLabel);
        m_toggleCache.vinylW = padX * 2 + iconSize + gap + fm.horizontalAdvance(m_toggleCache.vinylLabel);
        m_toggleCache.valid = true;
    }
    const QString &visLabel = m_toggleCache.visLabel;
    const QString &vinylLabel = m_toggleCache.vinylLabel;
    const int visW = m_toggleCache.visW;
    const int vinylW = m_toggleCache.vinylW;

    auto drawPill = [&](const QRectF &rect, const QString &iconName, const QString &label, bool active, bool hovered) {
        QColor fill = active ? theme().accent() : (hovered ? c.hover : c.surface);
        if (overlayCorner && !active)
            fill.setAlpha(210);
        const QColor fg = active ? theme().onAccent() : (hovered ? c.text : c.textDim);
        p.setPen(active ? Qt::NoPen : QPen(c.border, 1));
        p.setBrush(fill);
        p.drawRoundedRect(rect.adjusted(0.5, 0.5, -0.5, -0.5), rad, rad);

        const bool rtl = layoutDirection() == Qt::RightToLeft;
        const qreal iconX = rtl ? (rect.right() - padX - iconSize) : (rect.left() + padX);
        p.drawPixmap(QPointF(iconX, rect.center().y() - iconSize / 2.0),
                     theme().pixmap(iconName, fg, iconSize, dpr));
        p.setPen(fg);
        const QRectF textRect = rtl ? QRectF(rect.left() + padX, rect.top(), rect.width() - padX * 2 - iconSize - gap,
                                             rect.height())
                                    : QRectF(rect.left() + padX + iconSize + gap, rect.top(),
                                             rect.width() - padX * 2 - iconSize - gap, rect.height());
        p.drawText(textRect, Qt::AlignVCenter | (rtl ? Qt::AlignRight : Qt::AlignLeft), label);
    };

    if (overlayCorner) {
        const bool rtl = layoutDirection() == Qt::RightToLeft;
        const qreal x = rtl ? 16.0 : (width() - visW - 16.0);
        m_visRect = QRectF(x, topY, visW, pillH);
        m_vinylRect = QRectF();
        drawPill(m_visRect, "audio", visLabel, visOn, m_hoverLink == VisualizerToggle);
        return;
    }

    constexpr int spacing = 10;
    const qreal totalW = visW + spacing + vinylW;
    const qreal startX = (width() - totalW) / 2.0;
    const bool rtl = layoutDirection() == Qt::RightToLeft;
    m_visRect = QRectF(rtl ? (startX + vinylW + spacing) : startX, topY, visW, pillH);
    m_vinylRect = QRectF(rtl ? startX : (startX + visW + spacing), topY, vinylW, pillH);
    drawPill(m_visRect, "audio", visLabel, visOn, m_hoverLink == VisualizerToggle);
    drawPill(m_vinylRect, "disc", vinylLabel, vinylOn, m_hoverLink == VinylToggle);
}

void VideoWidget::toggleVisualizer()
{
    if (prefs().string("audio/visualizer").isEmpty()) {
        const QString saved = AudioSpectrum::normalizeMode(prefs().string("audio/visualizerMode"));
        prefs().set("audio/visualizer", saved.isEmpty() ? QStringLiteral("spectrum") : saved);
    } else {
        prefs().set("audio/visualizer", QString());
    }
}

void VideoWidget::showVisualizerMenu(const QPoint &globalPos)
{
    QMenu menu(this);
    const QString current = AudioSpectrum::normalizeMode(prefs().string("audio/visualizer"));
    for (const auto &[label, mode] : QList<QPair<QString, QString>>{{tr("Off (Cover Art)"), ""},
                                                                    {tr("Spectrum"), "spectrum"},
                                                                    {tr("Mirror"), "mirror"},
                                                                    {tr("Oscilloscope"), "wave"}}) {
        QAction *a = menu.addAction(label, this, [mode] { prefs().set("audio/visualizer", mode); });
        a->setCheckable(true);
        a->setChecked(current == mode);
    }
    menu.exec(globalPos);
}

void VideoWidget::paintIdle(QPainter &p)
{
    p.setRenderHint(QPainter::Antialiasing);
    const int s = qMin(110, height() / 5);
    const QRectF logo((width() - s) / 2.0, height() / 2.0 - s - 10, s, s);
    Theme::paintLogo(&p, logo);
    QFont f = font();
    f.setPixelSize(15);
    p.setFont(f);
    p.setPen(theme().tone(QColor(0x80, 0x80, 0x80)));
    const QString text = m_player->state() == Player::Error
                             ? tr("This media couldn't be played.")
                             : tr("Drop media here, or press Ctrl+O to open a file");
    p.drawText(QRectF(0, logo.bottom() + 28, width(), 24), Qt::AlignCenter, text);
}

bool VideoWidget::stepSpectrum(qint64 nowNs)
{
    if (!m_spectrumVisible && !(m_spectrum->isActive() && m_spectrum->isPlaying())) {
        m_spectrumStepNs = 0;
        return false;
    }
    const float dt =
        m_spectrumStepNs > 0 ? qBound(0.001f, float(double(nowNs - m_spectrumStepNs) * 1e-9), 0.1f) : (1.0f / 60.0f);
    m_spectrumStepNs = nowNs;
    const QString mode = AudioSpectrum::normalizeMode(m_player->visualizer());
    const bool alive = m_spectrum->step(dt, mode);
    m_spectrumVisible = (m_spectrum->isActive() && m_spectrum->isPlaying()) || alive;
    if (!m_spectrumVisible)
        m_spectrumStepNs = 0;
    return m_spectrumVisible;
}

void VideoWidget::paintSpectrum(QPainter &p) const
{
    if (width() <= 0 || height() <= 0)
        return;

    p.save();
    p.setRenderHint(QPainter::Antialiasing, true);

    const QString mode = AudioSpectrum::normalizeMode(m_player->visualizer());
    if (!m_specColors.valid) {
        m_specColors.base = theme().accent();
        QColor t = theme().omarchyColor("magenta");
        if (!t.isValid() || t == m_specColors.base)
            t = theme().omarchyColor("cyan");
        if (!t.isValid() || t == m_specColors.base)
            t = m_specColors.base.lighter(125);
        m_specColors.top = t;
        m_specColors.mid = mixColor(m_specColors.base, m_specColors.top, 0.45);
        m_specColors.peak = theme().pal().text;
        m_specColors.peak.setAlpha(225);
        m_specColors.valid = true;
    }
    const QColor &base = m_specColors.base;
    const QColor &top = m_specColors.top;
    const QColor &mid = m_specColors.mid;
    const QColor &peakColor = m_specColors.peak;

    const qreal marginX = 8.0;
    const qreal usableW = qMax(1.0, width() - 2.0 * marginX);
    const qreal bottom = height();

    if (mode == QLatin1String("wave")) {
        const QVector<float> &wave = m_spectrum->waveform();
        const int n = int(wave.size());
        if (n >= 2) {
            const qreal amp = qMin(height() * 0.16, 120.0);
            const qreal centerY = bottom - amp - 18.0;
            const qreal stepX = usableW / (n - 1);
            QPainterPath strokePath;
            for (int i = 0; i < n; ++i) {
                const qreal x = marginX + i * stepX;
                const qreal y = centerY - qBound(-1.0, qreal(wave[i]), 1.0) * amp;
                if (i == 0) {
                    strokePath.moveTo(x, y);
                } else {
                    const qreal px = marginX + (i - 1) * stepX;
                    const qreal py = centerY - qBound(-1.0, qreal(wave[i - 1]), 1.0) * amp;
                    const qreal cx = 0.5 * (px + x);
                    strokePath.quadTo(px, py, cx, 0.5 * (py + y));
                }
            }
            const qreal lastX = marginX + (n - 1) * stepX;
            const qreal lastY = centerY - qBound(-1.0, qreal(wave.last()), 1.0) * amp;
            strokePath.lineTo(lastX, lastY);

            QPainterPath fillPath = strokePath;
            fillPath.lineTo(lastX, bottom);
            fillPath.lineTo(marginX, bottom);
            fillPath.closeSubpath();

            QLinearGradient fillGrad(0.0, centerY - amp, 0.0, bottom);
            QColor fTop = top;
            fTop.setAlpha(105);
            QColor fMid = base;
            fMid.setAlpha(55);
            QColor fBot = base;
            fBot.setAlpha(8);
            fillGrad.setColorAt(0.0, fTop);
            fillGrad.setColorAt(0.55, fMid);
            fillGrad.setColorAt(1.0, fBot);
            p.fillPath(fillPath, fillGrad);

            QLinearGradient lineGrad(marginX, 0.0, marginX + usableW, 0.0);
            lineGrad.setColorAt(0.0, base);
            lineGrad.setColorAt(0.5, mid);
            lineGrad.setColorAt(1.0, top);
            QPen glowPen(QBrush(lineGrad), 5.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
            p.setOpacity(0.28);
            p.strokePath(strokePath, glowPen);
            p.setOpacity(1.0);
            QPen mainPen(QBrush(lineGrad), 2.4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
            p.strokePath(strokePath, mainPen);
        }
        p.restore();
        return;
    }

    const QVector<float> &bars = m_spectrum->bars();
    const QVector<float> &peaks = m_spectrum->peaks();
    const int n = int(bars.size());
    if (n <= 0) {
        p.restore();
        return;
    }

    const qreal slotW = usableW / n;
    const qreal gap = qBound(2.0, slotW * 0.24, 6.0);
    const qreal barW = qMax(2.0, slotW - gap);
    const qreal radius = qMin(barW * 0.42, 4.0);

    if (mode == QLatin1String("mirror")) {
        const qreal halfMax = qMin(height() * 0.18, 140.0);
        const qreal midY = bottom - halfMax - 12.0;
        QLinearGradient grad(0.0, midY - halfMax, 0.0, midY + halfMax);
        QColor edge = top;
        edge.setAlpha(245);
        QColor center = base;
        center.setAlpha(215);
        grad.setColorAt(0.0, edge);
        grad.setColorAt(0.5, center);
        grad.setColorAt(1.0, edge);
        QPainterPath barsPath, peaksPath;
        for (int i = 0; i < n; ++i) {
            const qreal x = marginX + i * slotW + gap * 0.5;
            const qreal hh = qBound(0.0, qreal(bars[i]), 1.0) * halfMax;
            if (hh > 1.0) {
                const qreal r = qMin(radius, hh);
                barsPath.addRoundedRect(QRectF(x, midY - hh, barW, hh * 2.0), r, r);
            }
            const qreal pk = qBound(0.0, qreal(peaks[i]), 1.0) * halfMax;
            if (pk > 2.5) {
                peaksPath.addRoundedRect(QRectF(x, midY - pk - 5.0, barW, 2.5), 1.25, 1.25);
                peaksPath.addRoundedRect(QRectF(x, midY + pk + 2.5, barW, 2.5), 1.25, 1.25);
            }
        }
        p.setPen(Qt::NoPen);
        if (!barsPath.isEmpty())
            p.fillPath(barsPath, grad);
        if (!peaksPath.isEmpty())
            p.fillPath(peaksPath, peakColor);
        p.restore();
        return;
    }

    // Default: "spectrum" bars rising flush off the bottom playback bar.
    const qreal maxH = qMin(height() * 0.42, 340.0);
    QColor baseGrad = base;
    baseGrad.setAlpha(225);
    QColor midGrad = mid;
    midGrad.setAlpha(245);
    QColor topGrad = top;
    topGrad.setAlpha(255);

    QLinearGradient grad(0.0, bottom, 0.0, bottom - maxH);
    grad.setColorAt(0.0, baseGrad);
    grad.setColorAt(0.55, midGrad);
    grad.setColorAt(1.0, topGrad);

    QPainterPath barsPath, peaksPath;
    for (int i = 0; i < n; ++i) {
        const qreal x = marginX + i * slotW + gap * 0.5;
        const qreal h = qBound(0.0, qreal(bars[i]), 1.0) * maxH;
        if (h > 1.0) {
            const qreal y = bottom - h;
            const qreal r = qMin(radius, h * 0.5);
            barsPath.moveTo(x, bottom);
            barsPath.lineTo(x, y + r);
            barsPath.quadTo(x, y, x + r, y);
            barsPath.lineTo(x + barW - r, y);
            barsPath.quadTo(x + barW, y, x + barW, y + r);
            barsPath.lineTo(x + barW, bottom);
            barsPath.closeSubpath();
        }
        const qreal pk = qBound(0.0, qreal(peaks[i]), 1.0) * maxH;
        if (pk > 2.5) {
            const qreal capH = 3.0;
            const qreal capY = bottom - pk - capH - 2.0;
            peaksPath.addRoundedRect(QRectF(x, capY, barW, capH), 1.5, 1.5);
        }
    }
    p.setPen(Qt::NoPen);
    if (!barsPath.isEmpty())
        p.fillPath(barsPath, grad);
    if (!peaksPath.isEmpty())
        p.fillPath(peaksPath, peakColor);
    p.restore();
}

// ---------------------------------------------------------------------------
// The record

bool VideoWidget::stepVinyl(qint64 nowNs)
{
    if (m_player->hasVideo() && !m_player->visualizerActive()) { // a video: no sleeve to slide out of
        m_vinylOut = 0.0;
        m_vinylAngle = 0.0;
        m_vinylStepNs = 0;
        return false;
    }
    const bool enabled = m_vinylPrefOn;
    const bool spinning = enabled && m_player->isPlaying();
    // Paused keeps the record out but still: disabling or stopping puts it away.
    const qreal target = enabled && (spinning || m_player->state() == Player::Paused) ? 1.0 : 0.0;
    if (!spinning && qFuzzyCompare(m_vinylOut + 1.0, target + 1.0)) {
        m_vinylStepNs = 0;
        return false;
    }
    const qreal dt = m_vinylStepNs > 0 ? qBound(0.0, double(nowNs - m_vinylStepNs) * 1e-9, 0.2) : 0.0;
    m_vinylStepNs = nowNs;
    if (spinning && m_vinylOut > 0.99)
        m_vinylAngle = std::fmod(m_vinylAngle + 200.0 * dt, 360.0); // 33⅓ rpm
    const qreal slide = dt * 3.2; // out (or back in) in about a third of a second
    if (m_vinylOut < target)
        m_vinylOut = qMin(target, m_vinylOut + slide);
    else if (m_vinylOut > target)
        m_vinylOut = qMax(target, m_vinylOut - slide);
    if (m_vinylOut <= 0.0 && !spinning)
        m_vinylAngle = 0.0; // the next record starts from its beginning
    const bool active = spinning || !qFuzzyCompare(m_vinylOut + 1.0, target + 1.0);
    if (!active)
        m_vinylStepNs = 0;
    return active;
}

void VideoWidget::ensureVinylCache(int radiusLogical, qreal dpr) const
{
    const bool dark = theme().isDark();
    if (!m_vinylCache.isNull() && m_vinylCacheRadius == radiusLogical && qFuzzyCompare(m_vinylCacheDpr, dpr) &&
        m_vinylCacheDark == dark)
        return;
    m_vinylCacheRadius = radiusLogical;
    m_vinylCacheDpr = dpr;
    m_vinylCacheDark = dark;

    const int dim = (radiusLogical + 2) * 2;
    QPixmap pm(qRound(dim * dpr), qRound(dim * dpr));
    pm.setDevicePixelRatio(dpr);
    pm.fill(Qt::transparent);

    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    p.translate(dim / 2.0, dim / 2.0);
    const qreal r = radiusLogical;

    QRadialGradient body(0, 0, r);
    body.setColorAt(0.0, QColor(40, 40, 43));
    body.setColorAt(0.72, QColor(24, 24, 26));
    body.setColorAt(1.0, QColor(12, 12, 13));
    p.setBrush(body);
    p.setPen(QPen(QColor(255, 255, 255, 24), 1));
    p.drawEllipse(QPointF(0, 0), r, r);

    // Grooves.
    p.setBrush(Qt::NoBrush);
    for (int i = 1; i <= 16; ++i) {
        const qreal rr = r * (0.42 + 0.56 * i / 16.0);
        p.setPen(QPen(QColor(255, 255, 255, 8 + (i % 3) * 5), 1));
        p.drawEllipse(QPointF(0, 0), rr, rr);
    }

    // A sheen that turns with the record; grooves alone are symmetric.
    QConicalGradient sheen(0, 0, 30);
    sheen.setColorAt(0.00, QColor(255, 255, 255, 34));
    sheen.setColorAt(0.13, QColor(255, 255, 255, 0));
    sheen.setColorAt(0.50, QColor(255, 255, 255, 26));
    sheen.setColorAt(0.63, QColor(255, 255, 255, 0));
    sheen.setColorAt(1.00, QColor(255, 255, 255, 34));
    p.setPen(Qt::NoPen);
    p.setBrush(sheen);
    p.drawEllipse(QPointF(0, 0), r - 2, r - 2);

    // The label is the cover, so the turn reads as a turn.
    const qreal label = r * 0.36;
    QPainterPath labelClip;
    labelClip.addEllipse(QPointF(0, 0), label, label);
    p.save();
    p.setClipPath(labelClip);
    if (!m_art.isNull()) {
        const QSizeF scaled = QSizeF(m_art.size()).scaled(label * 2, label * 2, Qt::KeepAspectRatioByExpanding);
        p.drawPixmap(QRectF(-scaled.width() / 2, -scaled.height() / 2, scaled.width(), scaled.height()),
                     m_art, QRectF(m_art.rect()));
    } else {
        p.fillRect(QRectF(-label, -label, label * 2, label * 2), theme().tone(QColor(0x2a, 0x2a, 0x2c)));
    }
    p.restore();
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(QColor(0, 0, 0, 90), 1));
    p.drawEllipse(QPointF(0, 0), label, label);
    // Spindle hole.
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(10, 10, 10));
    p.drawEllipse(QPointF(0, 0), r * 0.045, r * 0.045);

    m_vinylCache = pm;
}

void VideoWidget::paintVinyl(QPainter &p, const QRectF &art) const
{
    const int r = qMax(8, qRound(art.width() * 0.47));
    ensureVinylCache(r, devicePixelRatioF());
    const QPointF inside(art.center().x(), art.center().y());
    const QPointF out(art.right(), art.center().y()); // half of it clear of the sleeve
    const QPointF centre = inside + (out - inside) * m_vinylOut;
    const qreal half = m_vinylCache.deviceIndependentSize().width() / 2.0;

    p.save();
    p.translate(centre);
    p.rotate(m_vinylAngle);
    p.drawPixmap(QPointF(-half, -half), m_vinylCache);
    p.restore();
}

VideoWidget::Link VideoWidget::linkAt(const QPoint &pos) const
{
    if (m_visRect.contains(pos))
        return VisualizerToggle;
    if (m_vinylRect.contains(pos))
        return VinylToggle;
    if (m_titleRect.contains(pos))
        return TitleLink;
    if (m_artistRect.contains(pos))
        return ArtistLink;
    if (m_albumRect.contains(pos))
        return AlbumLink;
    return NoLink;
}

QImage VideoWidget::snapshot() const
{
    QImage img = m_player->snapshot();
    if (img.isNull())
        return img;
    const QRect src = sourceRect(img.size()).toAlignedRect();
    if (src != img.rect())
        img = img.copy(src);
    if (m_rotation) // as shown: rotated, then flipped
        img = img.transformed(QTransform().rotate(90 * m_rotation));
    if (m_flipH || m_flipV) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
        img = img.flipped((m_flipH ? Qt::Horizontal : Qt::Orientations()) | (m_flipV ? Qt::Vertical : Qt::Orientations()));
#else
        // QImage::flipped() arrived in Qt 6.9; older Qt (Debian stable, Ubuntu LTS)
        // only has mirrored().
        img = img.mirrored(m_flipH, m_flipV);
#endif
    }
    return img;
}

void VideoWidget::mousePressEvent(QMouseEvent *e)
{
    m_pressPos = e->pos();
    if (e->button() == Qt::RightButton) {
        if (linkAt(e->pos()) == VisualizerToggle) {
            showVisualizerMenu(e->globalPosition().toPoint());
            return;
        }
        emit contextMenuRequested(e->globalPosition().toPoint());
    }
}

void VideoWidget::mouseReleaseEvent(QMouseEvent *e)
{
    if (e->button() != Qt::LeftButton || (e->pos() - m_pressPos).manhattanLength() >= 6)
        return;
    // A link or music toggle under the pointer acts directly instead of toggling controls.
    switch (linkAt(e->pos())) {
    case VisualizerToggle:
        toggleVisualizer();
        return;
    case VinylToggle:
        prefs().set("music/spinningRecord", !prefs().flag("music/spinningRecord"));
        return;
    case TitleLink:
    case AlbumLink:
        emit albumClicked();
        return;
    case ArtistLink:
        emit artistClicked();
        return;
    case NoLink:
        break;
    }
    emit clicked(e->pos());
}

void VideoWidget::mouseDoubleClickEvent(QMouseEvent *e)
{
    if (e->button() == Qt::LeftButton && linkAt(e->pos()) == NoLink)
        emit doubleClicked();
}

void VideoWidget::mouseMoveEvent(QMouseEvent *e)
{
    const Link link = linkAt(e->pos());
    if (link != m_hoverLink) {
        m_hoverLink = link;
        if (link == NoLink) {
            unsetCursor();
            setToolTip({});
        } else {
            setCursor(Qt::PointingHandCursor);
            if (link == VisualizerToggle)
                setToolTip(tr("Toggle audio visualizer (right-click to choose style)"));
            else if (link == VinylToggle)
                setToolTip(tr("Toggle spinning record animation"));
            else
                setToolTip({});
        }
        update(); // the hover state / underline follows the pointer
    }
    emit mouseMoved(e->pos());
}

void VideoWidget::wheelEvent(QWheelEvent *e)
{
    const QPoint d = e->angleDelta();
    if (qAbs(d.x()) > qAbs(d.y()))
        emit wheelScrolledSideways(-d.x());
    else
        emit wheelScrolled(d.y());
    e->accept();
}
