#include "mediadialogs.h"
#include "durations.h"
#include "filedialogs.h"
#include "library.h"
#include "player.h"
#include "theme.h"
#include "version.h"
#include "vlcvars.h"
#include "widgets.h"

#include <QApplication>
#include <QClipboard>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHeaderView>
#include <QTreeWidget>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QNetworkInterface>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QStandardPaths>
#include <QUrl>
#include <QVBoxLayout>
#include <memory>
#include <vlc/vlc.h>

using Dialog::button;
using Dialog::caption;
using FileDialogs::mediaFilter;

namespace {


Dropdown *dropdown(int width = 330)
{
    auto *d = new Dropdown;
    d->setFixedWidth(width);
    return d;
}

QWidget *box(QVBoxLayout *&lay)
{
    auto *w = new QWidget;
    lay = new QVBoxLayout(w);
    lay->setContentsMargins(0, 0, 0, 0);
    lay->setSpacing(10);
    return w;
}

QProgressBar *progressBar()
{
    auto *bar = new QProgressBar;
    bar->setRange(0, 1000);
    bar->setTextVisible(false);
    bar->setFixedHeight(6);
    bar->setStyleSheet(QString("QProgressBar { background: %1; border: none; border-radius: 3px; }"
                               "QProgressBar::chunk { background: %2; border-radius: 3px; }")
                           .arg(theme().pal().input.name(), theme().accent().name()));
    return bar;
}


} // namespace

// ---------------------------------------------------------------------------
// SoutJob (event-driven HTTP stream job on the shared libVLC instance)

SoutJob::SoutJob(QObject *parent) : QObject(parent)
{
    if (QCoreApplication::instance())
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &SoutJob::stop);
}

SoutJob::~SoutJob()
{
    release();
}

void SoutJob::onEvent(const libvlc_event_t *event, void *opaque)
{
    auto *self = static_cast<SoutJob *>(opaque);
    const quint64 gen = self->m_gen.load(std::memory_order_acquire);
    const int type = event->type;
    QMetaObject::invokeMethod(self, [self, gen, type] {
        if (gen != self->m_gen.load(std::memory_order_acquire) || !self->m_mp)
            return;
        if (type == libvlc_MediaPlayerEndReached || type == libvlc_MediaPlayerEncounteredError) {
            const bool ok = type == libvlc_MediaPlayerEndReached;
            self->release();
            emit self->finished(ok, ok ? QString() : tr("Couldn't stream this item."));
        }
    }, Qt::QueuedConnection);
}

bool SoutJob::start(libvlc_instance_t *vlc, const QString &location, const QString &sout, const QStringList &options)
{
    release();
    if (!vlc)
        return false;
    const QUrl url(location);
    const bool isUrl = url.isValid() && url.scheme().size() > 1;
    if ((!isUrl || url.isLocalFile()) && !QFileInfo::exists(isUrl ? url.toLocalFile() : location))
        return false; // VLC would "finish" a missing file without complaint
    libvlc_media_t *media =
        isUrl && !url.isLocalFile() ? libvlc_media_new_location(vlc, location.toUtf8().constData())
                                    : libvlc_media_new_path(vlc, (isUrl ? url.toLocalFile() : location).toUtf8().constData());
    if (!media)
        return false;
    libvlc_media_add_option(media, (":sout=" + sout).toUtf8().constData());
    libvlc_media_add_option(media, ":sout-keep");
    for (const QString &o : options)
        libvlc_media_add_option(media, o.toUtf8().constData());
    m_mp = libvlc_media_player_new_from_media(media);
    libvlc_media_release(media);
    if (!m_mp)
        return false;
    m_gen.fetch_add(1, std::memory_order_acq_rel);
    libvlc_event_manager_t *em = libvlc_media_player_event_manager(m_mp);
    libvlc_event_attach(em, libvlc_MediaPlayerEndReached, onEvent, this);
    libvlc_event_attach(em, libvlc_MediaPlayerEncounteredError, onEvent, this);
    m_location = location;
    if (libvlc_media_player_play(m_mp) != 0) {
        release();
        return false;
    }
    return true;
}

void SoutJob::stop()
{
    release();
}

void SoutJob::release()
{
    m_gen.fetch_add(1, std::memory_order_acq_rel);
    m_location.clear();
    if (m_mp) {
        libvlc_event_manager_t *em = libvlc_media_player_event_manager(m_mp);
        libvlc_event_detach(em, libvlc_MediaPlayerEndReached, onEvent, this);
        libvlc_event_detach(em, libvlc_MediaPlayerEncounteredError, onEvent, this);
        libvlc_media_player_stop(m_mp);
        libvlc_media_player_release(m_mp);
        m_mp = nullptr;
    }
}

// ---------------------------------------------------------------------------
// CaptureDeviceOverlay

QList<CaptureDeviceOverlay::Device> CaptureDeviceOverlay::cameras()
{
    QList<Device> out;
    const QDir sys("/sys/class/video4linux");
    for (const QString &node : sys.entryList({"video*"}, QDir::Dirs | QDir::System | QDir::NoDotAndDotDot, QDir::Name)) {
        // Each camera has several nodes; index 0 is the one with the picture.
        QFile index(sys.filePath(node + "/index"));
        if (index.open(QIODevice::ReadOnly) && index.readAll().trimmed() != "0")
            continue;
        QFile name(sys.filePath(node + "/name"));
        QString label = name.open(QIODevice::ReadOnly) ? QString::fromUtf8(name.readAll()).trimmed() : node;
        out.append({"/dev/" + node, label.isEmpty() ? node : label});
    }
    return out;
}

