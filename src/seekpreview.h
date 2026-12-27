#pragma once

#include <QCache>
#include <QImage>
#include <QObject>
#include <QSize>
#include <QTimer>
#include <QWidget>

// Thumbnails for the seek bar. A lightweight background libavformat/libavcodec
// worker seeks directly to the nearest keyframe and scales a small RGB preview
// without spinning up a hidden libVLC player.
class SeekPreviewer : public QObject {
    Q_OBJECT
public:
    explicit SeekPreviewer(QObject *parent = nullptr);
    ~SeekPreviewer() override;

    // Only local files: a second network connection or a disc reader would
    // fight with the main player.
    static bool supports(const QString &location);

    // Asks for a frame near timeMs, `width` pixels wide. `aspect` is the
    // video's display size. frameReady() follows, at once if it's cached.
    void request(const QString &location, qint64 timeMs, const QSize &aspect, int width);
    // Releases the open decoder shortly after the pointer leaves the seek bar.
    void idle();

signals:
    void frameReady(qint64 timeMs, const QImage &image);

private:
    struct Worker;
    void ensureWorker();
    static qint64 bucket(qint64 ms) { return ms / 1000 * 1000; }

    Worker *m_worker = nullptr;
    QString m_cacheFor;
    QSize m_cacheSize;
    qint64 m_wantedKey = -1;
    QCache<qint64, QImage> m_cache{12 * 1024}; // KB (~12 MB LRU, ~120+ preview frames)
    QTimer m_idle;
};

// The card above the seek bar: thumbnail (when there is one) and the time.
class SeekPreviewPopup : public QWidget {
    Q_OBJECT
public:
    explicit SeekPreviewPopup(QWidget *parent);
    // Thumbnail size (logical pixels) for a video of this display size.
    static QSize thumbSize(const QSize &aspect) { return aspect.scaled(224, 224, Qt::KeepAspectRatio); }

    // `aspect` empty: audio, show just the time.
    void showAt(const QPoint &anchor, const QString &time, const QSize &aspect);
    void setImage(const QImage &image) { m_image = image; update(); }
    void clearImage() { m_image = {}; update(); }

protected:
    void paintEvent(QPaintEvent *) override;

private:
    QString m_time;
    QSize m_aspect;
    QImage m_image;
};
