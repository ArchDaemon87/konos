#include "mpris.h"

#include "player.h"
#include "prefs.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QUrl>

#include <utility>

namespace {

const char *kObjectPath = "/org/mpris/MediaPlayer2";
const char *kService = "org.mpris.MediaPlayer2.konos";
const char *kPlayerInterface = "org.mpris.MediaPlayer2.Player";

// A location as a URL for xesam:url: a bare path becomes file://…, a stream
// keeps the scheme it was opened with.
QString asUrl(const QString &location)
{
    const QString trimmed = location.trimmed();
    if (trimmed.contains(QStringLiteral("://")))
        return trimmed;
    return QUrl::fromLocalFile(trimmed).toString();
}

} // namespace

MprisServer::MprisServer(Player *player, BoolFn nextEnabled, BoolFn previousEnabled, QObject *parent)
    : QObject(parent), m_player(player), m_canGoNext(std::move(nextEnabled)),
      m_canGoPrevious(std::move(previousEnabled))
{
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return; // no session bus: nothing to talk to

    new MprisRootAdaptor(this);
    auto *playerAdaptor = new MprisPlayerAdaptor(this);
    connect(this, &MprisServer::seeked, playerAdaptor, &MprisPlayerAdaptor::seeked);

    if (!bus.registerObject(QString::fromLatin1(kObjectPath), this, QDBusConnection::ExportAdaptors)) {
        qWarning("mpris: could not export %s; media keys won't reach Konos", kObjectPath);
        return;
    }
    m_serviceName = QString::fromLatin1(kService);
    m_registered = bus.registerService(m_serviceName);
    if (!m_registered) {
        m_serviceName = QStringLiteral("%1.instance%2").arg(QLatin1String(kService)).arg(QCoreApplication::applicationPid());
        m_registered = bus.registerService(m_serviceName);
    }
    if (!m_registered) {
        qWarning("mpris: could not own %s (another player has the name)", kService);
        bus.unregisterObject(QString::fromLatin1(kObjectPath));
        return;
    }

    connect(m_player, &Player::stateChanged, this, [this] {
        QVariantMap changed;
        changed["PlaybackStatus"] = playbackStatus();
        changed["CanPlay"] = canPlay();
        changed["CanPause"] = canPlay();
        changed["CanSeek"] = canSeek();
        changed["CanGoNext"] = canGoNext();
        changed["CanGoPrevious"] = canGoPrevious();
        publish(kPlayerInterface, changed);
    });
    connect(m_player, &Player::mediaChanged, this, [this] {
        // A new track gets a new id; the metadata itself may arrive after this.
        m_trackId = QStringLiteral("/org/konos/track/%1").arg(++m_trackNumber);
        QVariantMap changed;
        changed["Metadata"] = metadata();
        changed["CanPlay"] = canPlay();
        changed["CanPause"] = canPlay();
        changed["CanSeek"] = canSeek();
        changed["CanGoNext"] = canGoNext();
        changed["CanGoPrevious"] = canGoPrevious();
        changed["PlaybackStatus"] = playbackStatus();
        publish(kPlayerInterface, changed);
    });
    connect(m_player, &Player::metaChanged, this,
            [this] { publish(kPlayerInterface, {{"Metadata", metadata()}}); });
    connect(m_player, &Player::lengthChanged, this, [this] {
        publish(kPlayerInterface, {{"Metadata", metadata()}, {"CanSeek", canSeek()}});
    });
    connect(m_player, &Player::seeked, this, [this](qint64 ms) { emit seeked(qMax<qint64>(0, ms) * 1000); });
    connect(m_player, &Player::volumeChanged, this,
            [this] { publish(kPlayerInterface, {{"Volume", volume()}}); });
    connect(m_player, &Player::mutedChanged, this,
            [this] { publish(kPlayerInterface, {{"Volume", volume()}}); });
    connect(m_player, &Player::rateChanged, this, [this] { publish(kPlayerInterface, {{"Rate", rate()}}); });
    connect(&prefs(), &Prefs::changed, this, [this](const QString &key) {
        if (key == QLatin1String("playback/repeat"))
            publish(kPlayerInterface, {{"LoopStatus", loopStatus()}, {"CanGoNext", canGoNext()}});
        else if (key == QLatin1String("playback/shuffle"))
            publish(kPlayerInterface, {{"Shuffle", shuffle()}, {"CanGoNext", canGoNext()}});
    });
}

