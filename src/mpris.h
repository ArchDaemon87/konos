#pragma once

#include <QDBusAbstractAdaptor>
#include <QDBusObjectPath>
#include <QObject>
#include <QStringList>
#include <QVariantMap>
#include <functional>

class Player;

// MPRIS2 (org.mpris.MediaPlayer2): what desktops, media keys and media widgets
// talk to. Konos had no such interface, so the desktop sent play/pause to
// whichever other player was registered and the media panel never listed Konos.
//
// The service is org.mpris.MediaPlayer2.konos at /org/mpris/MediaPlayer2, with
// the usual two interfaces: the root one (identity, raise, quit) and the player
// one (status, metadata, transport). Queue-level actions are passed up as
// signals because only MainWindow knows the queue.
class MprisServer : public QObject {
    Q_OBJECT
public:
    using BoolFn = std::function<bool()>;

    MprisServer(Player *player, BoolFn nextEnabled, BoolFn previousEnabled, QObject *parent = nullptr);
    ~MprisServer() override;

    bool isRegistered() const { return m_registered; }

    // Read by the adaptors.
    Player *player() const { return m_player; }
    QString playbackStatus() const;
    QVariantMap metadata() const;
    qlonglong position() const; // microseconds
    bool canGoNext() const;
    bool canGoPrevious() const;
    bool canPlay() const;
    bool canSeek() const;
    QString loopStatus() const;
    bool shuffle() const;
    double volume() const;
    double rate() const;

    // Called by the adaptors.
    void setLoopStatus(const QString &status);
    void setShuffle(bool on);
    void setVolume(double volume);
    void setRate(double rate);
    void seekBy(qlonglong offsetUs);
    void seekTo(qlonglong positionUs);
    void next();
    void previous();
    void play();
    void pause();
    void playPause();
    void stop();
    void openUri(const QString &uri);
    void raiseWindow();
    void quit();

signals:
    void nextRequested();
    void previousRequested();
    void raiseRequested();
    void quitRequested();
    void openUriRequested(const QString &uri);
    // Re-emitted as the Player interface's Seeked signal after a seek.
    void seeked(qint64 positionUs);

private:
    void publish(const char *interface, const QVariantMap &changed);
    QString trackId() const;

    Player *m_player = nullptr;
    BoolFn m_canGoNext;
    BoolFn m_canGoPrevious;
    bool m_registered = false;
    QString m_serviceName;
    QString m_trackId;
    quint64 m_trackNumber = 0;
};

// org.mpris.MediaPlayer2: who this is, and Raise/Quit.
class MprisRootAdaptor : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.mpris.MediaPlayer2")
    Q_PROPERTY(bool CanQuit READ canQuit)
    Q_PROPERTY(bool CanRaise READ canRaise)
    Q_PROPERTY(bool HasTrackList READ hasTrackList)
    Q_PROPERTY(QString Identity READ identity)
    Q_PROPERTY(QString DesktopEntry READ desktopEntry)
    Q_PROPERTY(QStringList SupportedUriSchemes READ supportedUriSchemes)
    Q_PROPERTY(QStringList SupportedMimeTypes READ supportedMimeTypes)
public:
    explicit MprisRootAdaptor(MprisServer *server);

    bool canQuit() const { return true; }
    bool canRaise() const { return true; }
    bool hasTrackList() const { return false; }
    QString identity() const;
    QString desktopEntry() const;
    QStringList supportedUriSchemes() const;
    QStringList supportedMimeTypes() const;

public slots:
    void Raise();
    void Quit();

private:
    MprisServer *m_server;
};

// org.mpris.MediaPlayer2.Player: status, metadata, transport.
class MprisPlayerAdaptor : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.mpris.MediaPlayer2.Player")
    Q_PROPERTY(QString PlaybackStatus READ playbackStatus)
    Q_PROPERTY(QString LoopStatus READ loopStatus WRITE setLoopStatus)
    Q_PROPERTY(double Rate READ rate WRITE setRate)
    Q_PROPERTY(bool Shuffle READ shuffle WRITE setShuffle)
    Q_PROPERTY(QVariantMap Metadata READ metadata)
    Q_PROPERTY(double Volume READ volume WRITE setVolume)
    Q_PROPERTY(qlonglong Position READ position)
    Q_PROPERTY(double MinimumRate READ minimumRate)
    Q_PROPERTY(double MaximumRate READ maximumRate)
    Q_PROPERTY(bool CanGoNext READ canGoNext)
    Q_PROPERTY(bool CanGoPrevious READ canGoPrevious)
    Q_PROPERTY(bool CanPlay READ canPlay)
    Q_PROPERTY(bool CanPause READ canPause)
    Q_PROPERTY(bool CanSeek READ canSeek)
    Q_PROPERTY(bool CanControl READ canControl)
public:
    explicit MprisPlayerAdaptor(MprisServer *server);

    QString playbackStatus() const;
    QString loopStatus() const;
    void setLoopStatus(const QString &status);
    double rate() const { return m_server->rate(); }
    void setRate(double rate) { m_server->setRate(rate); }
    bool shuffle() const { return m_server->shuffle(); }
    void setShuffle(bool on) { m_server->setShuffle(on); }
    QVariantMap metadata() const { return m_server->metadata(); }
    double volume() const { return m_server->volume(); }
    void setVolume(double volume) { m_server->setVolume(volume); }
    qlonglong position() const { return m_server->position(); }
    double minimumRate() const { return 0.25; }
    double maximumRate() const { return 4.0; }
    bool canGoNext() const { return m_server->canGoNext(); }
    bool canGoPrevious() const { return m_server->canGoPrevious(); }
    bool canPlay() const { return m_server->canPlay(); }
    bool canPause() const { return m_server->canPlay(); }
    bool canSeek() const { return m_server->canSeek(); }
    bool canControl() const { return true; }

    // Emits the interface's Seeked signal; the server calls this after a seek.
    void seeked(qint64 positionUs);

public slots:
    void Next();
    void Previous();
    void Pause();
    void PlayPause();
    void Stop();
    void Play();
    void Seek(qlonglong offset);
    void SetPosition(const QDBusObjectPath &trackId, qlonglong position);
    void OpenUri(const QString &uri);

signals:
    void Seeked(qlonglong position);

private:
    MprisServer *m_server;
};
