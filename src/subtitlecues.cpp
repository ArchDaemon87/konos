#include "datafile.h"
#include "subtitlecues.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>

SubtitleCues &SubtitleCues::instance()
{
    static SubtitleCues s;
    return s;
}

QString SubtitleCues::embeddedKey(const QString &video, int index)
{
    return QString("embedded:%1:%2").arg(index).arg(video);
}

SubtitleCues::State SubtitleCues::state(const QString &key)
{
    if (m_cues.contains(key))
        return Ready;
    if (m_failures.contains(key))
        return Failed;
    if (m_loading.contains(key))
        return Loading;
    if (key.startsWith("embedded:"))
        extract(key);
    else
        loadFile(key);
    return m_cues.contains(key) ? Ready : m_failures.contains(key) ? Failed : Loading;
}

// ---------------------------------------------------------------------------

QList<SubtitleCues::Cue> SubtitleCues::parse(const QByteArray &data)
{
    return parseSubtitleCues(data);
}

// ---------------------------------------------------------------------------

void SubtitleCues::loadFile(const QString &key)
{
    QFile f(key);
    if (!f.open(QIODevice::ReadOnly) || f.size() > 20 * 1024 * 1024) {
        m_failures.insert(key, tr("Couldn't read the subtitle file."));
        return;
    }
    const QList<Cue> cues = parse(f.readAll());
    if (cues.isEmpty())
        m_failures.insert(key, tr("No timed lines found in this subtitle file."));
    else
        m_cues.insert(key, cues);
}

QString SubtitleCues::plainFile(const QString &key)
{
    if (!m_cues.contains(key))
        return {};
    const QString base = key.startsWith("embedded:") ? QFileInfo(key.section(':', 2)).completeBaseName()
                                                     : QFileInfo(key).completeBaseName();
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/subtitles/plain/" +
                        QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Md5).toHex();
    const QString path = dir + "/" + base + ".plain.srt";
    if (QFile::exists(path))
        return path;
    auto stamp = [](qint64 ms) {
        return QString("%1:%2:%3,%4")
            .arg(ms / 3600000, 2, 10, QChar('0'))
            .arg(ms / 60000 % 60, 2, 10, QChar('0'))
            .arg(ms / 1000 % 60, 2, 10, QChar('0'))
            .arg(ms % 1000, 3, 10, QChar('0'));
    };
    QString out;
    int n = 0;
    for (const Cue &c : m_cues.value(key))
        out += QString("%1\n%2 --> %3\n%4\n\n").arg(++n).arg(stamp(c.start), stamp(c.end), c.text);
    return DataFile::write(path, out.toUtf8()) ? path : QString();
}

QString SubtitleCues::cacheFile(const QString &video, int index) const
{
    const QFileInfo fi(video);
    const QByteArray id = video.toUtf8() + QByteArray::number(fi.lastModified().toSecsSinceEpoch()) +
                          QByteArray::number(fi.size()) + "#" + QByteArray::number(index);
    return QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + "/subtitles/" +
           QCryptographicHash::hash(id, QCryptographicHash::Md5).toHex() + ".srt";
}

void SubtitleCues::extract(const QString &key)
{
    const int index = key.section(':', 1, 1).toInt();
    const QString video = key.section(':', 2);
    const QString cached = cacheFile(video, index);
    if (QFile f(cached); f.open(QIODevice::ReadOnly)) {
        const QList<Cue> cues = parse(f.readAll());
        if (!cues.isEmpty()) {
            m_cues.insert(key, cues);
            return;
        }
    }
    const QString ffmpeg = QStandardPaths::findExecutable("ffmpeg");
    if (ffmpeg.isEmpty() || !QFileInfo(video).isFile()) {
        m_failures.insert(key, ffmpeg.isEmpty() ? tr("Install ffmpeg to see the timing of subtitles inside videos.")
                                                : tr("Timing is only available for files on this computer."));
        return;
    }
    m_loading.insert(key);
    auto *proc = new QProcess(this);
    proc->setProgram(ffmpeg);
    proc->setArguments({"-nostdin", "-v", "error", "-i", video, "-map", QString("0:s:%1").arg(index), "-f", "srt",
                        "-"});
    connect(proc, &QProcess::finished, this, [this, proc, key, cached] {
        m_loading.remove(key);
        const QByteArray out = proc->readAllStandardOutput();
        const QList<Cue> cues = proc->exitStatus() == QProcess::NormalExit ? parse(out) : QList<Cue>();
        if (cues.isEmpty()) {
            m_failures.insert(key, tr("No timing available for this track (it may be picture-based)."));
        } else {
            m_cues.insert(key, cues);
            QDir().mkpath(QFileInfo(cached).absolutePath());
            DataFile::write(cached, out);
        }
        proc->deleteLater();
        emit ready(key);
    });
    proc->start();
}