static QList<CaptureDeviceOverlay::Device> parseSoundInputs(const QByteArray &json)
{
    QList<CaptureDeviceOverlay::Device> out;
    for (const QJsonValue &v : QJsonDocument::fromJson(json).array()) {
        const QJsonObject o = v.toObject();
        const QString name = o.value("name").toString();
        if (name.isEmpty())
            continue;
        QString label = o.value("description").toString();
        if (name.endsWith(".monitor"))
            label = CaptureDeviceOverlay::tr("What's playing on %1").arg(label.remove("Monitor of ").trimmed());
        out.append({name, label.isEmpty() ? name : label});
    }
    return out;
}

CaptureDeviceOverlay::CaptureDeviceOverlay(QWidget *window, PlayFn play)
    : PanelOverlay(tr("Open Capture Device"), {620, 360}, window), m_playFn(std::move(play))
{
    m_kind = new SegmentedControl({tr("Camera"), tr("Sound Input")});
    m_kind->setFixedWidth(300);
    body()->addWidget(m_kind, 0, Qt::AlignLeft);

    QVBoxLayout *lay;
    m_cameraBox = box(lay);
    m_camera = dropdown();
    for (const Device &d : cameras())
        m_camera->addItem(d.name, d.id);
    lay->addWidget(settingRow(tr("Camera"), m_camera));
    m_cameraSound = dropdown();
    m_cameraSound->addItem(tr("No sound"), QString());
    lay->addWidget(settingRow(tr("Sound from"), m_cameraSound));
    body()->addWidget(m_cameraBox);

    m_soundBox = box(lay);
    m_sound = dropdown();
    m_sound->addItem(tr("Default input"), QString());
    lay->addWidget(settingRow(tr("Input"), m_sound));
    body()->addWidget(m_soundBox);

    // Populate PulseAudio / PipeWire sources asynchronously so opening the dialog never blocks.
    m_pactl = new QProcess(this);
    connect(m_pactl, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        if (m_pactl && code == 0 && status == QProcess::NormalExit) {
            for (const Device &d : parseSoundInputs(m_pactl->readAllStandardOutput())) {
                m_cameraSound->addItem(d.name, d.id);
                m_sound->addItem(d.name, d.id);
            }
        }
        if (m_pactl) {
            m_pactl->deleteLater();
            m_pactl = nullptr;
        }
    });
    connect(m_pactl, &QProcess::errorOccurred, m_pactl, &QObject::deleteLater);
    m_pactl->start("pactl", {"-f", "json", "list", "sources"});

    m_status = caption(QString());
    body()->addWidget(m_status);
    body()->addStretch();
    auto *foot = new QHBoxLayout;
    foot->addStretch();
    auto *cancel = button(tr("Cancel"));
    m_play = button(tr("Play"), true);
    foot->addWidget(cancel);
    foot->addWidget(m_play);
    body()->addLayout(foot);

    connect(m_kind, &SegmentedControl::currentChanged, this, &CaptureDeviceOverlay::updateKind);
    connect(cancel, &QPushButton::clicked, this, &PanelOverlay::close);
    connect(m_play, &QPushButton::clicked, this, &CaptureDeviceOverlay::go);
    m_kind->setCurrentIndex(m_camera->count() == 0 ? 1 : 0);
    updateKind();
}

CaptureDeviceOverlay::~CaptureDeviceOverlay()
{
    if (m_pactl) {
        m_pactl->disconnect();
        if (m_pactl->state() != QProcess::NotRunning) {
            m_pactl->kill();
            m_pactl->waitForFinished(300);
        }
    }
}

void CaptureDeviceOverlay::updateKind()
{
    const int k = m_kind->currentIndex();
    m_cameraBox->setVisible(k == 0);
    m_soundBox->setVisible(k == 1);
    bool ok = true;
    QString status;
    if (k == 0 && m_camera->count() == 0) {
        ok = false;
        status = tr("No camera found. Plug one in, then open this again.");
    } else if (k == 1) {
        status = tr("Plays the sound coming in. Press R while it plays to record it.");
    }
    m_status->setText(status);
    m_play->setEnabled(ok);
}

void CaptureDeviceOverlay::go()
{
    QString mrl;
    QStringList options;
    if (m_kind->currentIndex() == 0) {
        mrl = "v4l2://" + m_camera->currentData().toString();
        if (const QString sound = m_cameraSound->currentData().toString(); !sound.isEmpty())
            options << ":input-slave=pulse://" + sound;
    } else {
        mrl = "pulse://" + m_sound->currentData().toString();
    }
    m_playFn(mrl, options);
    close();
}

// ---------------------------------------------------------------------------
// ConvertJob (async FFmpeg with automatic VA-API GPU encoding + CPU fallback)

ConvertJob::ConvertJob(QObject *parent) : QObject(parent) {}

ConvertJob::~ConvertJob()
{
    stop();
}

bool ConvertJob::start(const QStringList &primaryArgs, const QStringList &fallbackArgs, qint64 durationMs)
{
    stop();
    if (QStandardPaths::findExecutable("ffmpeg").isEmpty())
        return false;
    m_fallbackArgs = fallbackArgs;
    m_durationMs = durationMs;
    m_stopping = false;
    launch(primaryArgs, !fallbackArgs.isEmpty());
    return m_proc != nullptr;
}

