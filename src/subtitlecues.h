#pragma once

#include "subtitleparse.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QSet>
#include <atomic>
#include <memory>

// When each line of a subtitle track is on screen, for native subtitle
// rendering and the subtitle timeline. Subtitle files (.srt, .vtt, .ass/.ssa)
// are read directly; text tracks inside a video are decoded in-process via
// libavformat/libavcodec and cached on disk.
class SubtitleCues : public QObject {
    Q_OBJECT
public:
    using Cue = SubtitleCue;
    enum State { Unknown, Loading, Ready, Failed };

    static SubtitleCues &instance();

    // Keys: a subtitle file's path, or embeddedKey() for a track inside a video.
    static QString embeddedKey(const QString &video, int index); // index among the video's subtitle streams
    State state(const QString &key);  // starts loading when Unknown
    void invalidate(const QString &key);
    const QList<Cue> &cues(const QString &key) const
    {
        static const QList<Cue> empty;
        const auto it = m_cues.constFind(key);
        return it != m_cues.constEnd() ? *it : empty;
    }
    QString failure(const QString &key) const { return m_failures.value(key); }

    static QList<Cue> parse(const QByteArray &data); // SRT, WebVTT or SSA/ASS
    // Extracts text subtitle cues from the index-th subtitle stream of video via libav.
    static QList<Cue> extractEmbeddedCues(const QString &video, int index,
                                          const std::atomic<bool> *cancel = nullptr);
    // A plain SRT copy of a Ready track (no fonts, colours or positions),
    // written to the cache; empty if the track isn't ready.
    QString plainFile(const QString &key);

signals:
    void ready(const QString &key); // loaded or failed

private:
    SubtitleCues();
    void loadFile(const QString &key);
    void extract(const QString &key);
    QString cacheFile(const QString &video, int index) const;

    struct FileStamp {
        qint64 mtime = 0;
        qint64 size = -1;
        bool operator==(const FileStamp &o) const { return mtime == o.mtime && size == o.size; }
        bool operator!=(const FileStamp &o) const { return !(*this == o); }
    };
    void insertCues(const QString &key, const QList<Cue> &cues);

    QHash<QString, QList<Cue>> m_cues;
    QStringList m_cueOrder;
    QHash<QString, FileStamp> m_fileStamps;
    QHash<QString, QString> m_failures;
    QSet<QString> m_loading;
    QHash<QString, std::shared_ptr<std::atomic<bool>>> m_jobCancels;
    std::atomic<bool> m_cancel{false};
};
