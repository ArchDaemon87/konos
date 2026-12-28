#pragma once

#include "musiceditors.h" // PanelOverlay

#include <QProcess>
#include <functional>

class Dropdown;
class Player;
class QProgressBar;
class SegmentedControl;

// Runs an asynchronous FFmpeg HTTP MPEG-TS stream server on the local network.
class SoutJob : public QObject {
    Q_OBJECT
public:
    explicit SoutJob(QObject *parent = nullptr);
    ~SoutJob() override;
    static QStringList ffmpegStreamArgs(const QString &location, int port, bool transcode);
    bool start(const QString &location, int port, bool transcode);
    void stop();
    bool isRunning() const { return m_proc != nullptr; }
    QString location() const { return m_location; }
    int port() const { return m_port; }
    void setPort(int port) { m_port = port; }

signals:
    void finished(bool ok, const QString &error);

private:
    void release();
    QProcess *m_proc = nullptr;
    QString m_location;
    int m_port = 0;
    bool m_stopping = false;
};

// Main menu → "Open Capture Device": a camera or a sound input.
class CaptureDeviceOverlay : public PanelOverlay {
    Q_OBJECT
public:
    // play(mrl, options): open it like any other item.
    using PlayFn = std::function<void(const QString &mrl, const QStringList &options)>;
    CaptureDeviceOverlay(QWidget *window, PlayFn play);
    ~CaptureDeviceOverlay() override;

    struct Device {
        QString id, name;
    };
    static QList<Device> cameras(); // /dev/videoN that capture video

private:
    void updateKind();
    void go();

    SegmentedControl *m_kind;
    QWidget *m_cameraBox, *m_soundBox;
    Dropdown *m_camera, *m_cameraSound, *m_sound;
    QLabel *m_status;
    QPushButton *m_play;
    QPointer<QProcess> m_pactl;
    PlayFn m_playFn;
};

// Asynchronous FFmpeg transcode job with automatic VA-API GPU encoding and
// transparent CPU fallback (no polling; reads -progress pipe:1).
class ConvertJob : public QObject {
    Q_OBJECT
public:
    explicit ConvertJob(QObject *parent = nullptr);
    ~ConvertJob() override;
    bool start(const QStringList &primaryArgs, const QStringList &fallbackArgs, qint64 durationMs);
    void setDurationMs(qint64 ms) { m_durationMs = ms; }
    void stop();
    bool isRunning() const { return m_proc != nullptr; }

signals:
    void progress(double position); // 0–1
    void finished(bool ok, const QString &error);

private:
    void launch(const QStringList &args, bool canFallback);
    void cleanup();
    QProcess *m_proc = nullptr;
    QStringList m_fallbackArgs;
    qint64 m_durationMs = 0;
    QByteArray m_outBuf;
    QByteArray m_errBuf;
    bool m_stopping = false;
};

// Main menu → "Convert / Save": re-encode files into another format.
class ConvertOverlay : public PanelOverlay {
    Q_OBJECT
public:
    ConvertOverlay(const QStringList &files, QWidget *window);
    ~ConvertOverlay() override;
    void dismiss() override;

    struct Profile {
        QString name, ext;
        QString videoCodec;   // e.g. "libx264", "libx265", "libvpx-vp9", or empty for audio-only
        QString vaapiCodec;   // e.g. "h264_vaapi", "hevc_vaapi", or empty
        QString audioCodec;   // e.g. "aac", "libopus", "libmp3lame", "flac", "pcm_s16le"
        QString audioBitrate; // e.g. "192k", or empty for lossless
        bool video;
    };
    static QList<Profile> profiles();
    static QStringList ffmpegArgs(const Profile &p, const QString &src, const QString &dest, int maxHeight,
                                  bool useVaapi);

private:
    void addFiles(const QStringList &files);
    void setEditingEnabled(bool on);
    void start();
    void next();
    void finish(const QString &message);
    QString destinationFor(const QString &file, const Profile &p) const;

    QListWidget *m_list;
    Dropdown *m_profile, *m_size;
    QLineEdit *m_folder;
    QProgressBar *m_bar;
    QLabel *m_status;
    QPushButton *m_add, *m_remove, *m_browse, *m_start, *m_cancel;
    ConvertJob *m_job;
    int m_at = -1, m_done = 0, m_failed = 0;
    QString m_dest;
};

// Main menu → "Stream": send what's playing (or a file) to another device
// over HTTP on this network using FFmpeg.
class StreamOverlay : public PanelOverlay {
    Q_OBJECT
public:
    StreamOverlay(Player *player, const QString &current, QWidget *window, bool cast = false);
    ~StreamOverlay() override;
    static SoutJob *httpJob(); // keeps running after the dialog closes
    static QStringList addresses(int port);

private:
    void updateState();
    void startHttp();

    QString m_source;
    QLabel *m_sourceLabel, *m_status;
    QLineEdit *m_port;
    Dropdown *m_quality;
    QPushButton *m_go, *m_stop, *m_copy;
};

// Main menu → "About Konos".
class AboutOverlay : public PanelOverlay {
    Q_OBJECT
public:
    explicit AboutOverlay(QWidget *window);
};

// Main menu → Plugins & Extensions → "Plugins": native FFmpeg decoders,
// demuxers, and audio/video filters available to Konos, searchable.
class PluginsOverlay : public PanelOverlay {
    Q_OBJECT
public:
    explicit PluginsOverlay(QWidget *window);

private:
    void filter();
    class QTreeWidget *m_table;
    QLineEdit *m_search;
    Dropdown *m_capability;
    QLabel *m_count;
};