void ConvertJob::launch(const QStringList &args, bool canFallback)
{
    cleanup();
    m_outBuf.clear();
    m_errBuf.clear();
    auto *proc = new QProcess(this);
    m_proc = proc;
    connect(proc, &QProcess::readyReadStandardOutput, this, [this, proc] {
        if (proc != m_proc)
            return;
        m_outBuf.append(proc->readAllStandardOutput());
        while (true) {
            const qsizetype nl = m_outBuf.indexOf('\n');
            if (nl < 0)
                break;
            const QByteArray line = m_outBuf.left(nl).trimmed();
            m_outBuf.remove(0, nl + 1);
            if (line.startsWith("out_time_us=") && m_durationMs > 0) {
                bool ok = false;
                const qint64 us = line.mid(12).toLongLong(&ok);
                if (ok && us >= 0)
                    emit progress(qBound(0.0, double(us) / (double(m_durationMs) * 1000.0), 0.99));
            }
        }
    });
    connect(proc, &QProcess::readyReadStandardError, this, [this, proc] {
        // Always drain stderr so FFmpeg can never deadlock on a full OS pipe;
        // retain only the trailing 4 KB where fatal errors are printed.
        const QByteArray chunk = proc->readAllStandardError();
        if (proc != m_proc || chunk.isEmpty())
            return;
        m_errBuf.append(chunk);
        if (m_errBuf.size() > 4096)
            m_errBuf = m_errBuf.right(4096);
    });
    connect(proc, &QProcess::errorOccurred, this, [this, proc](QProcess::ProcessError err) {
        if (proc != m_proc || m_stopping)
            return;
        if (err == QProcess::FailedToStart) {
            cleanup();
            emit finished(false, tr("Couldn't start FFmpeg."));
        }
    });
    connect(proc, &QProcess::finished, this, [this, proc, canFallback](int code, QProcess::ExitStatus status) {
        if (proc != m_proc)
            return;
        const bool ok = code == 0 && status == QProcess::NormalExit;
        if (m_stopping) {
            cleanup();
            return;
        }
        if (!ok && canFallback && !m_fallbackArgs.isEmpty()) {
            const QStringList retry = m_fallbackArgs;
            m_fallbackArgs.clear();
            launch(retry, false);
            return;
        }
        const QString errLine = QString::fromUtf8(m_errBuf).trimmed().section('\n', -1);
        cleanup();
        emit finished(ok, ok ? QString() : (errLine.isEmpty() ? tr("Couldn't convert this item.") : errLine));
    });
    proc->start(QStringLiteral("ffmpeg"), args);
}

void ConvertJob::stop()
{
    m_stopping = true;
    m_fallbackArgs.clear();
    cleanup();
}

void ConvertJob::cleanup()
{
    if (!m_proc)
        return;
    QProcess *p = m_proc;
    m_proc = nullptr;
    p->disconnect(this);
    if (p->state() != QProcess::NotRunning) {
        p->kill();
        p->waitForFinished(500);
    }
    p->deleteLater();
}

// ---------------------------------------------------------------------------
// ConvertOverlay

QList<ConvertOverlay::Profile> ConvertOverlay::profiles()
{
    return {
        {tr("Video — H.264 + AAC (MP4)"), "mp4", "libx264", "h264_vaapi", "aac", "192k", true},
        {tr("Video — H.265 + AAC (MP4, smaller, slower)"), "mp4", "libx265", "hevc_vaapi", "aac", "192k", true},
        {tr("Video — VP9 + Opus (WebM)"), "webm", "libvpx-vp9", QString(), "libopus", "160k", true},
        {tr("Audio — Opus"), "opus", QString(), QString(), "libopus", "160k", false},
        {tr("Audio — MP3"), "mp3", QString(), QString(), "libmp3lame", "192k", false},
        {tr("Audio — FLAC (lossless)"), "flac", QString(), QString(), "flac", QString(), false},
        {tr("Audio — WAV (uncompressed)"), "wav", QString(), QString(), "pcm_s16le", QString(), false},
    };
}

QStringList ConvertOverlay::ffmpegArgs(const Profile &p, const QString &src, const QString &dest, int maxHeight,
                                       bool useVaapi)
{
    const QUrl url(src);
    const QString input = (url.isValid() && url.isLocalFile()) ? ("file:" + url.toLocalFile())
                          : Library::isUrl(src)                ? src
                                                               : ("file:" + src);
    QStringList args = {"-nostdin", "-y", "-v", "error", "-progress", "pipe:1", "-nostats"};
    const bool vaapi = useVaapi && p.video && !p.vaapiCodec.isEmpty();
    if (vaapi)
        args << "-vaapi_device" << "/dev/dri/renderD128";
    args << "-i" << input;

    if (p.video) {
        args << "-map" << "0:v:0" << "-map" << "0:a:0?" << "-sn";
        if (vaapi) {
            QString vf = QStringLiteral("format=nv12,hwupload");
            if (maxHeight > 0)
                vf = QStringLiteral("scale=-2:'min(%1,ih)',format=nv12,hwupload").arg(maxHeight);
            args << "-vf" << vf << "-c:v" << p.vaapiCodec << "-qp" << (p.vaapiCodec == "hevc_vaapi" ? "24" : "21");
        } else {
            if (maxHeight > 0)
                args << "-vf" << QStringLiteral("scale=-2:'min(%1,ih)'").arg(maxHeight);
            args << "-c:v" << p.videoCodec;
            if (p.videoCodec == "libx264")
                args << "-preset" << "fast" << "-crf" << "21" << "-pix_fmt" << "yuv420p";
            else if (p.videoCodec == "libx265")
                args << "-preset" << "medium" << "-crf" << "24" << "-pix_fmt" << "yuv420p";
            else if (p.videoCodec == "libvpx-vp9")
                args << "-crf" << "30" << "-b:v" << "0" << "-row-mt" << "1";
        }
        if (p.ext == "mp4")
            args << "-movflags" << "+faststart";
    } else {
        args << "-vn" << "-sn";
    }

    args << "-c:a" << p.audioCodec;
    if (!p.audioBitrate.isEmpty())
        args << "-b:a" << p.audioBitrate;
    const QString output =
        (!Library::isUrl(dest) && !QDir::isAbsolutePath(dest) && dest.contains(':')) ? ("file:" + dest) : dest;
    args << output;
    return args;
}

