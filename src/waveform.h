#pragma once

#include <QCache>
#include <QObject>
#include <QQueue>
#include <QSet>
#include <QVector>
#include <atomic>
#include <memory>

// Loudness outline of an audio (or video) file for the seek bar and the
// subtitle timeline. Decodes the audio stream directly with libavformat and
// libavcodec on a background worker thread and caches the result on disk.
class Waveform : public QObject {
    Q_OBJECT
public:
    static Waveform &instance();
    static bool supports(const QString &location); // local audio and video files

    // Peaks (0..1, kBins of them) if known; otherwise empty, and ready() follows.
    QVector<float> peaks(const QString &path);
    // The same at kDetailRate peaks per second (for the subtitle timeline);
    // empty until peaks() has finished for this path.
    QVector<float> detail(const QString &path);

    // Synchronous 10 ms loudness peak extraction via libavcodec (exposed for tests).
    static QVector<float> decodeBuckets(const QString &path, const std::atomic<bool> *cancel = nullptr);

    static constexpr int kBins = 1000;
    static constexpr int kDetailRate = 20;

signals:
    void ready(const QString &path);

private:
    Waveform();
    QString cacheFile(const QString &path, const char *suffix = ".bin") const;
    void start();
    void finish(const QString &path, QVector<float> peaksOut, QVector<float> detailOut);

    bool m_running = false;
    std::atomic<bool> m_cancel{false};
    std::shared_ptr<std::atomic<bool>> m_jobCancel;
    quint64 m_jobGen = 0;
    QString m_current;
    QQueue<QString> m_queue;
    QCache<QString, QVector<float>> m_memory;
    QSet<QString> m_detailMigrated;
    QString m_detailPath; // the one detailed outline kept in memory
    QVector<float> m_detail;
    QString m_cacheDir;
};
