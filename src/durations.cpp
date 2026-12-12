#include "datafile.h"
#include "player.h"
#include "durations.h"
#include "library.h"
#include "musicindex.h"
#include "taglibopen.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStandardPaths>
#include <QThreadPool>
#include <taglib/audioproperties.h>
#include <taglib/fileref.h>
#include <vlc/vlc.h>

namespace {
QString storeFile()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/durations.json";
}

void onParsed(const libvlc_event_t *event, void *opaque)
{
    if (event->u.media_parsed_changed.new_status == 0)
        return;
    auto *media = static_cast<libvlc_media_t *>(event->p_obj);
    libvlc_media_retain(media);
    QMetaObject::invokeMethod(static_cast<Durations *>(opaque), "onParsedQueued", Qt::QueuedConnection,
                              Q_ARG(void *, media));
}
} // namespace

Durations &Durations::instance()
{
    static Durations *d = new Durations; // never destroyed, like the music index
    return *d;
}

Durations::Durations()
{
    const QJsonObject o = DataFile::readJson(storeFile());
    for (auto it = o.begin(); it != o.end(); ++it) {
        const QString k = it.key();
        const qsizetype sep = k.lastIndexOf('\n');
        const QString path = sep > 0 ? k.left(sep) : k;
        const qint64 mtime = sep > 0 ? k.mid(sep + 1).toLongLong() : 0;
        const qint64 ms = qint64(it.value().toDouble());
        // Keep the newest mtime entry per path (automatically prunes stale duplicates).
        const auto cur = m_byPath.constFind(path);
        if (cur == m_byPath.cend() || mtime >= cur->mtime)
            m_byPath.insert(path, {mtime, ms});
    }
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(2000);
    connect(&m_saveTimer, &QTimer::timeout, this, &Durations::save);
    if (QCoreApplication::instance()) {
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, [this] {
            if (m_saveTimer.isActive()) {
                m_saveTimer.stop();
                save();
            }
        });
    }
}

QString Durations::key(const QString &location) const
{
    const QFileInfo fi(location);
    return location + '\n' + QString::number(fi.lastModified().toSecsSinceEpoch());
}

qint64 Durations::duration(const QString &location)
{
    if (const MusicIndex::Track *t = musicIndex().track(location); t && t->duration > 0)
        return t->duration;
    if (location.isEmpty() || Library::isUrl(location))
        return 0; // streams have no fixed length
    if (const auto it = m_byPath.constFind(location); it != m_byPath.cend())
        return it->ms;
    if (!QFileInfo(location).isFile())
        return 0;
    if (!m_queued.contains(location)) {
        m_queued.insert(location);
        m_queue.enqueue(location);
        pump();
    }
    return -1;
}

void Durations::pump()
{
    while (m_parsing.size() < 2 && !m_queue.isEmpty()) {
        const QString path = m_queue.dequeue();
        if (Library::isAudioFile(path)) {
            QThreadPool::globalInstance()->start([this, path] {
                TagLib::FileRef ref = openTagLibFile(path, true);
                const qint64 ms = (!ref.isNull() && ref.audioProperties())
                                      ? qint64(ref.audioProperties()->lengthInMilliseconds())
                                      : -1;
                const qint64 mtime = QFileInfo(path).lastModified().toSecsSinceEpoch();
                QMetaObject::invokeMethod(this, [this, path, ms, mtime] {
                    m_queued.remove(path);
                    if (ms >= 0) {
                        m_byPath.insert(path, {mtime, ms});
                        m_saveTimer.start();
                    }
                    emit ready(path);
                    pump();
                }, Qt::QueuedConnection);
            });
            continue;
        }
        if (!m_vlc) {
            m_vlc = Player::parserInstance();
            if (!m_vlc) {
                m_queue.clear();
                return;
            }
        }
        libvlc_media_t *media = libvlc_media_new_path(m_vlc, QFile::encodeName(path).constData());
        if (!media) {
            m_queued.remove(path);
            continue;
        }
        m_parsing.insert(media, path);
        libvlc_event_attach(libvlc_media_event_manager(media), libvlc_MediaParsedChanged, onParsed, this);
        if (libvlc_media_parse_with_options(media, libvlc_media_parse_local, 8000) != 0) {
            libvlc_event_detach(libvlc_media_event_manager(media), libvlc_MediaParsedChanged, onParsed, this);
            m_parsing.remove(media);
            m_queued.remove(path);
            libvlc_media_release(media);
        }
    }
}

void Durations::onParsedQueued(void *p)
{
    auto *media = static_cast<libvlc_media_t *>(p);
    const auto it = m_parsing.find(media);
    if (it == m_parsing.end()) {
        libvlc_media_release(media); // release the retain from onParsed
        return; // already handled
    }
    const QString path = it.value();
    m_parsing.erase(it);
    libvlc_event_detach(libvlc_media_event_manager(media), libvlc_MediaParsedChanged, onParsed, this);
    const qint64 ms = libvlc_media_get_duration(media);
    libvlc_media_release(media); // table ref
    libvlc_media_release(media); // retain from onParsed
    m_queued.remove(path);
    if (ms >= 0) {
        const qint64 mtime = QFileInfo(path).lastModified().toSecsSinceEpoch();
        m_byPath.insert(path, {mtime, ms});
        m_saveTimer.start();
    }
    emit ready(path);
    pump();
}

void Durations::save()
{
    QJsonObject o;
    for (auto it = m_byPath.constBegin(); it != m_byPath.constEnd(); ++it)
        o.insert(it.key() + '\n' + QString::number(it.value().mtime), double(it.value().ms));
    DataFile::write(storeFile(), QJsonDocument(o).toJson(QJsonDocument::Compact));
}