ConvertOverlay::ConvertOverlay(const QStringList &files, QWidget *window)
    : PanelOverlay(tr("Convert / Save"), {720, 720}, window), m_job(new ConvertJob(this))
{
    auto *head = new QHBoxLayout;
    head->addWidget(caption(tr("Files to convert")), 1);
    m_add = button(tr("Add Files…"));
    m_remove = button(tr("Remove"));
    head->addWidget(m_add);
    head->addWidget(m_remove);
    body()->addLayout(head);
    m_list = new QListWidget;
    m_list->setSelectionMode(QAbstractItemView::ExtendedSelection);
    body()->addWidget(m_list, 1);

    m_profile = dropdown();
    for (const Profile &p : profiles())
        m_profile->addItem(p.name);
    body()->addWidget(settingRow(tr("Convert to"), m_profile));
    m_size = dropdown();
    m_size->addItem(tr("Keep the original size"), 0);
    for (int h : {2160, 1080, 720, 480})
        m_size->addItem(tr("At most %1p").arg(h), h);
    body()->addWidget(settingRow(tr("Picture size"), m_size));

    auto *dest = new QWidget;
    auto *dl = new QHBoxLayout(dest);
    dl->setContentsMargins(0, 0, 0, 0);
    m_folder = new QLineEdit;
    m_folder->setPlaceholderText(tr("Next to each original"));
    m_folder->setFixedSize(220, 36);
    m_browse = button(tr("Browse"));
    dl->addWidget(m_folder);
    dl->addWidget(m_browse);
    body()->addWidget(settingRow(tr("Save in"), dest));

    m_bar = progressBar();
    m_bar->hide();
    body()->addWidget(m_bar);
    m_status = caption(tr("The originals stay as they are; each converted copy gets the new format's extension."));
    body()->addWidget(m_status);

    auto *foot = new QHBoxLayout;
    foot->addStretch();
    m_cancel = button(tr("Close"));
    m_start = button(tr("Start"), true);
    foot->addWidget(m_cancel);
    foot->addWidget(m_start);
    body()->addLayout(foot);

    connect(m_add, &QPushButton::clicked, this, [this] {
        const QPointer<ConvertOverlay> self(this);
        const QStringList picked = FileDialogs::openFiles(
            this, tr("Files to convert"), QStandardPaths::writableLocation(QStandardPaths::MoviesLocation),
            mediaFilter());
        if (self)
            addFiles(picked);
    });
    connect(m_remove, &QPushButton::clicked, this, [this] { qDeleteAll(m_list->selectedItems()); });
    connect(m_browse, &QPushButton::clicked, this, [this] {
        const QPointer<ConvertOverlay> self(this);
        const QString dir = FileDialogs::existingDirectory(this, tr("Save converted files in"), m_folder->text());
        if (self && !dir.isEmpty())
            m_folder->setText(dir);
    });
    connect(m_profile, &QComboBox::currentIndexChanged, this,
            [this](int i) { m_size->setEnabled(!m_job->isRunning() && profiles().value(i).video); });
    connect(m_start, &QPushButton::clicked, this, &ConvertOverlay::start);
    connect(m_cancel, &QPushButton::clicked, this, [this] {
        if (m_job->isRunning()) {
            m_job->stop();
            if (!m_dest.isEmpty())
                QFile::remove(m_dest); // half a file is no use
            m_dest.clear();
            finish(tr("Cancelled. %1 of %2 converted.").arg(m_done).arg(m_list->count()));
        } else {
            close();
        }
    });
    connect(m_job, &ConvertJob::progress, this, [this](double pos) {
        m_bar->setValue(int((m_at + pos) / qMax(1, m_list->count()) * 1000));
    });
    connect(m_job, &ConvertJob::finished, this, [this](bool ok, const QString &error) {
        QListWidgetItem *item = m_list->item(m_at);
        if (ok) {
            ++m_done;
            if (item)
                item->setText(QFileInfo(m_dest).fileName() + "  ✓");
        } else {
            ++m_failed;
            if (!m_dest.isEmpty())
                QFile::remove(m_dest);
            if (item)
                item->setText(item->data(Qt::UserRole).toString() + "  — " + error);
        }
        m_dest.clear();
        next();
    });
    connect(&Durations::instance(), &Durations::ready, this, [this](const QString &path) {
        if (!m_job->isRunning() || m_at < 0 || m_at >= m_list->count())
            return;
        if (QListWidgetItem *item = m_list->item(m_at); item && item->data(Qt::UserRole).toString() == path) {
            const qint64 ms = Durations::instance().duration(path);
            if (ms > 0)
                m_job->setDurationMs(ms);
        }
    });
    addFiles(files);
}

ConvertOverlay::~ConvertOverlay()
{
    if (m_job && m_job->isRunning()) {
        m_job->stop();
        if (!m_dest.isEmpty())
            QFile::remove(m_dest);
    }
}

