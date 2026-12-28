#pragma once

#include <QHash>
#include <QMutex>
#include <QObject>
#include <QQueue>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <functional>

class QNetworkAccessManager;

// Pictures of artists for Music → Artists ("Artist image"). Uses an
// artist.jpg (or .png/.webp) in the artist's folder if there is one, otherwise
// looks the name up on Deezer's public catalogue, then on the other artwork
// sources that are on (ArtSources), and caches the picture.
// Nothing is looked up unless the user picks "Artist image".
class ArtistImages : public QObject {
    Q_OBJECT
public:
    static ArtistImages &instance();

    // Image file for the artist, or empty: either there's none, or it's being
    // looked up and ready() follows. trackPaths: some of the artist's songs,
    // to find their folder.
    QString image(const QString &name, const QStringList &trackPaths);

    // Choosing a picture by hand (Artists → right-click → Choose Artist Image).
    // Fetches a URL (or reads a file) and keeps it as the artist's picture,
    // ahead of artist.jpg and the automatic one.
    void choose(const QString &name, const QString &urlOrFile, std::function<void(const QString &error)> done);
    void resetChoice(const QString &name); // back to automatic
    bool hasChoice(const QString &name) const;
    QNetworkAccessManager *network();

signals:
    void ready(const QString &name, const QString &file);

private:
    ArtistImages();
    QString cacheBase(const QString &name) const;
    void store(const QString &name, const QByteArray &data, quint64 choiceGen,
               std::function<void(const QString &)> done);
    void next();
    void fallback(const QString &name, QStringList sources, bool failed = false); // after Deezer: the others in turn
    void fetch(const QString &name, const QString &url);
    void done(const QString &name, const QByteArray &data);

    QString m_cacheDir;
    QSet<QString> m_diskFiles; // filenames in m_cacheDir, avoids O(artists) stat() storms
    QHash<QString, QString> m_dirLocalArt; // folder -> artist.{jpg,png,webp} ("" = none)
    QSet<QString> m_probingLocal; // normalised(name) currently probing local folders
    QQueue<QString> m_queue;
    QSet<QString> m_queued; // keyed by normalised(name)
    QHash<QString, QString> m_known; // normalised(name) -> file ("" = none)
    QMutex m_choiceMutex;
    QHash<QString, quint64> m_choiceGen; // per-artist generation guarding choose()/resetChoice()
    bool m_busy = false;
    QTimer m_pace;
};