MprisServer::~MprisServer()
{
    if (!m_registered)
        return;
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;
    bus.unregisterObject(QString::fromLatin1(kObjectPath));
    if (!m_serviceName.isEmpty())
        bus.unregisterService(m_serviceName);
}

void MprisServer::notifyQueueChanged()
{
    publish(kPlayerInterface, {{"CanGoNext", canGoNext()}, {"CanGoPrevious", canGoPrevious()}});
}

void MprisServer::publish(const char *interface, const QVariantMap &changed)
{
    if (!m_registered || changed.isEmpty())
        return;
    QDBusMessage msg = QDBusMessage::createSignal(QString::fromLatin1(kObjectPath),
                                                  QStringLiteral("org.freedesktop.DBus.Properties"),
                                                  QStringLiteral("PropertiesChanged"));
    msg << QString::fromLatin1(interface) << changed << QStringList();
    QDBusConnection::sessionBus().send(msg);
}

QString MprisServer::trackId() const
{
    // Before anything is open there is no track at all (an empty Metadata map).
    return m_trackId.isEmpty() ? QStringLiteral("/org/konos/track/0") : m_trackId;
}

qlonglong MprisServer::lengthUs() const
{
    return (m_player && m_player->length() > 0) ? m_player->length() * 1000 : 0;
}

QString MprisServer::playbackStatus() const
{
    if (!m_player)
        return QStringLiteral("Stopped");
    switch (m_player->state()) {
    case Player::Playing:
    case Player::Buffering:
    case Player::Opening:
        return QStringLiteral("Playing");
    case Player::Paused:
        return QStringLiteral("Paused");
    default:
        // Idle, Stopped, Ended, Error: the spec's "Stopped".
        return QStringLiteral("Stopped");
    }
}

QVariantMap MprisServer::metadata() const
{
    QVariantMap m;
    if (!m_player || !m_player->hasMedia())
        return m; // no track: MPRIS wants an empty map
    m[QStringLiteral("mpris:trackid")] = QVariant::fromValue(QDBusObjectPath(trackId()));
    const qint64 lengthMicros = lengthUs();
    if (lengthMicros > 0)
        m[QStringLiteral("mpris:length")] = lengthMicros;
    const QString title = m_player->title();
    if (!title.isEmpty())
        m[QStringLiteral("xesam:title")] = title;
    const QString artist = m_player->artist();
    if (!artist.isEmpty())
        m[QStringLiteral("xesam:artist")] = QStringList{artist};
    const QString album = m_player->album();
    if (!album.isEmpty())
        m[QStringLiteral("xesam:album")] = album;
    const QString art = m_player->artworkPath();
    if (!art.isEmpty())
        m[QStringLiteral("mpris:artUrl")] = QUrl::fromLocalFile(art).toString();
    m[QStringLiteral("xesam:url")] = asUrl(m_player->location());
    return m;
}

qlonglong MprisServer::position() const
{
    return m_player ? qMax<qint64>(0, m_player->time()) * 1000 : 0;
}

bool MprisServer::canGoNext() const
{
    return m_canGoNext && m_canGoNext();
}

bool MprisServer::canGoPrevious() const
{
    return m_canGoPrevious && m_canGoPrevious();
}

bool MprisServer::canPlay() const
{
    return m_player && m_player->hasMedia();
}

bool MprisServer::canSeek() const
{
    return m_player && m_player->hasMedia() && m_player->isSeekable();
}

QString MprisServer::loopStatus() const
{
    switch (prefs().integer(QStringLiteral("playback/repeat"))) {
    case 1:
        return QStringLiteral("Track");
    case 2:
        return QStringLiteral("Playlist");
    default:
        return QStringLiteral("None");
    }
}

void MprisServer::setLoopStatus(const QString &status)
{
    const int repeat = status == QLatin1String("Track") ? 1 : status == QLatin1String("Playlist") ? 2 : 0;
    prefs().set(QStringLiteral("playback/repeat"), repeat);
}

bool MprisServer::shuffle() const
{
    return prefs().flag(QStringLiteral("playback/shuffle"));
}

void MprisServer::setShuffle(bool on)
{
    prefs().set(QStringLiteral("playback/shuffle"), on);
}

double MprisServer::volume() const
{
    if (!m_player || m_player->isMuted())
        return 0.0;
    return m_player->volume() / 100.0;
}

void MprisServer::setVolume(double volume)
{
    if (!m_player)
        return;
    // MPRIS says 0.0-1.0; Konos goes to 1.25 like VLC.
    m_player->setVolume(int(qRound(qBound(0.0, volume, 1.25) * 100)));
}