void ConvertOverlay::dismiss()
{
    if (m_job && m_job->isRunning()) {
        // Esc / backdrop click while converting cancels gracefully instead of silently destroying.
        m_cancel->click();
        return;
    }
    PanelOverlay::dismiss();
}

void ConvertOverlay::setEditingEnabled(bool on)
{
    m_add->setEnabled(on);
    m_remove->setEnabled(on);
    m_browse->setEnabled(on);
    m_profile->setEnabled(on);
    m_folder->setEnabled(on);
    m_size->setEnabled(on && profiles().value(m_profile->currentIndex()).video);
}

void ConvertOverlay::addFiles(const QStringList &files)
{
    for (const QString &f : files) {
        if (f.isEmpty())
            continue;
        auto *item = new QListWidgetItem(Library::displayName(f), m_list);
        item->setData(Qt::UserRole, f);
        item->setToolTip(f);
    }
}

QString ConvertOverlay::destinationFor(const QString &file, const Profile &p) const
{
    const QUrl url(file);
    const QString local = url.isLocalFile() ? url.toLocalFile() : file;
    const bool isLocal = QFileInfo(local).isAbsolute() && QFileInfo::exists(local);
    QString dir = m_folder->text().trimmed();
    if (dir.isEmpty())
        dir = isLocal ? QFileInfo(local).absolutePath()
                      : QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    QString base = isLocal ? QFileInfo(local).completeBaseName() : Library::displayName(file);
    base.replace('/', '-');
    QString dest = QDir(dir).filePath(base + "." + p.ext);
    for (int n = 2; QFileInfo::exists(dest) || dest == local; ++n)
        dest = QDir(dir).filePath(QString("%1 (%2).%3").arg(base).arg(n).arg(p.ext));
    return dest;
}

void ConvertOverlay::start()
{
    if (m_list->count() == 0) {
        m_status->setText(tr("Add the files to convert first."));
        return;
    }
    for (int i = 0; i < m_list->count(); ++i)
        m_list->item(i)->setText(Library::displayName(m_list->item(i)->data(Qt::UserRole).toString()));
    m_at = -1;
    m_done = m_failed = 0;
    m_start->setEnabled(false);
    setEditingEnabled(false);
    m_cancel->setText(tr("Cancel"));
    m_bar->setValue(0);
    m_bar->show();
    next();
}

void ConvertOverlay::next()
{
    ++m_at;
    if (m_at >= m_list->count()) {
        finish(m_failed ? tr("Done: %1 converted, %2 failed.").arg(m_done).arg(m_failed)
                        : (m_done == 1 ? tr("Done: 1 file converted.") : tr("Done: %1 files converted.").arg(m_done)));
        return;
    }
    QListWidgetItem *item = m_list->item(m_at);
    if (!item) {
        next();
        return;
    }
    const Profile p = profiles().value(m_profile->currentIndex());
    const QString file = item->data(Qt::UserRole).toString();
    m_dest = destinationFor(file, p);
    QDir().mkpath(QFileInfo(m_dest).path());
    m_status->setText(tr("Converting %1 of %2: %3").arg(m_at + 1).arg(m_list->count()).arg(Library::displayName(file)));
    m_list->setCurrentRow(m_at);
    const int maxHeight = m_size->currentData().toInt();
    const bool hasVaapi = !p.vaapiCodec.isEmpty() && QFileInfo::exists(QStringLiteral("/dev/dri/renderD128"));
    const QStringList primary = ffmpegArgs(p, file, m_dest, maxHeight, hasVaapi);
    const QStringList fallback = hasVaapi ? ffmpegArgs(p, file, m_dest, maxHeight, false) : QStringList();
    const qint64 knownDur = Durations::instance().duration(file);
    const qint64 durMs = qMax<qint64>(0, knownDur);
    if (!m_job->start(primary, fallback, durMs)) {
        ++m_failed;
        item->setText(Library::displayName(file) + "  — " + tr("couldn't be opened"));
        m_dest.clear();
        QMetaObject::invokeMethod(this, &ConvertOverlay::next, Qt::QueuedConnection);
    }
}

void ConvertOverlay::finish(const QString &message)
{
    m_status->setText(message);
    m_start->setEnabled(true);
    setEditingEnabled(true);
    m_cancel->setText(tr("Close"));
    m_bar->setValue(1000);
}

// ---------------------------------------------------------------------------
// StreamOverlay

SoutJob *StreamOverlay::httpJob()
{
    static SoutJob *job = new SoutJob(qApp);
    return job;
}

QStringList StreamOverlay::addresses(int port)
{
    QStringList out;
    for (const QNetworkInterface &i : QNetworkInterface::allInterfaces()) {
        if (!(i.flags() & QNetworkInterface::IsUp) || (i.flags() & QNetworkInterface::IsLoopBack))
            continue;
        for (const QNetworkAddressEntry &e : i.addressEntries())
            if (e.ip().protocol() == QAbstractSocket::IPv4Protocol && !e.ip().isLoopback())
                out << QString("http://%1:%2/stream").arg(e.ip().toString()).arg(port);
    }
    return out;
}

StreamOverlay::StreamOverlay(Player *player, const QString &current, QWidget *window, bool cast)
    : PanelOverlay(tr("Stream"), {680, 560}, window), m_player(player), m_source(current)
{
    auto *src = new QWidget;
    auto *sl = new QHBoxLayout(src);
    sl->setContentsMargins(0, 0, 0, 0);
    m_sourceLabel = new QLabel;
    m_sourceLabel->setFixedWidth(260);
    auto *choose = button(tr("Choose…"));
    sl->addWidget(m_sourceLabel);
    sl->addWidget(choose);
    body()->addWidget(settingRow(tr("What to stream"), src));

    m_method = new SegmentedControl({tr("This Network"), tr("Chromecast")});
    m_method->setFixedWidth(330);
    body()->addWidget(settingRow(tr("Send to"), m_method));

    QVBoxLayout *lay;
    m_httpBox = box(lay);
    m_port = new QLineEdit("8080");
    m_port->setFixedSize(120, 36);
    m_port->setInputMask("00000");
    lay->addWidget(settingRow(tr("Port"), m_port));
    m_quality = dropdown();
    m_quality->addItem(tr("H.264 + AAC (plays anywhere)"), true);
    m_quality->addItem(tr("Original (no re-encoding)"), false);
    lay->addWidget(settingRow(tr("Format"), m_quality));
    lay->addWidget(caption(tr("Other devices on your network open the address below, in VLC or a browser. "
                              "A firewall may need the port opened.")));
    body()->addWidget(m_httpBox);

    m_castBox = box(lay);
    m_devices = new QListWidget;
    m_devices->setMinimumHeight(140);
    m_devices->setStyleSheet(QString("QListWidget { background: %1; border-radius: 8px; padding: 6px; }")
                                 .arg(theme().pal().input.name()));
    lay->addWidget(m_devices, 1);
    lay->addWidget(caption(tr("What's playing moves to the device; the controls here keep working. "
                              "Chromecasts are found on your network automatically.")));
    body()->addWidget(m_castBox, 1);

    m_status = caption(QString());
    m_status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    body()->addWidget(m_status);
    body()->addStretch();
    auto *foot = new QHBoxLayout;
    m_copy = button(tr("Copy Address"));
    auto *copy = m_copy;
    foot->addWidget(copy);
    foot->addStretch();
    m_stop = button(tr("Stop Streaming"));
    m_go = button(tr("Start"), true);
    auto *close = button(tr("Close"));
    foot->addWidget(m_stop);
    foot->addWidget(close);
    foot->addWidget(m_go);
    body()->addLayout(foot);

    connect(choose, &QPushButton::clicked, this, [this] {
        const QPointer<StreamOverlay> self(this);
        const QString f = FileDialogs::openFile(this, tr("File to stream"),
                                                QStandardPaths::writableLocation(QStandardPaths::MoviesLocation),
                                                mediaFilter());
        if (self && !f.isEmpty()) {
            m_source = f;
            m_method->setCurrentIndex(0); // casting is for what's playing
            updateState();
        }
    });
    connect(m_method, &SegmentedControl::currentChanged, this, [this] {
        if (m_method->currentIndex() == 1)
            discover();
        updateState();
    });
    connect(copy, &QPushButton::clicked, this, [this] {
        const int activePort = httpJob()->isRunning() && httpJob()->port() > 0 ? httpJob()->port() : m_port->text().toInt();
        const QStringList a = addresses(activePort);
        if (!a.isEmpty())
            QApplication::clipboard()->setText(a.first());
    });
    connect(close, &QPushButton::clicked, this, &PanelOverlay::close);
    connect(m_stop, &QPushButton::clicked, this, [this] {
        if (m_method->currentIndex() == 1)
            m_player->setRenderer(nullptr);
        else
            httpJob()->stop();
        updateState();
    });
    connect(m_go, &QPushButton::clicked, this, [this] {
        if (m_method->currentIndex() == 0) {
            startHttp();
            return;
        }
        const int row = m_devices->currentRow();
        if (row < 0 || row >= m_items.size()) {
            m_status->setText(tr("Pick a device first."));
            return;
        }
        m_player->setRenderer(m_items[row]);
        updateState();
    });
    connect(httpJob(), &SoutJob::finished, this, [this](bool ok, const QString &error) {
        updateState();
        m_status->setText(ok ? tr("The stream reached the end.") : error);
    });
    connect(m_devices, &QListWidget::itemDoubleClicked, m_go, &QPushButton::click);
    m_method->setCurrentIndex(cast || !m_player->renderer().isEmpty() ? 1 : 0);
    if (m_method->currentIndex() == 1)
        discover();
    if (httpJob()->isRunning()) {
        m_source = httpJob()->location();
        if (httpJob()->port() > 0)
            m_port->setText(QString::number(httpJob()->port()));
    }
    updateState();
}

namespace {
void onRendererAdded(const libvlc_event_t *e, void *self)
{
    std::shared_ptr<libvlc_renderer_item_t> guard(
        libvlc_renderer_item_hold(e->u.renderer_discoverer_item_added.item), libvlc_renderer_item_release);
    QMetaObject::invokeMethod(static_cast<StreamOverlay *>(self), [self, guard] {
        auto *me = static_cast<StreamOverlay *>(self);
        libvlc_renderer_item_t *item = libvlc_renderer_item_hold(guard.get());
        me->onRendererFound(item);
    }, Qt::QueuedConnection);
}

void onRendererDeleted(const libvlc_event_t *e, void *self)
{
    libvlc_renderer_item_t *raw = e->u.renderer_discoverer_item_deleted.item;
    QMetaObject::invokeMethod(static_cast<StreamOverlay *>(self), [self, raw] {
        static_cast<StreamOverlay *>(self)->onRendererLost(raw);
    }, Qt::QueuedConnection);
}
} // namespace