double MprisServer::rate() const
{
    return m_player ? m_player->rate() : 1.0;
}

void MprisServer::setRate(double rate)
{
    if (!m_player)
        return;
    // Per MPRIS2, setting Rate to 0.0 behaves like Pause.
    if (rate <= 0.0) {
        m_player->pause();
        return;
    }
    m_player->setRate(float(rate));
}

void MprisServer::seekBy(qlonglong offsetUs)
{
    if (m_player && canSeek())
        m_player->seekRelative(offsetUs / 1000);
}

void MprisServer::seekTo(qlonglong positionUs)
{
    if (m_player && canSeek())
        m_player->seek(positionUs / 1000);
}

void MprisServer::next()
{
    emit nextRequested();
}

void MprisServer::previous()
{
    emit previousRequested();
}

void MprisServer::play()
{
    if (m_player)
        m_player->play();
}

void MprisServer::pause()
{
    if (m_player)
        m_player->pause();
}

void MprisServer::playPause()
{
    if (m_player)
        m_player->togglePause();
}

void MprisServer::stop()
{
    if (m_player)
        m_player->stop();
}

void MprisServer::openUri(const QString &uri)
{
    emit openUriRequested(uri);
}

void MprisServer::raiseWindow()
{
    emit raiseRequested();
}

void MprisServer::quit()
{
    emit quitRequested();
}

// ---------------------------------------------------------------------------
// org.mpris.MediaPlayer2

MprisRootAdaptor::MprisRootAdaptor(MprisServer *server) : QDBusAbstractAdaptor(server), m_server(server)
{
    setAutoRelaySignals(true);
}

QString MprisRootAdaptor::identity() const
{
    return QStringLiteral("Konos");
}

QString MprisRootAdaptor::desktopEntry() const
{
    // The desktop file is konos.desktop, so the compositor can tie the window
    // and the icon to this player.
    return QStringLiteral("konos");
}

QStringList MprisRootAdaptor::supportedUriSchemes() const
{
    return {QStringLiteral("file"), QStringLiteral("http"),  QStringLiteral("https"),
            QStringLiteral("ftp"),  QStringLiteral("rtsp"),  QStringLiteral("rtmp"),
            QStringLiteral("sftp"), QStringLiteral("smb"),   QStringLiteral("mms"),
            QStringLiteral("dvd"),  QStringLiteral("vcd"),   QStringLiteral("bluray")};
}

QStringList MprisRootAdaptor::supportedMimeTypes() const
{
    return {};
}

void MprisRootAdaptor::Raise()
{
    m_server->raiseWindow();
}

void MprisRootAdaptor::Quit()
{
    m_server->quit();
}

// ---------------------------------------------------------------------------
// org.mpris.MediaPlayer2.Player

MprisPlayerAdaptor::MprisPlayerAdaptor(MprisServer *server) : QDBusAbstractAdaptor(server), m_server(server)
{
    setAutoRelaySignals(true);
}

QString MprisPlayerAdaptor::playbackStatus() const
{
    return m_server->playbackStatus();
}

QString MprisPlayerAdaptor::loopStatus() const
{
    return m_server->loopStatus();
}

void MprisPlayerAdaptor::setLoopStatus(const QString &status)
{
    m_server->setLoopStatus(status);
}

void MprisPlayerAdaptor::seeked(qint64 positionUs)
{
    emit Seeked(positionUs);
}

void MprisPlayerAdaptor::Next()
{
    m_server->next();
}

void MprisPlayerAdaptor::Previous()
{
    m_server->previous();
}

void MprisPlayerAdaptor::Pause()
{
    m_server->pause();
}

void MprisPlayerAdaptor::PlayPause()
{
    m_server->playPause();
}

void MprisPlayerAdaptor::Stop()
{
    m_server->stop();
}

void MprisPlayerAdaptor::Play()
{
    m_server->play();
}

void MprisPlayerAdaptor::Seek(qlonglong offset)
{
    m_server->seekBy(offset);
}

void MprisPlayerAdaptor::SetPosition(const QDBusObjectPath &trackId, qlonglong position)
{
    // Only the track that is actually playing can be positioned, and MPRIS2
    // ignores out-of-range positions (< 0 or > mpris:length).
    if (!m_server->canPlay() || m_server->trackId() != trackId.path())
        return;
    const qlonglong len = m_server->lengthUs();
    if (position < 0 || (len > 0 && position > len))
        return;
    m_server->seekTo(position);
}

void MprisPlayerAdaptor::OpenUri(const QString &uri)
{
    m_server->openUri(uri);
}