StreamOverlay::~StreamOverlay()
{
    if (m_discoverer) {
        libvlc_event_manager_t *em = libvlc_renderer_discoverer_event_manager(m_discoverer);
        libvlc_event_detach(em, libvlc_RendererDiscovererItemAdded, onRendererAdded, this);
        libvlc_event_detach(em, libvlc_RendererDiscovererItemDeleted, onRendererDeleted, this);
        libvlc_renderer_discoverer_stop(m_discoverer);
        libvlc_renderer_discoverer_release(m_discoverer);
    }
    for (libvlc_renderer_item_t *i : m_items)
        libvlc_renderer_item_release(i);
}

void StreamOverlay::updateState()
{
    const bool cast = m_method->currentIndex() == 1;
    m_httpBox->setVisible(!cast);
    m_castBox->setVisible(cast);
    m_sourceLabel->setText(m_sourceLabel->fontMetrics().elidedText(
        m_source.isEmpty() ? tr("Nothing — choose a file") : Library::displayName(m_source), Qt::ElideMiddle, 250));
    const bool streaming = httpJob()->isRunning();
    if (!cast) {
        m_go->setText(streaming ? tr("Restart") : tr("Start"));
        m_go->setEnabled(!m_source.isEmpty());
        m_stop->setVisible(streaming);
        m_copy->setVisible(streaming);
        if (streaming) {
            const int activePort = httpJob()->port() > 0 ? httpJob()->port() : m_port->text().toInt();
            const QStringList a = addresses(activePort);
            m_status->setText(a.isEmpty() ? tr("Streaming, but this computer has no network address.")
                                          : tr("Streaming %1 at:\n%2").arg(Library::displayName(httpJob()->location()),
                                                                           a.join('\n')));
        } else {
            m_status->clear();
        }
        return;
    }
    const QString device = m_player->renderer();
    m_copy->hide();
    m_go->setText(tr("Cast"));
    m_go->setEnabled(m_player->hasMedia());
    m_stop->setVisible(!device.isEmpty());
    if (!device.isEmpty())
        m_status->setText(tr("Casting to %1.").arg(device));
    else if (!m_player->hasMedia())
        m_status->setText(tr("Play something first, then cast it."));
    else if (m_items.isEmpty())
        m_status->setText(tr("Looking for Chromecasts on your network…"));
    else
        m_status->clear();
}

void StreamOverlay::startHttp()
{
    if (m_source.isEmpty())
        return;
    const int port = qBound(1, m_port->text().toInt(), 65535);
    const QString out = QString(":http{mux=ts,dst=:%1/stream}").arg(port);
    const QString sout = m_quality->currentData().toBool()
                             ? // Headers at every keyframe, so a device can join mid-stream.
                             QString("#transcode{vcodec=h264,venc=x264{preset=veryfast,tune=zerolatency,keyint=50,"
                                     "options={repeat-headers=1}},vb=4000,"
                                     "acodec=mp4a,ab=192,channels=2,samplerate=48000,scodec=none}" + out)
                             : QString("#" + out.mid(1));
    if (!httpJob()->start(m_player->instance(), m_source, sout)) {
        m_status->setText(tr("Couldn't start the stream."));
        return;
    }
    httpJob()->setPort(port);
    updateState();
}

void StreamOverlay::onRendererFound(libvlc_renderer_item_t *item)
{
    m_items << item;
    m_devices->addItem(QString::fromUtf8(libvlc_renderer_item_name(item)));
    if (m_devices->currentRow() < 0)
        m_devices->setCurrentRow(0);
    updateState();
}

void StreamOverlay::onRendererLost(libvlc_renderer_item_t *raw)
{
    const int row = m_items.indexOf(raw);
    if (row < 0)
        return;
    libvlc_renderer_item_release(m_items.takeAt(row));
    delete m_devices->takeItem(row);
    updateState();
}

void StreamOverlay::discover()
{
    if (m_discoverer || !m_player->instance())
        return;
    // Discovery reports from VLC's own thread; hand each item over to ours
    // wrapped in a shared_ptr so closing the overlay mid-flight never leaks it.
    m_discoverer = libvlc_renderer_discoverer_new(m_player->instance(), "microdns_renderer");
    if (!m_discoverer) {
        m_status->setText(tr("Finding Chromecasts needs VLC's mDNS plugin (vlc-plugin-mdns)."));
        return;
    }
    libvlc_event_manager_t *em = libvlc_renderer_discoverer_event_manager(m_discoverer);
    libvlc_event_attach(em, libvlc_RendererDiscovererItemAdded, onRendererAdded, this);
    libvlc_event_attach(em, libvlc_RendererDiscovererItemDeleted, onRendererDeleted, this);
    if (libvlc_renderer_discoverer_start(m_discoverer) != 0)
        m_status->setText(tr("Finding Chromecasts needs VLC's mDNS plugin (vlc-plugin-mdns)."));
}

// ---------------------------------------------------------------------------
// AboutOverlay

namespace {
} // namespace

AboutOverlay::AboutOverlay(QWidget *window) : PanelOverlay(tr("About Konos"), {560, 470}, window)
{
    auto *head = new QHBoxLayout;
    head->setSpacing(18);
    head->addWidget(new LogoWidget(nullptr, 88));
    auto *name = new QLabel(QString("<div style='font-size:22px'>Konos Media Player</div>"
                                    "<div>%1</div>")
                                .arg(tr("Version %1").arg(QStringLiteral(KONOS_VERSION_LABEL " · " KONOS_EDITION))));
    head->addWidget(name, 1);
    body()->addLayout(head);

    auto *text = new QLabel(
        tr("<p><b>Konos is an overhaul of VLC.</b> Playback, codecs, subtitles, discs and effects come from "
           "<a href='https://www.videolan.org/vlc/'>libVLC</a> %1, the engine inside VLC, made by VideoLAN and "
           "the VLC contributors. Konos gives it a new interface.</p>"
           "<p>The design is by <a href='https://www.youtube.com/@juxtopposed'>Juxtopposed</a>, from the video "
           "<a href='https://youtu.be/ERFeOgqk324'>I Redesigned VLC After 25 Years</a>.</p>"
           "<p>Konos is in early development: it changes often and things may break.</p>"
           "<p>Konos's own code is MIT-licensed. libVLC is LGPL 2.1 or later; Qt 6 is LGPL 3. Konos is independent "
           "and not affiliated with VideoLAN or Juxtopposed. “VLC” is a trademark of VideoLAN.</p>"
           "<p><a href='" KONOS_RELEASES_URL "'>Releases and what's new</a></p>")
            .arg(QString::fromUtf8(libvlc_get_version()).section(' ', 0, 0)));
    text->setWordWrap(true);
    text->setTextFormat(Qt::RichText);
    text->setOpenExternalLinks(true);
    text->setStyleSheet(QString("a { color: %1; }").arg(theme().accent().name()));
    body()->addWidget(text);
    body()->addStretch();
    auto *foot = new QHBoxLayout;
    foot->addStretch();
    auto *ok = button(tr("Close"), true);
    foot->addWidget(ok);
    body()->addLayout(foot);
    connect(ok, &QPushButton::clicked, this, &PanelOverlay::close);
}

// ---------------------------------------------------------------------------
// PluginsOverlay

PluginsOverlay::PluginsOverlay(QWidget *window) : PanelOverlay(tr("Plugins"), {900, 760}, window)
{
    auto *intro = caption(tr("The VLC plugins Konos plays and converts with, as installed on this computer. VLC "
                             "picks the highest-scoring plugin that can handle a job. Konos can't install VLC "
                             "add-ons, skins or Lua extensions: libVLC doesn't support them."));
    body()->addWidget(intro);
    auto *bar = new QHBoxLayout;
    m_search = new QLineEdit;
    m_search->setPlaceholderText(tr("Search plugins…"));
    m_search->setProperty("role", "search");
    m_search->setFixedHeight(38);
    m_search->setClearButtonEnabled(true);
    auto *icon = new QLabel(m_search);
    icon->setAttribute(Qt::WA_TransparentForMouseEvents);
    icon->setGeometry(12, 10, 18, 18);
    icon->setPixmap(theme().pixmap("search", theme().pal().textDim, 18, 2.0));
    m_capability = dropdown(230);
    bar->addWidget(m_search, 1);
    bar->addWidget(m_capability);
    body()->addLayout(bar);

    m_table = new QTreeWidget;
    m_table->setColumnCount(3);
    m_table->setHeaderLabels({tr("Name"), tr("Capability"), tr("Score")});
    m_table->setRootIsDecorated(false);
    m_table->setUniformRowHeights(true);
    m_table->setSortingEnabled(false);
    m_table->header()->setStretchLastSection(false);
    m_table->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_table->header()->setSectionResizeMode(1, QHeaderView::Fixed);
    m_table->header()->setSectionResizeMode(2, QHeaderView::Fixed);
    m_table->setColumnWidth(1, 220);
    m_table->setColumnWidth(2, 80);
    QSet<QString> capSet;
    for (const VlcVars::Module &m : VlcVars::modules()) {
        auto *item = new QTreeWidgetItem(m_table);
        item->setText(0, m.longName.isEmpty() ? m.name : m.longName);
        item->setText(1, m.capability);
        item->setData(2, Qt::DisplayRole, m.score); // sorts as a number
        item->setTextAlignment(2, Qt::AlignRight | Qt::AlignVCenter);
        item->setToolTip(0, QString("%1 (%2)").arg(m.longName, m.object));
        capSet.insert(m.capability);
    }
    QStringList caps = capSet.values();
    caps.sort();
    m_capability->addItem(tr("All capabilities"), QString());
    for (const QString &c : caps)
        m_capability->addItem(c, c);
    m_table->setSortingEnabled(true);
    m_table->sortByColumn(1, Qt::AscendingOrder);
    body()->addWidget(m_table, 1);

    auto *foot = new QHBoxLayout;
    m_count = caption(QString());
    foot->addWidget(m_count, 1);
    auto *close = button(tr("Close"), true);
    foot->addWidget(close);
    body()->addLayout(foot);
    connect(close, &QPushButton::clicked, this, &PanelOverlay::close);
    connect(m_search, &QLineEdit::textChanged, this, &PluginsOverlay::filter);
    connect(m_capability, &QComboBox::currentIndexChanged, this, &PluginsOverlay::filter);
    filter();
    m_search->setFocus();
}

void PluginsOverlay::filter()
{
    const QString t = m_search->text().trimmed();
    const QString cap = m_capability->currentData().toString();
    int shown = 0;
    for (int i = 0; i < m_table->topLevelItemCount(); ++i) {
        QTreeWidgetItem *item = m_table->topLevelItem(i);
        const bool match = (cap.isEmpty() || item->text(1) == cap) &&
                           (t.isEmpty() || item->text(0).contains(t, Qt::CaseInsensitive) ||
                            item->text(1).contains(t, Qt::CaseInsensitive) ||
                            item->toolTip(0).contains(t, Qt::CaseInsensitive));
        item->setHidden(!match);
        shown += match;
    }
    m_count->setText(shown == m_table->topLevelItemCount() ? tr("%1 plugins").arg(shown)
                                                           : tr("%1 of %2 plugins").arg(shown).arg(m_table->topLevelItemCount()));
}

