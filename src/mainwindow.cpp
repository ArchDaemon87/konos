#include "mainwindow.h"
#include "mediadialogs.h"
#include "shortcuts.h"
#include "datafile.h"
#include "customizeplayer.h"
#include "onboarding.h"
#include "profiles.h"
#include "mediainfocard.h"
#include "showpresets.h"
#include "subtitletimeline.h"
#include "subtitlecues.h"
#include "musiceditors.h"
#include "musicindex.h"
#include "playerpanel.h"
#include "librarydialogs.h"
#include "miniplayer.h"
#include "netfeeds.h"
#include "durations.h"
#include "chrome.h"
#include "effects.h"
#include "filedialogs.h"
#include "library.h"
#include "player.h"
#include "mpris.h"
#include "prefs.h"
#include "quicksettings.h"
#include "settingsdialog.h"
#include "subtitleoverlay.h"
#include "theme.h"
#include "videowidget.h"
#include "widgets.h"

#include <QAction>
#include <QActionGroup>
#include <QClipboard>
#include <QSaveFile>
#include <QTextStream>
#include <QUrl>
#include <QApplication>
#include <QCloseEvent>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QDragEnterEvent>
#include <QFileInfo>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QSettings>
#include <QShortcutEvent>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QVBoxLayout>
#include <QWindow>
#include <random>

static constexpr int kResizeBorder = 6;


MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent)
{
    setWindowTitle(QStringLiteral("Konos Media Player"));
    setWindowFlag(Qt::FramelessWindowHint);
    setAcceptDrops(true);
    setMinimumSize(760, 480);

    m_player = new Player(this);
    buildUi();
    createActions();
    connectPlayer();

    // Media keys and desktop media widgets (Omarchy's panel included) drive
    // players over MPRIS. Without it the desktop sent play/pause to whichever
    // other player was registered and Konos never appeared in the panel.
    m_mpris = new MprisServer(m_player,
                              [this] {
                                  if (m_queue.isEmpty())
                                      return false;
                                  return m_index + 1 < m_queue.size() ||
                                         prefs().integer("playback/repeat") == 2 ||
                                         (prefs().flag("playback/shuffle") && m_queue.size() > 1) || m_player->isDisc();
                              },
                              [this] { return !m_queue.isEmpty(); }, this);
    connect(m_mpris, &MprisServer::nextRequested, this, [this] { next(true); });
    connect(m_mpris, &MprisServer::previousRequested, this, &MainWindow::previous);
    connect(m_mpris, &MprisServer::raiseRequested, this, [this] {
        if (isMinimized())
            showNormal();
        raise();
        activateWindow();
    });
    connect(m_mpris, &MprisServer::quitRequested, this, &MainWindow::close);
    connect(m_mpris, &MprisServer::openUriRequested, this,
            [this](const QString &uri) { openLocations({uri}); });

    // The now-playing view's links: the title and the album name open the
    // album, the artist opens the artist.
    connect(m_video, &VideoWidget::albumClicked, this, [this] {
        if (!m_current.isEmpty() && m_library->showAlbumOf(m_current))
            setView(View::Library);
    });
    connect(m_video, &VideoWidget::artistClicked, this, [this] {
        if (!m_current.isEmpty() && m_library->showArtistOf(m_current))
            setView(View::Library);
    });

    m_positionTimer.setInterval(15000);
    connect(&m_positionTimer, &QTimer::timeout, this, &MainWindow::savePosition);

    m_hideTimer.setSingleShot(true);
    connect(&m_hideTimer, &QTimer::timeout, this, [this] {
        if (!(m_fullscreen || m_pip) || (m_quick && m_quick->isVisible()) || QApplication::activePopupWidget() ||
            QApplication::mouseButtons() != Qt::NoButton)
            return;
        m_nearTop = false;
        m_nearBottom = false;
        m_controls->setVisible(false);
        m_title->hide();
        m_video->setCursor(Qt::BlankCursor);
    });

    // Fullscreen / picture in picture: the bars hide soon after the pointer
    // leaves them (see overlayHover).
    m_awayTimer.setSingleShot(true);
    m_awayTimer.setInterval(350);
    connect(&m_awayTimer, &QTimer::timeout, this, [this] {
        if (!(m_fullscreen || m_pip) || (m_quick && m_quick->isVisible()) || QApplication::activePopupWidget())
            return;
        if (!m_nearTop && !m_title->underMouse())
            m_title->hide();
        if (m_fullscreen && !m_nearBottom && !m_controls->underMouse() && !m_timeline->underMouse())
            m_controls->hide();
    });

    m_sleepTimer.setSingleShot(true);
    connect(&m_sleepTimer, &QTimer::timeout, this, [this] {
        m_player->pause();
        m_sleepMinutes = 0;
        if (m_quick)
            m_quick->setSleepMinutes(0);
        showNotice(tr("Sleep timer: playback paused"));
    });

    // Engine-wide options need a fresh libVLC instance.
    m_reinitTimer.setSingleShot(true);
    m_reinitTimer.setInterval(500);
    connect(&m_reinitTimer, &QTimer::timeout, this, [this] { m_player->reinitialize(); });
    connect(&prefs(), &Prefs::changed, this, [this](const QString &key) {
        static const QStringList engineKeys = {
            "network/caching", "performance/fileCaching", "performance/skipLoop", "performance/fastSeek",
            "subs/fuzzy", "subs/language", "subs/encoding", "subs/paths", "privacy/metaNetwork", "advanced/args",
            "video/dropLate", "audio/timeStretch", "audio/replayGain", "audio/output", "network/proxy",
            "network/reconnect", "performance/threads", "performance/fastDecode"};
        if (engineKeys.contains(key))
            m_reinitTimer.start();
        if (key == "ui/libraryQueue" && m_libraryQueue != prefs().flag(key)) {
            m_libraryQueue = prefs().flag(key);
            updateLayout();
        }
        if (key == "ui/miniPlayer")
            updateLayout();
        if (key == "video/hw" && m_player->hasMedia())
            m_player->restart();
        if (key == "video/aspect")
            m_video->setAspectRatio(prefs().string(key));
        if (key == "audio/visualizer") {
            const QString mode = prefs().string(key);
            if (!mode.isEmpty())
                prefs().set("audio/visualizerMode", mode);
            m_player->setVisualizer(mode);
        }
        if (key == "playback/subTimeline" || key == "playback/metadata") {
            if (key == "playback/metadata" && prefs().flag(key))
                m_infoTimer.start(4000);
            placeVideoOverlays();
        }
    });
    m_player->setVisualizer(prefs().string("audio/visualizer"));
    ShowPresets::instance().setPlayer(m_player);
    connect(&Profiles::instance(), &Profiles::changed, this, [this] {
        // Discard cached SettingsOverlay when hidden so reopening reflects the new profile.
        if (m_settings && !m_settings->isVisible()) {
            m_settings->deleteLater();
            m_settings = nullptr;
        }
    });

    m_infoTimer.setSingleShot(true);
    connect(&m_infoTimer, &QTimer::timeout, this, &MainWindow::placeVideoOverlays);
    connect(m_video, &VideoWidget::mouseMoved, this, [this] {
        if (prefs().flag("playback/metadata")) {
            m_infoTimer.start(qMax(1500, prefs().integer("ui/autoHideMs")));
            placeVideoOverlays();
        }
    });
    // Default subtitle/audio tracks: once per item, when its tracks are known.
    m_defaultsTimer.setSingleShot(true);
    m_defaultsTimer.setInterval(600);
    connect(&m_defaultsTimer, &QTimer::timeout, this, [this] {
        if (m_defaultsFor != m_player->location()) {
            m_defaultsFor = m_player->location();
            ShowPresets::instance().applyDefaultTracks();
        }
        usePlainSubtitles();
    });
    connect(m_player, &Player::tracksChanged, this, [this] {
        if (m_player->hasMedia())
            m_defaultsTimer.start();
    });
    connect(&SubtitleCues::instance(), &SubtitleCues::ready, this, [this] { m_defaultsTimer.start(); });
    connect(m_player, &Player::mediaChanged, this, [this] {
        if (prefs().flag("playback/metadata"))
            m_infoTimer.start(4000);
        placeVideoOverlays();
    });

    connect(&theme(), &Theme::changed, this, &MainWindow::applyTheme);
    qApp->installEventFilter(this);

    QSettings s;
    if (!restoreGeometry(s.value("window/geometry").toByteArray()))
        resize(1440, 860);
    m_sidebar = prefs().flag("ui/sidePanel");
    m_panelOpen = prefs().flag("ui/rightPanel");
    m_panel->setTab(PlayerPanel::Tab(qBound(0, prefs().integer("ui/rightTab"), 2)));
    m_video->setAspectRatio(prefs().string("video/aspect"));

    if (!m_player->isValid())
        QMetaObject::invokeMethod(this, [this] { showError(m_player->lastError()); }, Qt::QueuedConnection);

    if (prefs().flag("ui/startInLibrary"))
        showLibrary(Section::Home);
    else
        showPlayer();
    if (prefs().flag("startup/restoreSession"))
        QMetaObject::invokeMethod(this, &MainWindow::restoreSession, Qt::QueuedConnection);
    // A data file that couldn't be read was kept aside (not overwritten): say so.
    if (const QStringList aside = DataFile::setAside(); !aside.isEmpty())
        QTimer::singleShot(1500, this, [this, aside] {
            showError(tr("Some of Konos's saved data couldn't be read and was set aside, so it wasn't lost:\n%1\n"
                         "Konos started fresh for that part.").arg(aside.join('\n')));
        });
    // The first time Konos runs: welcome, theme, keys. Not in scripted test runs.
    if (Onboarding::wanted() && qEnvironmentVariableIsEmpty("KONOS_SCRIPT"))
        QMetaObject::invokeMethod(this, [this] { (new Onboarding(this))->open(); }, Qt::QueuedConnection);
    else if (!QSettings().contains("onboarding/done"))
        QSettings().setValue("onboarding/done", true); // people updating from 0.6 have set things up already
}

MainWindow::~MainWindow()
{
    restoreResizeCursor();
    qApp->removeEventFilter(this);
}

void MainWindow::restoreResizeCursor()
{
    if (m_cursorOverridden) {
        QApplication::restoreOverrideCursor();
        m_cursorOverridden = false;
        m_cursorShape = Qt::ArrowCursor;
    }
}

void MainWindow::showNotice(const QString &message, const QString &action, std::function<void()> cb, int ms)
{
    const bool overlayOpen = (m_settings && m_settings->isVisible());
    Toast *target = (m_view == View::Player && !overlayOpen) ? m_toast : m_updateToast;
    if (target == m_updateToast && m_updateToast)
        m_updateToast->raise();
    target->show(message, action, std::move(cb), ms);
}

void MainWindow::applyTheme()
{
    qApp->setPalette(theme().palette());
    qApp->setStyleSheet(theme().styleSheet());
    for (QAction *a : actions()) {
        const QString icon = a->property("iconName").toString();
        if (!icon.isEmpty())
            a->setIcon(theme().icon(icon, theme().accent()));
    }
}

void MainWindow::connectPlayer()
{
    connect(m_player, &Player::stateChanged, this, [this](Player::State s) {
        const bool playing = m_player->isPlaying();
        m_actPlay->setText(playing ? tr("Pause") : tr("Play"));
        m_actPlay->setProperty("iconName", playing ? "pause" : "play");
        m_actPlay->setIcon(theme().icon(playing ? "pause" : "play", theme().accent()));
        if (playing && !Disc::isDiscLocation(m_current)) {
            if (!m_positionTimer.isActive())
                m_positionTimer.start();
        } else {
            m_positionTimer.stop();
        }
        if (s == Player::Paused || s == Player::Stopped)
            savePosition();
        updateScreensaverInhibit();
        updateLayout();
    });
    connect(m_player, &Player::endReached, this, &MainWindow::onEndReached);
    connect(m_player, &Player::mediaChanged, this, [this] {
        m_miniDismissed = false; // the mini player comes back for the next item
        updateMiniPlayer();
    });
    connect(m_player, &Player::discMenuChanged, m_actMenuEnter, &QAction::setEnabled);
    connect(m_player, &Player::errorOccurred, this, [this](const QString &msg) {
        showError(msg);
        if (m_index >= 0 && m_index + 1 < m_queue.size() && prefs().flag("playback/autoNext"))
            QTimer::singleShot(400, this, [this] { next(false); });
    });
    connect(m_player, &Player::metaChanged, this, &MainWindow::updateTitle);
    connect(m_player, &Player::metaChanged, this, [this] {
        // Remembered for the home page's "Listen Again" (title, artist, cover).
        if (!m_current.isEmpty() && !Disc::isDiscLocation(m_current) && m_player->location() == m_current)
            library().setMeta(m_current, {m_player->title(), m_player->artist(), m_player->artworkPath()});
    });
    connect(m_player, &Player::mediaChanged, this, &MainWindow::updateTitle);
    connect(m_player, &Player::videoSizeChanged, this, [this] {
        updateScreensaverInhibit();
        if (m_view == View::Player)
            updateLayout();
    });
    connect(m_player, &Player::recordingChanged, this, [this](bool on) {
        m_title->setRecording(on);
        m_actRecord->setText(on ? tr("Stop Recording") : tr("Record"));
        if (on)
            m_toast->show(tr("Recording started"));
        else if (!m_player->recordingPath().isEmpty())
            m_toast->show(tr("Recording saved to %1").arg(QFileInfo(m_player->recordingPath()).fileName()), tr("Show"),
                          [this] {
                              QDesktopServices::openUrl(
                                  QUrl::fromLocalFile(QFileInfo(m_player->recordingPath()).absolutePath()));
                          });
    });
    connect(m_player, &Player::volumeChanged, this, [this](int v) {
        if (m_view == View::Player && !m_controls->isVisible())
            m_toast->show(tr("Volume %1%").arg(v), {}, {}, 1000);
    });
}

// ---------------------------------------------------------------------------
// Views & layout

void MainWindow::showLibrary(Section section)
{
    m_library->showSection(section);
    setView(View::Library);
}

void MainWindow::showPlayer()
{
    // Music keeps the sidebar and its browse panel — navigating while it plays
    // is the point — and the panel opens on Artists, its first view. A panel you
    // closed stays closed (m_sidePanelDismissed); one you left open keeps what
    // it was showing. Video takes the window as before.
    const bool isAudio = m_player->visualizerActive() ||
                         (!m_player->hasVideo() &&
                          (m_current.isEmpty() || Library::isAudioFile(m_current) ||
                           m_current.startsWith(QLatin1String("cdda://"))));
    if (isAudio) {
        m_sidebar = true;
        if (!m_sidePanelDismissed && (!m_sidePanel || m_side->section() == Section::Home)) {
            m_sidePanel = true;
            m_side->showMusic("artists"); // no Home panel while it plays
        }
    }
    setView(View::Player);
}

void MainWindow::setView(View view)
{
    m_view = view;
    if (view == View::Player && !m_sidePanel && !m_panelOpen)
        Thumbnailer::trimScaledCache();
    if (m_fullscreen && view == View::Library)
        setFullscreen(false);
    if (m_pip && view == View::Library)
        setPip(false);
    updateLayout();
    updateTitle();
}

void MainWindow::updatePanelWidths()
{
    const bool player = m_view == View::Player;
    const bool overlay = m_fullscreen || m_pip;
    const bool chromeHidden = overlay || m_hideUi;
    const int navW = m_navHolder->isVisible() ? qMax(m_navHolder->width(), m_navHolder->sizeHint().width())
                     : m_rail->isVisible()    ? qMax(m_rail->width(), m_rail->sizeHint().width())
                                              : 0;
    const int panelW = qBound(300, (width() - navW - m_content->minimumSizeHint().width()) / 2, 392);
    if (m_side->width() != panelW)
        m_side->setFixedWidth(panelW);
    if (m_panel->width() != panelW)
        m_panel->setFixedWidth(panelW);
    if (!m_pip) {
        const bool rightOpen = (player ? m_panelOpen : m_libraryQueue) && !chromeHidden;
        const int panels = (m_side->isVisible() ? 1 : 0) + (rightOpen ? 1 : 0);
        const int least = qMax(760, navW + panels * 300 + m_content->minimumSizeHint().width());
        if (minimumWidth() != least)
            setMinimumWidth(least);
    }
}

void MainWindow::updateLayout()
{
    const bool player = m_view == View::Player;
    const bool overlay = m_fullscreen || m_pip; // bars float over the video and show on hover
    const bool chromeHidden = overlay || m_hideUi;
    if (!overlay)
        m_title->setVisible(!m_hideUi);
    m_title->setMode(m_pip    ? TitleBar::PipMode
                     : player ? (m_sidebar || m_fullscreen ? TitleBar::PlayerMode : TitleBar::MinimalMode)
                              : TitleBar::LibraryMode);
    m_title->setSidebarActive(m_sidebar);
    // Music (including with the audio visualizer on) keeps the sidebar —
    // browsing while it plays is the point — and the panel you had open stays
    // open beside it. Real video wants the room, so it keeps the icon rail.
    const bool realVideo = (m_player->hasVideo() || Library::isVideoFile(m_current) ||
                            (Disc::isDiscLocation(m_current) && !m_current.startsWith(QLatin1String("cdda://")))) &&
                           !m_player->visualizerActive();
    const bool music = player && !realVideo;
    if (player && realVideo && m_side->section() == Section::Music)
        m_side->showVideos("videos");
    m_title->setLocation(m_side->section());
    m_navHolder->setVisible(!chromeHidden && (!player || (music && m_sidebar)));
    m_rail->setVisible(player && !music && m_sidebar && !chromeHidden);
    m_side->setVisible(player && m_sidebar && m_sidePanel && !chromeHidden);
    updatePanelWidths();
    m_rail->setCurrent(m_side->section(), m_sidePanel);
    // The bar says where its clicks will take you: in the library that is the
    // library's place, beside the player it is the panel's.
    if (!player) {
        m_nav->setCurrent(m_library->section());
        m_nav->setMusicView(m_library->section() == Section::Music ? m_library->musicView() : QString());
        m_nav->setVideoView(m_library->section() == Section::Videos ? m_library->videoView() : QString());
    } else if (music) {
        m_nav->setCurrent(m_side->section(), m_sidePanel);
        m_nav->setMusicView(m_side->section() == Section::Music ? m_side->musicView() : QString());
        m_nav->setVideoView(m_side->section() == Section::Videos ? m_side->videoView() : QString());
    }
    m_content->setCurrentWidget(player ? m_videoArea : static_cast<QWidget *>(m_library));
    m_panel->setVisible((player ? m_panelOpen : m_libraryQueue) && !chromeHidden);
    m_controls->setQueueActive((player ? m_panelOpen : m_libraryQueue) && m_panel->tab() == PlayerPanel::QueueTab);

    if (m_fullscreen) {
        placeOverlayControls();
    } else if (m_pip) {
        m_controls->hide();
        placeOverlayControls();
    } else {
        const bool showControls = !m_hideUi && (player || m_player->hasMedia());
        m_controls->setVisible(showControls);
    }
    prefs().set("ui/sidePanel", m_sidebar);
    prefs().set("ui/rightPanel", m_panelOpen);
    updateMiniPlayer();
    placeVideoOverlays();
}

// While browsing the library with something playing, the video moves into
// the mini player; back in the player it returns.
void MainWindow::updateMiniPlayer()
{
    if (!m_mini)
        return;
    const bool show = m_view == View::Library && m_player->hasMedia() && prefs().flag("ui/miniPlayer") &&
                      !m_miniDismissed && !m_hideUi;
    auto *videoLay = static_cast<QVBoxLayout *>(m_videoArea->layout());
    if (show && m_video->parentWidget() != m_mini->videoHost()->parentWidget()) {
        videoLay->removeWidget(m_video);
        m_mini->videoHost()->addWidget(m_video);
        m_video->show();
    } else if (!show && m_video->parentWidget() != m_videoArea) {
        m_mini->videoHost()->removeWidget(m_video);
        videoLay->insertWidget(0, m_video);
        m_video->show();
    }
    m_mini->setVisible(show);
    if (show)
        m_mini->place();
}

// "Use the subtitles' own styling" off: VLC 3 can only show SSA/ASS tracks
// with their styling (libass), so a styled track is swapped for a plain SRT
// copy made from its text, which then takes the look from the settings.
void MainWindow::usePlainSubtitles()
{
    if (fx().data().subEmbeddedStyle || !m_player->hasMedia() || m_player->isNativeSubtitleActive())
        return;
    const int current = m_player->subtitleTrack();
    if (current < 0)
        return;
    bool styled = false;
    for (const Player::TrackInfo &t : m_player->trackInfo())
        if (t.id == current) {
            char cc[5] = {};
            memcpy(cc, &t.fourcc, 4);
            styled = qstrcmp(cc, "ssa ") == 0;
        }
    if (!styled)
        return;
    const QString done = m_player->location() + "#" + QString::number(current);
    if (m_plainDone.contains(done))
        return;
    QString key;
    int embeddedIndex = 0;
    for (const Player::SubtitleTrack &t : m_player->subtitleTrackList()) {
        if (t.id == current) {
            key = t.external ? t.file : SubtitleCues::embeddedKey(m_player->location(), embeddedIndex);
            break;
        }
        if (!t.external)
            ++embeddedIndex;
    }
    if (key.isEmpty())
        return;
    const auto state = SubtitleCues::instance().state(key);
    if (state == SubtitleCues::Loading)
        return; // ready() brings us back
    m_plainDone.insert(done);
    const QString plain = SubtitleCues::instance().plainFile(key);
    if (!plain.isEmpty())
        m_player->addSubtitleFile(plain); // and selects it
}

void MainWindow::placeVideoOverlays()
{
    const bool playing = m_view == View::Player && m_player->hasMedia() && !m_pip;
    const bool controlsShown = !m_fullscreen || m_controls->isVisible();
    const int W = m_videoArea->width(), H = m_videoArea->height();

    const bool timeline = playing && controlsShown && prefs().flag("playback/subTimeline");
    if (timeline) {
        const int w = qMin(W - 32, 1200);
        const int bottom = m_fullscreen ? H - m_controls->height() - 10 : H - 12;
        m_timeline->setGeometry((W - w) / 2, bottom - m_timeline->height(), w, m_timeline->height());
        m_timeline->raise();
    }
    m_timeline->setVisible(timeline);
    m_toast->setBottomMargin((m_fullscreen ? m_controls->height() + 20 : 28) + (timeline ? m_timeline->height() + 10 : 0));

    const bool card = playing && prefs().flag("playback/metadata") &&
                      (m_infoTimer.isActive() || m_player->state() == Player::Paused);
    if (card) {
        if (!m_infoCard->isVisible())
            m_infoCard->refresh();
        const bool titleOver = m_title->parentWidget() == m_videoArea && m_title->isVisible();
        m_infoCard->move(16, titleOver ? m_title->height() + 12 : 16);
        m_infoCard->raise();
    }
    m_infoCard->setVisible(card);
}

void MainWindow::toggleSidebar()
{
    m_sidebar = !m_sidebar;
    if (m_sidebar)
        m_sidePanel = true;
    m_sidePanelDismissed = !m_sidebar; // hiding it is a decision, not a pause
    updateLayout();
}

void MainWindow::openPlayerPanel(int tab)
{
    const auto t = PlayerPanel::Tab(tab);
    if (m_view == View::Player && m_panelOpen && m_panel->tab() == t && m_panel->isVisible()) {
        m_panelOpen = false;
        updateLayout();
        return;
    }
    m_panelOpen = true;
    m_panel->setTab(t);
    if (m_view != View::Player)
        setView(View::Player);
    else
        updateLayout();
}

void MainWindow::openSidePanel(Section section)
{
    if (section == Section::Queue) { // the queue lives in the panel on the right
        openPlayerPanel(PlayerPanel::QueueTab);
        return;
    }
    if (m_side->section() == section && m_sidePanel && m_side->isVisible()) {
        m_sidePanel = false; // clicking the current section collapses the panel
        m_sidePanelDismissed = true;
    } else {
        m_sidePanel = true;
        m_sidePanelDismissed = false;
        m_side->showSection(section);
    }
    m_sidebar = true;
    if (m_view != View::Player)
        setView(View::Player);
    else
        updateLayout();
}

void MainWindow::setFullscreen(bool on)
{
    if (on == m_fullscreen)
        return;
    if (on && m_pip)
        setPip(false);
    m_fullscreen = on;
    m_nearTop = false;
    m_nearBottom = false;
    m_awayTimer.stop();
    if (on) {
        m_wasMaximized = isMaximized();
        m_normalGeometry = saveGeometry();
        if (m_view != View::Player)
            m_view = View::Player;
        // Title and controls float over the video in fullscreen.
        m_rootLayout->removeWidget(m_controls);
        m_controls->setParent(m_videoArea);
        m_controls->setOverlay(true);
        setTitleOverlay(true);
        if (!isFullScreen())
            showFullScreen();
    } else {
        m_hideTimer.stop();
        setTitleOverlay(false);
        m_controls->setParent(centralWidget());
        m_controls->setOverlay(false);
        m_rootLayout->addWidget(m_controls);
        m_controls->show();
        m_video->unsetCursor();
        if (isFullScreen()) {
            if (m_wasMaximized)
                showMaximized();
            else
                showNormal();
        }
    }
    m_actFullscreen->setText(on ? tr("Exit Fullscreen") : tr("Fullscreen"));
    updateLayout();
    if (on) {
        Thumbnailer::trimScaledCache();
        showControlsTemporarily();
    }
}

void MainWindow::placeOverlayControls()
{
    if (!(m_fullscreen || m_pip))
        return;
    if (m_title->parentWidget() == m_videoArea) {
        const QRect r(0, 0, m_videoArea->width(), m_title->height());
        if (m_title->geometry() != r) {
            m_title->setGeometry(r);
            m_title->raise();
        }
    }
    if (!m_fullscreen)
        return;
    const QRect cr(0, m_videoArea->height() - m_controls->height(), m_videoArea->width(), m_controls->height());
    if (m_controls->geometry() != cr) {
        m_controls->setGeometry(cr);
        m_controls->raise();
    }
}

// Shows both bars for a moment (entering fullscreen, keyboard use).
void MainWindow::showControlsTemporarily()
{
    if (!(m_fullscreen || m_pip))
        return;
    m_video->unsetCursor();
    placeOverlayControls();
    m_title->show();
    if (m_fullscreen)
        m_controls->show();
    const int ms = prefs().integer("ui/autoHideMs");
    if (ms > 0)
        m_hideTimer.start(ms);
}

// The video's idea: the top and bottom bars appear when the pointer comes
// near them and go away again when it moves off.
void MainWindow::overlayHover(const QPoint &pos)
{
    if (!(m_fullscreen || m_pip))
        return;
    m_video->unsetCursor();
    placeOverlayControls();
    const bool nearTop = pos.y() < m_title->height() + (m_pip ? 40 : 90);
    const bool nearBottom = m_fullscreen && pos.y() > m_videoArea->height() - m_controls->height() - 110;
    m_nearTop = nearTop;
    m_nearBottom = nearBottom;
    if (nearTop)
        m_title->show();
    if (nearBottom)
        m_controls->show();
    // A bar the pointer has left goes shortly after (not restarted by every
    // move, so it goes even while the pointer keeps moving).
    const bool leaving = (m_title->isVisible() && !nearTop) || (m_fullscreen && m_controls->isVisible() && !nearBottom);
    if (!leaving)
        m_awayTimer.stop();
    else if (!m_awayTimer.isActive())
        m_awayTimer.start();
    const int ms = prefs().integer("ui/autoHideMs");
    if (ms > 0)
        m_hideTimer.start(ms);
}

void MainWindow::setTitleOverlay(bool on)
{
    if (on == (m_title->parentWidget() == m_videoArea))
        return;
    if (on) {
        m_rootLayout->removeWidget(m_title);
        m_title->setParent(m_videoArea);
        m_title->hide();
    } else {
        m_title->setParent(centralWidget());
        m_rootLayout->insertWidget(0, m_title);
        m_title->show();
    }
    m_title->setOverlay(on && m_fullscreen);
}

// Picture in picture: a small window with just the video. On Hyprland it is
// also floated, pinned to every workspace and put in the bottom-right corner.
void MainWindow::setPip(bool on)
{
    if (on == m_pip)
        return;
    if (on) {
        if (m_fullscreen)
            setFullscreen(false);
        if (m_view != View::Player)
            setView(View::Player);
        m_pipRestore = saveGeometry();
        m_pipWasMaximized = isMaximized();
        m_pip = true;
        setTitleOverlay(true);
        if (isMaximized())
            showNormal();
        setMinimumSize(240, 135);
        const QSize vs = m_player->videoSize();
        const double aspect = vs.isEmpty() ? 16.0 / 9.0 : double(vs.width()) / vs.height();
        const QSize size(480, int(480 / qBound(0.5, aspect, 3.0)));
        updateLayout();
        resize(size);
        hyprlandPip(true, size);
        m_toast->show(tr("Double-click or press Esc to go back"), {}, {}, 2200);
    } else {
        m_pip = false;
        hyprlandPip(false, {});
        setTitleOverlay(false);
        setMinimumSize(760, 480);
        updateLayout();
        restoreGeometry(m_pipRestore);
        if (m_pipWasMaximized)
            showMaximized();
        m_video->unsetCursor();
    }
    updateTitle();
}

void MainWindow::hyprlandPip(bool on, QSize size)
{
    if (qEnvironmentVariableIsEmpty("HYPRLAND_INSTANCE_SIGNATURE"))
        return;
    auto hyprctl = [](const QStringList &args) {
        QProcess p;
        p.start("hyprctl", args);
        p.waitForFinished(1500);
        return p.readAllStandardOutput();
    };
    // Find this window by our process id.
    QJsonObject me;
    for (const QJsonValue &v : QJsonDocument::fromJson(hyprctl({"-j", "clients"})).array())
        if (v.toObject().value("pid").toInteger() == QCoreApplication::applicationPid())
            me = v.toObject();
    const QString address = me.value("address").toString();
    if (address.isEmpty())
        return;
    const QString win = "address:" + address;
    // Hyprland 0.55+ takes Lua dispatchers; older versions the classic ones.
    QList<QPair<QString, QString>> cmds; // (Lua, classic)
    auto lua = [&win](const QString &fn, const QString &args) {
        return QString("hl.dsp.window.%1({ %2window = \"%3\" })").arg(fn, args.isEmpty() ? QString() : args + ", ", win);
    };
    if (on) {
        m_pipWasFloating = me.value("floating").toBool();
        // Bottom-right of its monitor, clear of bars (reserved space).
        QJsonObject mon;
        for (const QJsonValue &v : QJsonDocument::fromJson(hyprctl({"-j", "monitors"})).array())
            if (v.toObject().value("id").toInt() == me.value("monitor").toInt())
                mon = v.toObject();
        const double scale = qMax(0.1, mon.value("scale").toDouble(1.0));
        const bool rotated = (mon.value("transform").toInt() % 2) != 0;
        const int monW = rotated ? mon.value("height").toInt() : mon.value("width").toInt();
        const int monH = rotated ? mon.value("width").toInt() : mon.value("height").toInt();
        const QJsonArray reserved = mon.value("reserved").toArray();
        const int right = mon.value("x").toInt() + int(monW / scale) - reserved.at(2).toInt();
        const int bottom = mon.value("y").toInt() + int(monH / scale) - reserved.at(3).toInt();
        const int x = right - size.width() - 24, y = bottom - size.height() - 24;
        if (!m_pipWasFloating)
            cmds.append({lua("float", "action = \"enable\""), "setfloating " + win});
        cmds.append({lua("resize", QString("x = %1, y = %2").arg(size.width()).arg(size.height())),
                     QString("resizewindowpixel exact %1 %2,%3").arg(size.width()).arg(size.height()).arg(win)});
        cmds.append({lua("move", QString("x = %1, y = %2").arg(x).arg(y)),
                     QString("movewindowpixel exact %1 %2,%3").arg(x).arg(y).arg(win)});
        if (!me.value("pinned").toBool())
            cmds.append({lua("pin", "action = \"enable\""), "pin " + win});
    } else {
        if (me.value("pinned").toBool())
            cmds.append({lua("pin", "action = \"disable\""), "pin " + win});
        if (!m_pipWasFloating)
            cmds.append({lua("float", "action = \"disable\""), "settiled " + win});
    }
    if (cmds.isEmpty())
        return;
    // Batch all dispatchers into one hyprctl call instead of spawning per command.
    static int useLua = -1; // unknown until the first reply
    auto runBatch = [&hyprctl](const QStringList &parts) {
        return hyprctl({"--batch", parts.join(QStringLiteral(" ; "))}).trimmed();
    };
    if (useLua != 0) {
        QStringList luaParts;
        for (const auto &[luaCmd, _] : cmds)
            luaParts << (QStringLiteral("dispatch ") + luaCmd);
        const QByteArray reply = runBatch(luaParts);
        if (useLua == -1)
            useLua = reply.startsWith("ok") ? 1 : 0;
        if (useLua == 1)
            return;
    }
    QStringList classicParts;
    for (const auto &[_, classic] : cmds)
        classicParts << (QStringLiteral("dispatch ") + classic);
    runBatch(classicParts);
}

void MainWindow::setHideUi(bool on)
{
    m_hideUi = on;
    if (on)
        m_toast->show(tr("Press Ctrl+\\ or Esc to show the interface"), {}, {}, 2500);
    updateLayout();
}

void MainWindow::resizeEvent(QResizeEvent *e)
{
    QMainWindow::resizeEvent(e);
    updatePanelWidths();
    placeOverlayControls();
    m_title->setMaximized(isMaximized());
}

void MainWindow::updateTitle()
{
    QString t = QStringLiteral("Konos Media Player");
    if (m_player->hasMedia() && m_view == View::Player) {
        t = m_player->title();
        if (!m_player->artist().isEmpty())
            t = m_player->artist() + " — " + t;
    }
    m_title->setTitle(t);
    setWindowTitle(m_player->hasMedia() ? m_player->title() + " — Konos Media Player" : QStringLiteral("Konos Media Player"));
}

// ---------------------------------------------------------------------------
// Queue

void MainWindow::playItems(const QStringList &items, int index)
{
    const QStringList expanded = library().expand(items);
    if (expanded.isEmpty()) {
        m_forcedStart = -1; // nothing opened: don't force the next thing either
        return;
    }
    // Map the index through expansion (preserve direct index when no folders/playlists expanded).
    int mapped = 0;
    if (index >= 0 && index < items.size()) {
        if (expanded.size() == items.size() && expanded.at(index) == items.at(index))
            mapped = index;
        else
            mapped = int(expanded.indexOf(items.at(index)));
    }
    savePosition();
    m_queue = expanded;
    m_shuffleHistory.clear();
    playIndex(qMax(0, mapped));
    showPlayer();
}

void MainWindow::enqueue(const QStringList &items)
{
    const QStringList expanded = library().expand(items);
    if (expanded.isEmpty())
        return;
    const bool start = m_queue.isEmpty() || !m_player->hasMedia();
    m_queue << expanded;
    if (start) { // nothing was playing: this starts it, so show it (as Replace Queue does)
        playIndex(int(m_queue.size() - expanded.size()));
        showPlayer();
    } else {
        showNotice(expanded.size() == 1 ? tr("Added 1 item to the queue") : tr("Added %1 items to the queue").arg(expanded.size()),
                   {}, {}, 1800);
        updateQueueViews();
    }
}

void MainWindow::playFrom(const QString &path, qint64 startMs)
{
    m_forcedStart = qMax<qint64>(0, startMs);
    playItems({path}, 0);
}

void MainWindow::playIndex(int index)
{
    if (index < 0 || index >= m_queue.size())
        return;
    savePosition();
    // A copy-protected Blu-ray isn't handed to the player: say why instead.
    if (!Disc::copyProtection(m_queue.at(index)).isEmpty()) {
        showError(Disc::copyProtectionMessage(m_queue.at(index)));
        if (m_index >= m_queue.size()) // the queue was replaced: nothing in it is playing
            m_index = -1;
        updateQueueViews();
        return;
    }
    ++m_playGen;
    m_index = index;
    m_current = m_queue.at(index);
    qint64 start = 0;
    // "Resume episode" and "Play from beginning" say where to start; the resume
    // setting doesn't get a say in that case.
    const bool forcedStart = m_forcedStart >= 0;
    if (forcedStart)
        start = m_forcedStart;
    m_forcedStart = -1;
    const qint64 resume = library().resumeTime(m_current);
    const double progress = library().progress(m_current);
    const int mode = prefs().integer("playback/resume");
    const bool canResume = resume > 5000 && progress < 0.95 && prefs().flag("privacy/positions") &&
                           !Disc::isDiscLocation(m_current);
    const qint64 rewound = qMax<qint64>(0, resume - prefs().integer("playback/resumeRewind") * 1000);
    if (!forcedStart && canResume && mode == 0)
        start = rewound;
    ShowPresets::instance().beforeOpen(m_current); // the show's subtitle look applies as it opens
    m_defaultsFor.clear();
    m_player->open(m_current, start);
    ShowPresets::instance().afterOpen(); // …and its delays once it's open
    // Files attached to this video in its folder's track settings.
    if (const QString sub = ShowPresets::instance().attachedFile(m_current, true); !sub.isEmpty())
        m_player->addSubtitleFile(sub);
    if (const QString audio = ShowPresets::instance().attachedFile(m_current, false); !audio.isEmpty())
        m_player->addAudioFile(audio);
    if (!Disc::isDiscLocation(m_current))
        library().addRecent(m_current);
    if (!forcedStart && canResume && mode == 0) {
        m_toast->showAt(Toast::Bottom, tr("Resumed at %1").arg(formatTime(resume)), tr("Start over"),
                        [this] { m_player->seek(0); }, 5000);
    } else if (!forcedStart && canResume && mode == 1) {
        m_toast->showAt(Toast::Bottom, tr("Continue from %1?").arg(formatTime(resume)), tr("Resume"),
                        [this, rewound] { m_player->seek(rewound); }, 8000);
    }
    if (m_sleepAtEnd)
        m_toast->show(tr("Sleep timer: will pause at the end of this item"), {}, {}, 2500);
    updateQueueViews();
}

void MainWindow::next(bool userInitiated)
{
    // Like VLC: on a disc, next/previous step through chapters first.
    if (userInitiated && m_player->isDisc() && !m_player->inDiscMenu() && m_player->nextChapter())
        return;
    if (m_queue.isEmpty())
        return;
    const int repeat = prefs().integer("playback/repeat");
    if (prefs().flag("playback/shuffle") && m_queue.size() > 1) {
        static std::mt19937 rng(std::random_device{}());
        int n;
        do {
            n = std::uniform_int_distribution<int>(0, int(m_queue.size()) - 1)(rng);
        } while (n == m_index);
        if (m_index >= 0)
            m_shuffleHistory << m_index;
        playIndex(n);
        return;
    }
    if (m_index + 1 < m_queue.size()) {
        playIndex(m_index + 1);
    } else if (repeat == 2 || userInitiated) {
        if (repeat == 2 || m_queue.size() > 1)
            playIndex(0);
    } else {
        m_player->stop();
    }
}

void MainWindow::previous()
{
    if (m_player->isDisc() && !m_player->inDiscMenu() && m_player->previousChapter())
        return;
    if (m_player->time() > 3000) {
        m_player->seek(0);
        return;
    }
    if (prefs().flag("playback/shuffle") && !m_shuffleHistory.isEmpty()) {
        playIndex(m_shuffleHistory.takeLast());
        return;
    }
    if (m_index > 0)
        playIndex(m_index - 1);
    else
        m_player->seek(0);
}

void MainWindow::onEndReached()
{
    if (!m_current.isEmpty() && !Disc::isDiscLocation(m_current) && m_player->length() > 0)
        library().setPosition(m_current, m_player->length(), m_player->length());
    if (m_sleepAtEnd) {
        m_sleepAtEnd = false;
        m_sleepMinutes = 0;
        if (m_quick)
            m_quick->setSleepMinutes(0);
        showNotice(tr("Sleep timer: playback stopped"));
        return;
    }
    const int repeat = prefs().integer("playback/repeat");
    const QString endedLoc = m_current;
    const int endedIdx = m_index;
    const quint64 gen = m_playGen;
    QTimer::singleShot(0, this, [this, repeat, endedLoc, endedIdx, gen] {
        if (m_playGen != gen || m_current != endedLoc || m_index != endedIdx || m_player->state() != Player::Ended)
            return;
        if (repeat == 1)
            playIndex(m_index);
        else if (prefs().flag("playback/autoNext"))
            next(false);
    });
}

void MainWindow::savePosition()
{
    // A disc location names the drive, not the disc in it, so positions would be wrong.
    if (m_current.isEmpty() || Disc::isDiscLocation(m_current) || !m_player->hasMedia() ||
        m_player->location() != m_current)
        return;
    const qint64 len = m_player->length();
    const qint64 t = m_player->time();
    // Short items (songs, say) can be left out: they start from the beginning.
    if (len > 0 && len < qint64(prefs().integer("playback/minResume")) * 60000)
        return;
    if (len > 0 && t > 0 && m_player->state() != Player::Ended)
        library().setPosition(m_current, t, len);
}

void MainWindow::updateQueueViews()
{
    m_side->setQueue(m_queue, m_index);
    m_panel->queue()->setQueue(m_queue, m_index);
    m_panel->queue()->setNowPlaying(m_current);
    m_library->setQueue(m_queue, m_index);
    m_side->setNowPlaying(m_current);
    m_library->setNowPlaying(m_current);
    if (m_mpris)
        m_mpris->notifyQueueChanged();
}

// ---------------------------------------------------------------------------
// Opening media


void MainWindow::openFiles()
{
    const QStringList files = FileDialogs::openFiles(
        this, tr("Open media"), QStandardPaths::writableLocation(QStandardPaths::MoviesLocation), FileDialogs::mediaFilter(true));
    if (!files.isEmpty())
        playItems(files, 0);
}

void MainWindow::openFolder()
{
    const QString dir = FileDialogs::existingDirectory(this, tr("Open folder"),
                                                          QStandardPaths::writableLocation(QStandardPaths::MoviesLocation));
    if (!dir.isEmpty())
        playItems({dir}, 0);
}

void MainWindow::openNetwork()
{
    openNetworkWithUrls({});
}

void MainWindow::openNetworkWithUrls(const QStringList &urls)
{
    auto *dialog = new NetworkStreamOverlay(
        this,
        [this](const QStringList &items, bool play) { play ? playItems(items, 0) : enqueue(items); },
        [this](const QString &kind, const QString &url) {
            showLibrary(Section::Network);
            m_library->showNetwork((kind == "channels" ? "m3u:" : "rss:") + url);
        });
    if (!urls.isEmpty())
        dialog->setUrls(urls);
    dialog->open();
}

void MainWindow::customizePlayer()
{
    (new CustomizePlayerOverlay(this))->open();
}

void MainWindow::cycleAspect()
{
    const QStringList ratios = VideoWidget::aspectRatios();
    const QString next = ratios.value((ratios.indexOf(prefs().string("video/aspect")) + 1) % ratios.size());
    prefs().set("video/aspect", next);
    m_toast->show(tr("Aspect ratio: %1").arg(next == "Auto" ? tr("Auto") : next), {}, {}, 1400);
}

// The playback bar's optional items (Menu → Customize Player).
void MainWindow::controlAction(const QString &id)
{
    const bool media = m_player->hasMedia();
    auto seek = [this, media](int seconds) {
        if (media)
            m_player->seekRelative(qint64(seconds) * 1000);
    };
    if (id == "stop")
        m_actStop->trigger();
    else if (id == "fwd10")
        seek(10);
    else if (id == "back10")
        seek(-10);
    else if (id == "fwd15")
        seek(15);
    else if (id == "back15")
        seek(-15);
    else if (id == "speed") {
        QMenu menu(this);
        for (double r : {0.25, 0.5, 0.75, 1.0, 1.25, 1.5, 1.75, 2.0, 3.0}) {
            QAction *a = menu.addAction(QString("%1×").arg(r), this, [this, r] { m_player->setRate(float(r)); });
            a->setCheckable(true);
            a->setChecked(qAbs(m_player->rate() - r) < 0.01);
        }
        QWidget *at = m_controls->itemWidget("speed");
        menu.exec(at ? at->mapToGlobal(QPoint(0, -menu.sizeHint().height())) : QCursor::pos());
    } else if (id == "repeat") {
        static const int next[] = {2, 0, 1}; // off → all → one → off
        prefs().set("playback/repeat", next[qBound(0, prefs().integer("playback/repeat"), 2)]);
    } else if (id == "shuffle")
        prefs().set("playback/shuffle", !prefs().flag("playback/shuffle"));
    else if (id == "record")
        toggleRecording();
    else if (id == "snapshot")
        takeSnapshot();
    else if (id == "pip")
        setPip(!m_pip);
    else if (id == "fullscreen")
        setFullscreen(!m_fullscreen);
    else if (id == "aspect")
        cycleAspect();
    else if (id == "home")
        showLibrary(Section::Home);
    else if (id == "info" && !m_current.isEmpty())
        (new MediaInfoOverlay(m_current, this))->open();
    else if (id == "replay" && media)
        m_player->seek(0);
    else if (id == "chapters")
        openPlayerPanel(PlayerPanel::ChaptersTab);
    else if (id == "bookmarks")
        openPlayerPanel(PlayerPanel::BookmarksTab);
    else if (id == "bookmark" && media) {
        m_panel->addBookmark();
        m_toast->show(tr("Bookmark added"), {}, {}, 1500);
    } else if (id == "playlists")
        openSidePanel(Section::Playlists);
    else if (id == "favorite" && !m_current.isEmpty()) {
        // "Favorite" pins the item to the sidebar (and unpins it).
        if (library().isPinned("file", m_current)) {
            library().unpin("file", m_current);
            showNotice(tr("Unpinned from the sidebar"), {}, {}, 1500);
        } else {
            library().pin({"file", m_current, Library::displayName(m_current),
                           int(Library::isAudioFile(m_current) ? Section::Music : Section::Videos)});
            showNotice(tr("Pinned to the sidebar"), {}, {}, 1500);
        }
    } else if (id == "foldername" && !m_current.isEmpty() && !Library::isUrl(m_current)) {
        const bool music = Library::isAudioFile(m_current);
        m_library->showFolder(music ? Section::Music : Section::Videos, QFileInfo(m_current).absolutePath());
        setView(View::Library);
    } else if (id == "appsettings")
        settings()->open();
    else if (id == "quit")
        close();
}

void MainWindow::openFile()
{
    const QString file = FileDialogs::openFile(this, tr("Open file"),
                                               QStandardPaths::writableLocation(QStandardPaths::MoviesLocation),
                                               FileDialogs::mediaFilter(true));
    if (!file.isEmpty())
        playItems({file}, 0);
}

void MainWindow::openCapture()
{
    auto *dialog = new CaptureDeviceOverlay(this, [this](const QString &mrl, const QStringList &options) {
        m_player->setMediaOptions(mrl, options);
        playItems({mrl}, 0);
        showPlayer();
    });
    dialog->open();
}

// "Open Location from Clipboard": copied files play at once; addresses go
// into the network stream dialog, to check before opening.
void MainWindow::openClipboard()
{
    const QMimeData *mime = QApplication::clipboard()->mimeData();
    QStringList files, other;
    if (mime && mime->hasUrls()) {
        for (const QUrl &u : mime->urls())
            (u.isLocalFile() ? files : other) << u.toString();
    } else if (mime && mime->hasText()) {
        for (QString line : mime->text().split('\n', Qt::SkipEmptyParts)) {
            line = line.trimmed();
            if (line.isEmpty())
                continue;
            const QUrl u(line);
            if (u.isLocalFile() && QFileInfo::exists(u.toLocalFile()))
                files << u.toString();
            else if (line.startsWith('/') && QFileInfo::exists(line))
                files << QUrl::fromLocalFile(line).toString();
            else
                other << line;
        }
    }
    if (!files.isEmpty() && other.isEmpty()) {
        playItems(files, 0);
        return;
    }
    if (files.isEmpty() && other.isEmpty()) {
        showNotice(tr("There's no address or file on the clipboard."), {}, {}, 2500);
        return;
    }
    openNetworkWithUrls(files + other);
}

bool MainWindow::writePlaylist(const QString &path)
{
    QSaveFile f(path);
    f.setDirectWriteFallback(false);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    QTextStream out(&f);
    auto uri = [](const QString &item) {
        return Library::isUrl(item) ? item : QUrl::fromLocalFile(item).toString(QUrl::FullyEncoded);
    };
    if (path.endsWith(".xspf", Qt::CaseInsensitive)) {
        out << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            << "<playlist xmlns=\"http://xspf.org/ns/0/\" version=\"1\">\n  <trackList>\n";
        for (const QString &item : m_queue) {
            out << "    <track><location>" << uri(item).toHtmlEscaped() << "</location><title>"
                << Library::displayName(item).toHtmlEscaped() << "</title>";
            if (const qint64 ms = Durations::instance().duration(item); ms > 0)
                out << "<duration>" << ms << "</duration>";
            out << "</track>\n";
        }
        out << "  </trackList>\n</playlist>\n";
    } else {
        out << "#EXTM3U\n";
        for (const QString &item : m_queue) {
            const qint64 ms = Durations::instance().duration(item);
            out << "#EXTINF:" << (ms > 0 ? ms / 1000 : -1) << "," << Library::displayName(item) << "\n"
                << item << "\n";
        }
    }
    return f.commit();
}

void MainWindow::savePlaylistFile()
{
    if (m_queue.isEmpty()) {
        showNotice(tr("The queue is empty: there's nothing to save."), {}, {}, 2500);
        return;
    }
    const QString name = m_current.isEmpty() ? tr("Playlist") : QFileInfo(Library::displayName(m_current)).completeBaseName();
    QString path = FileDialogs::saveFile(this, tr("Save playlist to file"),
                                         QStandardPaths::writableLocation(QStandardPaths::MusicLocation) + "/" + name + ".m3u8",
                                         tr("M3U playlist (*.m3u8 *.m3u);;XSPF playlist (*.xspf)"));
    if (path.isEmpty())
        return;
    if (QFileInfo(path).suffix().isEmpty())
        path += ".m3u8";
    if (writePlaylist(path))
        showNotice((m_queue.size() == 1 ? tr("Saved 1 item to %1").arg(QFileInfo(path).fileName())
                                        : tr("Saved %1 items to %2").arg(m_queue.size()).arg(QFileInfo(path).fileName())));
    else
        showError(tr("Couldn't save the playlist to %1.").arg(path));
}

void MainWindow::openConvert(const QStringList &files)
{
    QStringList items = files;
    if (items.isEmpty() && !m_current.isEmpty() && !Disc::isDiscLocation(m_current))
        items << m_current;
    (new ConvertOverlay(items, this))->open();
}

void MainWindow::openStream(bool cast)
{
    (new StreamOverlay(m_player, Disc::isDiscLocation(m_current) ? QString() : m_current, this, cast))->open();
}

void MainWindow::showShortcuts()
{
    (new KeyboardShortcutsOverlay(this))->open();
}

void MainWindow::openDisc()
{
    const QList<Disc::Drive> drives = Disc::drives();
    if (drives.isEmpty()) {
        showError(tr("No disc drive found. Is the drive plugged in?"));
        return;
    }
    // Prefer the first drive that has something in it.
    for (const Disc::Drive &d : drives) {
        if (d.type != Disc::Type::Empty) {
            playDisc(d);
            return;
        }
    }
    showError(tr("There's no disc in %1.").arg(drives.first().model.isEmpty() ? drives.first().device
                                                                               : drives.first().model));
}

void MainWindow::playDisc(const Disc::Drive &drive)
{
    if (drive.type == Disc::Type::Empty) {
        showError(tr("There's no disc in %1.").arg(drive.model.isEmpty() ? drive.device : drive.model));
        return;
    }
    const QStringList items = drive.items();
    if (items.isEmpty()) {
        // A data disc that isn't mounted yet.
        showError(tr("“%1” isn't a video or audio disc. Open it in your file manager to mount it, "
                     "then use Open Folder.").arg(drive.name()));
        return;
    }
    if (drive.type != Disc::Type::AudioCd) {
        // Playing a video disc while Music was focused moves sidebar focus to Videos.
        m_side->showVideos("videos");
        if (m_view == View::Library)
            m_library->showVideos("videos");
        m_nav->setCurrent(Section::Videos);
        m_nav->setMusicView(QString());
        m_nav->setVideoView("videos");
        m_rail->setCurrent(Section::Videos, m_sidePanel);
    }
    showNotice(tr("Opening %1…").arg(drive.name()), {}, {}, 2500);
    playItems(items, 0);
}

void MainWindow::addDiscEntries(QMenu *menu)
{
    const QList<Disc::Drive> drives = Disc::drives();
    if (drives.size() <= 1) {
        menu->addAction(m_actDisc);
        return;
    }
    QMenu *sub = menu->addMenu(theme().icon("disc", theme().accent()), tr("Play Disc"));
    for (const Disc::Drive &d : drives) {
        const QString text = d.type == Disc::Type::Empty
                                 ? tr("%1 (empty)").arg(d.model.isEmpty() ? d.device : d.model)
                                 : d.name();
        sub->addAction(text, this, [this, d] { playDisc(d); });
    }
}

void MainWindow::openSubtitle()
{
    if (!m_player->hasMedia())
        return;
    const QString dir = Library::isUrl(m_current) ? QDir::homePath() : QFileInfo(m_current).absolutePath();
    const QString file = FileDialogs::openFile(this, tr("Add subtitle file"), dir,
                                                      tr("Subtitles (*.srt *.ass *.ssa *.sub *.vtt *.idx *.smi *.txt);;All files (*)"));
    if (file.isEmpty())
        return;
    if (m_player->addSubtitleFile(file))
        m_toast->show(tr("Subtitle added: %1").arg(QFileInfo(file).fileName()));
    else
        showError(tr("Couldn't load “%1”.").arg(QFileInfo(file).fileName()));
}

void MainWindow::openLocations(const QStringList &locations, bool append)
{
    QStringList items;
    for (const QString &l : locations) {
        if (l.isEmpty())
            continue;
        const QUrl url(l);
        if (url.isLocalFile())
            items << url.toLocalFile();
        else if (Library::isUrl(l))
            items << l;
        else
            items << QFileInfo(l).absoluteFilePath();
    }
    if (items.isEmpty())
        return;
    if (append)
        enqueue(items);
    else
        playItems(items, 0);
}

void MainWindow::dragEnterEvent(QDragEnterEvent *e)
{
    if (e->mimeData()->hasUrls() || e->mimeData()->hasText())
        e->acceptProposedAction();
}

void MainWindow::dropEvent(QDropEvent *e)
{
    QStringList items;
    for (const QUrl &u : e->mimeData()->urls())
        items << (u.isLocalFile() ? u.toLocalFile() : u.toString());
    if (items.isEmpty() && e->mimeData()->hasText())
        items << e->mimeData()->text().trimmed();
    if (items.size() == 1 && Library::isSubtitleFile(items.first()) && m_player->hasMedia()) {
        if (m_player->addSubtitleFile(items.first()))
            m_toast->show(tr("Subtitle added: %1").arg(QFileInfo(items.first()).fileName()));
        return;
    }
    openLocations(items, e->modifiers() & (Qt::ControlModifier | Qt::ShiftModifier));
    e->acceptProposedAction();
}

// ---------------------------------------------------------------------------
// Misc features

void MainWindow::rescanLibrary()
{
    musicIndex().rescan();
    if (m_library)
        m_library->refreshDeferred();
    if (m_side)
        m_side->refreshDeferred();
    showNotice(tr("Rescanning library…"), {}, {}, 2000);
}

void MainWindow::takeSnapshot()
{
    QImage img = m_video->snapshot();
    if (const int w = prefs().integer("snapshot/width"); w > 0 && !img.isNull() && img.width() != w)
        img = img.scaledToWidth(w, Qt::SmoothTransformation);
    if (img.isNull()) {
        showNotice(tr("Nothing to snapshot"));
        return;
    }
    const QString dir = prefs().string("snapshot/dir");
    QDir().mkpath(dir);
    QString base = m_player->hasMedia() ? QFileInfo(m_player->title()).completeBaseName() : QStringLiteral("snapshot");
    base.replace('/', '_').replace('\\', '_').replace('\0', '_');
    base = base.trimmed();
    if (base.isEmpty())
        base = QStringLiteral("snapshot");
    const QString when = prefs().integer("snapshot/naming") == 1
                             ? QDateTime::currentDateTime().toString("yyyy-MM-dd hh.mm.ss")
                             : formatTime(m_player->time(), true).replace(':', '.');
    const QString ext = prefs().string("snapshot/format");
    QString path = QString("%1/%2 %3.%4").arg(dir, base, when, ext);
    for (int n = 2; QFile::exists(path); ++n)
        path = QString("%1/%2 %3 (%4).%5").arg(dir, base, when).arg(n).arg(ext);
    if (img.save(path))
        m_toast->show(tr("Snapshot saved: %1").arg(QFileInfo(path).fileName()));
    else
        showError(tr("Couldn't save the snapshot to %1").arg(dir));
}

void MainWindow::toggleRecording()
{
    if (!m_player->hasMedia()) {
        showNotice(tr("Open something to record first"));
        return;
    }
    m_player->setRecording(!m_player->isRecording());
}

void MainWindow::setSleepTimer(int minutes)
{
    m_sleepTimer.stop();
    m_sleepAtEnd = minutes < 0;
    m_sleepMinutes = minutes;
    if (minutes > 0) {
        m_sleepTimer.start(minutes * 60 * 1000);
        showNotice(minutes == 1 ? tr("Sleep timer: pausing in 1 minute") : tr("Sleep timer: pausing in %1 minutes").arg(minutes));
    } else if (minutes < 0) {
        showNotice(tr("Sleep timer: will pause at the end of this item"));
    } else {
        showNotice(tr("Sleep timer off"), {}, {}, 1500);
    }
}

void MainWindow::showError(const QString &message)
{
    if (prefs().flag("startup/confirmDialogs"))
        QMessageBox::warning(this, QStringLiteral("Konos"), message);
    else
        showNotice(message, {}, {}, 5000);
}

void MainWindow::updateScreensaverInhibit()
{
    const bool want = m_player->isPlaying() && m_player->hasVideo();
    if (want == bool(m_inhibitCookie) || (want && m_inhibitPending))
        return;
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return;
    if (want && !m_inhibitCookie) {
        m_inhibitPending = true;
        QDBusMessage msg = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.ScreenSaver"), QStringLiteral("/org/freedesktop/ScreenSaver"),
            QStringLiteral("org.freedesktop.ScreenSaver"), QStringLiteral("Inhibit"));
        msg << QStringLiteral("Konos") << tr("Playing video");
        auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(msg), this);
        connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
            m_inhibitPending = false;
            const QDBusPendingReply<uint> reply = *w;
            w->deleteLater();
            if (!reply.isValid())
                return;
            m_inhibitCookie = reply.value();
            // If playback stopped while the async call was in flight, release immediately.
            if (!(m_player->isPlaying() && m_player->hasVideo()))
                updateScreensaverInhibit();
        });
    } else if (!want && m_inhibitCookie) {
        const uint cookie = m_inhibitCookie;
        m_inhibitCookie = 0;
        QDBusMessage msg = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.ScreenSaver"), QStringLiteral("/org/freedesktop/ScreenSaver"),
            QStringLiteral("org.freedesktop.ScreenSaver"), QStringLiteral("UnInhibit"));
        msg << cookie;
        bus.asyncCall(msg);
    }
}

// ---------------------------------------------------------------------------
// Right-click / main menu (from the "right-click menu" design)

// The ways to open something, in the order of the redesign's main menu.
void MainWindow::addOpenEntries(QMenu *menu)
{
    menu->addAction(m_actOpen);
    menu->addAction(m_actOpenMany);
    menu->addAction(m_actOpenDir);
    addDiscEntries(menu);
    menu->addAction(m_actOpenNet);
    menu->addAction(m_actCapture);
    menu->addAction(m_actClipboard);
    QMenu *rec = menu->addMenu(theme().icon("recent", theme().accent()), tr("Open Recent"));
    const QStringList recent = library().recent().mid(0, 15);
    for (const QString &r : recent)
        rec->addAction(Library::displayName(r), this, [this, r] { playItems({r}, 0); });
    if (recent.isEmpty())
        rec->addAction(tr("Nothing yet"))->setEnabled(false);
    else {
        rec->addSeparator();
        rec->addAction(tr("Clear Recent"), this, [] { library().clearRecent(); });
    }
}

// The title bar's menu (from the redesign video, 12:56): opening, saving and
// the app's own windows.
QMenu *MainWindow::buildMainMenu()
{
    const QColor a = theme().accent();
    auto *menu = new QMenu(this);
    addOpenEntries(menu);
    menu->addSeparator();
    m_actSavePlaylist->setEnabled(!m_queue.isEmpty());
    menu->addAction(m_actSavePlaylist);
    menu->addAction(m_actConvert);
    menu->addAction(m_actStream);
    // Profiles (19:24): the one in use is ticked.
    Profiles &profiles = Profiles::instance();
    QMenu *profile = menu->addMenu(theme().icon("artist", a), tr("Profile (%1)").arg(profiles.current()));
    for (const QString &name : profiles.names()) {
        QAction *act = profile->addAction(name, this, [this, name] {
            Profiles::instance().switchTo(name);
            showNotice(tr("Profile: %1").arg(name), {}, {}, 1800);
        });
        act->setCheckable(true);
        act->setChecked(name == profiles.current());
    }
    profile->addSeparator();
    profile->addAction(theme().icon("plus", a), tr("New Profile…"), this, [this] { (new NewProfileOverlay(this))->open(); });
    if (profiles.names().size() > 1) {
        QMenu *del = profile->addMenu(theme().icon("trash", a), tr("Delete Profile"));
        for (const QString &name : profiles.names())
            if (name != profiles.current())
                del->addAction(name, this, [this, name] {
                    if (QMessageBox::question(this, tr("Delete profile"),
                                              tr("Delete the profile “%1” and its settings?").arg(name)) == QMessageBox::Yes)
                        Profiles::instance().remove(name);
                });
    }
    menu->addAction(m_actShortcuts);
    menu->addAction(theme().icon("brush", a), tr("Customize Player"), this, &MainWindow::customizePlayer);
    QMenu *plugins = menu->addMenu(theme().icon("puzzle", a), tr("Plugins && Extensions"));
    plugins->addAction(theme().icon("puzzle", a), tr("Plugins…"), this, [this] { (new PluginsOverlay(this))->open(); });
    plugins->addAction(theme().icon("tune", a), tr("Audio and Video Filters…"), this,
                       [this] { settings()->open(SettingsOverlay::Extensions); });
    menu->addAction(theme().icon("refresh", a), tr("Rescan Library"), this, &MainWindow::rescanLibrary);
    menu->addAction(m_actSettings);
    menu->addAction(m_actAbout);
    menu->addSeparator();
    menu->addAction(m_actQuit);
    return menu;
}

// Right-click on the video (the "right-click menu" design).
QMenu *MainWindow::buildContextMenu()
{
    const QColor a = theme().accent();
    auto *menu = new QMenu(this);
    menu->addAction(m_actPlay);
    menu->addAction(m_actStop);
    menu->addAction(m_actPrev);
    menu->addAction(m_actNext);
    menu->addAction(m_actRecord);
    menu->addAction(m_actHideUi);

    // Playback
    QMenu *playback = menu->addMenu(theme().icon("playback", a), tr("Playback"));
    QMenu *speed = playback->addMenu(theme().icon("speed", a), tr("Speed"));
    auto *speedGroup = new QActionGroup(speed);
    for (double r : {0.25, 0.5, 0.75, 1.0, 1.25, 1.5, 1.75, 2.0, 3.0}) {
        QAction *act = speed->addAction(QString("%1×").arg(r), this, [this, r] { m_player->setRate(float(r)); });
        act->setCheckable(true);
        act->setChecked(qAbs(m_player->rate() - r) < 0.01);
        speedGroup->addAction(act);
    }
    if (m_player->isDisc())
        playback->addAction(theme().icon("menu-disc", a), tr("Disc Menu"), this, [this] { m_player->discMenu(); });
    const QList<Player::Track> titles = m_player->titles();
    if (titles.size() > 1) {
        QMenu *tmenu = playback->addMenu(theme().icon("film", a), tr("Title"));
        for (const auto &t : titles) {
            QAction *act = tmenu->addAction(t.name, this, [this, id = t.id] { m_player->setTitle(id); });
            act->setCheckable(true);
            act->setChecked(t.id == m_player->currentTitle());
        }
    }
    const QList<Player::Track> chapters = m_player->chapters();
    if (chapters.size() > 1) {
        QMenu *cmenu = playback->addMenu(theme().icon("chapters", a), tr("Chapter"));
        for (const auto &c : chapters) {
            QAction *act = cmenu->addAction(c.name, this, [this, id = c.id] { m_player->setChapter(id); });
            act->setCheckable(true);
            act->setChecked(c.id == m_player->currentChapter());
        }
    }
    if (m_player->hasMedia())
        playback->addAction(theme().icon("bookmark", a), tr("Add Bookmark") + "\tCtrl+Shift+B", this, [this] {
            m_panel->addBookmark();
            openPlayerPanel(PlayerPanel::BookmarksTab);
        });
    playback->addAction(theme().icon("bookmark", a), tr("Show Bookmarks"), this, [this] {
        if (!(m_panelOpen && m_panel->tab() == PlayerPanel::BookmarksTab && m_panel->isVisible()))
            openPlayerPanel(PlayerPanel::BookmarksTab);
    });
    playback->addAction(theme().icon("chapters", a), tr("Show Chapters"), this, [this] {
        if (!(m_panelOpen && m_panel->tab() == PlayerPanel::ChaptersTab && m_panel->isVisible()))
            openPlayerPanel(PlayerPanel::ChaptersTab);
    });
    playback->addAction(theme().icon("jump-fwd", a), tr("Jump Forward") + "\t→",
                        [this] { m_player->seekRelative(prefs().integer("controls/seekStep") * 1000); });
    playback->addAction(theme().icon("jump-back", a), tr("Jump Backward") + "\t←",
                        [this] { m_player->seekRelative(-prefs().integer("controls/seekStep") * 1000); });
    QMenu *repeat = playback->addMenu(theme().icon("repeat", a), tr("Repeat"));
    const QStringList repeatNames = {tr("Off"), tr("Repeat One"), tr("Repeat All")};
    for (int i = 0; i < 3; ++i) {
        QAction *act = repeat->addAction(repeatNames[i], this, [i] { prefs().set("playback/repeat", i); });
        act->setCheckable(true);
        act->setChecked(prefs().integer("playback/repeat") == i);
    }
    QAction *shuffle = playback->addAction(theme().icon("shuffle", a), tr("Shuffle"), this,
                                           [] { prefs().set("playback/shuffle", !prefs().flag("playback/shuffle")); });
    shuffle->setCheckable(true);
    shuffle->setChecked(prefs().flag("playback/shuffle"));
    playback->addAction(theme().icon("settings", a), tr("Playback Settings…"), this,
                        [this] { quick()->openAt(m_controls->settingsButton(), QuickSettings::PlaybackTab); });

    // Video
    QMenu *video = menu->addMenu(theme().icon("video", a), tr("Video"));
    video->addAction(m_actFullscreen);
    QMenu *aspect = video->addMenu(theme().icon("aspect", a), tr("Aspect Ratio"));
    for (const QString &r : VideoWidget::aspectRatios()) {
        QAction *act = aspect->addAction(r, this, [this, r] {
            prefs().set("video/aspect", r);
            m_video->setAspectRatio(r);
        });
        act->setCheckable(true);
        act->setChecked(m_video->aspectRatio() == r);
    }
    QMenu *vtrack = video->addMenu(theme().icon("film", a), tr("Video Track"));
    for (const auto &t : m_player->videoTracks()) {
        QAction *act = vtrack->addAction(t.name, this, [this, id = t.id] { m_player->setVideoTrack(id); });
        act->setCheckable(true);
        act->setChecked(t.id == m_player->videoTrack());
    }
    vtrack->setEnabled(!vtrack->isEmpty());
    video->addAction(m_actSnapshot);
    video->addAction(theme().icon("wand", a), tr("Video Effects…"), this,
                     [this] { quick()->openAt(m_controls->settingsButton(), QuickSettings::VideoTab); });

    // Audio
    QMenu *audio = menu->addMenu(theme().icon("audio", a), tr("Audio"));
    QMenu *atrack = audio->addMenu(theme().icon("note", a), tr("Audio Track"));
    for (const auto &t : m_player->audioTracks()) {
        QAction *act = atrack->addAction(t.name, this, [this, id = t.id] { m_player->setAudioTrack(id); });
        act->setCheckable(true);
        act->setChecked(t.id == m_player->audioTrack());
    }
    atrack->setEnabled(!atrack->isEmpty());
    audio->addAction(m_actMute);
    audio->addAction(theme().icon("volume", a), tr("Volume Up") + "\t↑",
                     [this] { m_player->setVolume(m_player->volume() + prefs().integer("controls/volumeStep")); });
    audio->addAction(theme().icon("volume-low", a), tr("Volume Down") + "\t↓",
                     [this] { m_player->setVolume(m_player->volume() - prefs().integer("controls/volumeStep")); });
    QAction *eq = audio->addAction(theme().icon("eq", a), tr("Equalizer"), this, [] {
        fx().d().eqEnabled = !fx().data().eqEnabled;
        fx().commit(Effects::Equalizer);
    });
    eq->setCheckable(true);
    eq->setChecked(fx().data().eqEnabled);
    audio->addAction(theme().icon("wand", a), tr("Audio Effects…"), this,
                     [this] { quick()->openAt(m_controls->audioButton(), QuickSettings::AudioTab); });

    // Subtitle
    QMenu *subs = menu->addMenu(theme().icon("subtitles", a), tr("Subtitle"));
    QMenu *strack = subs->addMenu(theme().icon("subtitles", a), tr("Subtitle Track"));
    for (const auto &t : m_player->subtitleTracks()) {
        QAction *act = strack->addAction(t.name, this, [this, id = t.id] { m_player->setSubtitleTrack(id); });
        act->setCheckable(true);
        act->setChecked(t.id == m_player->subtitleTrack());
    }
    strack->setEnabled(!strack->isEmpty());
    subs->addAction(theme().icon("file", a), tr("Add Subtitle File…"), this, &MainWindow::openSubtitle);
    subs->addAction(theme().icon("globe", a), tr("Download Subtitles…"), this, [this] { subtitles()->open(); })
        ->setEnabled(m_player->hasMedia());
    subs->addAction(theme().icon("settings", a), tr("Subtitle Settings…"), this,
                    [this] { quick()->openAt(m_controls->subtitleButton(), QuickSettings::SubtitlesTab); });

    // More settings
    QMenu *more = menu->addMenu(theme().icon("settings", a), tr("More Settings"));
    more->addAction(m_actSettings);
    QMenu *themeMenu = more->addMenu(theme().icon("eye", a), tr("Theme"));
    const QStringList modes = Theme::modeNames();
    for (int i = 0; i < modes.size(); ++i) {
        QAction *act = themeMenu->addAction(modes[i], this, [i] { Theme::pick(Theme::Mode(i)); });
        act->setCheckable(true);
        act->setChecked(theme().mode() == i);
    }
    QMenu *accent = more->addMenu(theme().icon("tune", a), tr("Accent Color"));
    const auto colors = Theme::accentChoices();
    const auto names = Theme::accentNames();
    for (int i = 0; i < colors.size(); ++i) {
        QPixmap swatch(40, 40);
        swatch.fill(colors[i]);
        QAction *act = accent->addAction(QIcon(swatch), names[i], this, [i] { Theme::pickAccent(i); });
        act->setCheckable(true);
        act->setChecked(theme().accentIndex() == i);
    }
    more->addAction(m_actSidebar);
    more->addAction(m_actLibrary);

    // Playlist
    QMenu *playlist = menu->addMenu(theme().icon("playlist", a), tr("Playlist"));
    playlist->addAction(theme().icon("queue", a), tr("Show Play Queue"), this, [this] { openPlayerPanel(PlayerPanel::QueueTab); });
    playlist->addAction(theme().icon("playlist", a), tr("Show Playlists"), this, [this] { openSidePanel(Section::Playlists); });
    if (!m_current.isEmpty()) {
        QMenu *addTo = playlist->addMenu(theme().icon("plus", a), tr("Add Current to Playlist"));
        for (const QString &name : library().playlistNames())
            addTo->addAction(name, this, [this, name] {
                library().addToPlaylist(name, {m_current});
                showNotice(tr("Added to “%1”").arg(name), {}, {}, 1800);
            });
        if (!library().playlistNames().isEmpty())
            addTo->addSeparator();
        addTo->addAction(tr("New Playlist…"), this, [this] {
            bool ok = false;
            const QString name = QInputDialog::getText(this, tr("Create playlist"), tr("Playlist name:"),
                                                       QLineEdit::Normal, tr("New playlist"), &ok);
            if (ok)
                library().addToPlaylist(library().createPlaylist(name), {m_current});
        });
    }
    QAction *save = playlist->addAction(theme().icon("check", a), tr("Save Queue as Playlist…"), this, [this] {
        bool ok = false;
        const QString name = QInputDialog::getText(this, tr("Save queue"), tr("Playlist name:"), QLineEdit::Normal,
                                                   tr("Queue"), &ok);
        if (ok)
            library().addToPlaylist(library().createPlaylist(name), m_queue);
    });
    save->setEnabled(!m_queue.isEmpty());

    // Open media
    QMenu *open = menu->addMenu(theme().icon("open-media", a), tr("Open Media"));
    addOpenEntries(open);

    menu->addAction(m_actQuit);
    return menu;
}

// ---------------------------------------------------------------------------
// Window behaviour

bool MainWindow::eventFilter(QObject *obj, QEvent *event)
{
    if ((obj == m_videoArea && event->type() == QEvent::Resize) ||
        (obj == m_controls && (event->type() == QEvent::Show || event->type() == QEvent::Hide)) ||
        (obj == m_title && (event->type() == QEvent::Show || event->type() == QEvent::Hide)))
        QMetaObject::invokeMethod(this, &MainWindow::placeVideoOverlays, Qt::QueuedConnection);
    // A keyboard shortcut is about to run: let its message say which key it was.
    if (event->type() == QEvent::Shortcut && qobject_cast<QAction *>(obj) && prefs().flag("osd/showKeys")) {
        m_toast->setKeyHint(static_cast<QShortcutEvent *>(event)->key().toString(QKeySequence::NativeText));
        QTimer::singleShot(0, this, [this] { m_toast->setKeyHint({}); });
    }
    // Edge resizing for the frameless window.
    if (m_cursorOverridden && (isMaximized() || isFullScreen() || event->type() == QEvent::WindowDeactivate))
        restoreResizeCursor();
    if ((event->type() == QEvent::MouseButtonPress || event->type() == QEvent::MouseMove) && !isMaximized() &&
        !isFullScreen() && obj->isWidgetType() && static_cast<QWidget *>(obj)->window() == this) {
        auto *me = static_cast<QMouseEvent *>(event);
        const QPoint p = mapFromGlobal(me->globalPosition().toPoint());
        Qt::Edges edges;
        if (p.x() <= kResizeBorder)
            edges |= Qt::LeftEdge;
        if (p.x() >= width() - kResizeBorder)
            edges |= Qt::RightEdge;
        if (p.y() <= kResizeBorder)
            edges |= Qt::TopEdge;
        if (p.y() >= height() - kResizeBorder)
            edges |= Qt::BottomEdge;
        if (event->type() == QEvent::MouseButtonPress && me->button() == Qt::LeftButton && edges && windowHandle()) {
            restoreResizeCursor();
            windowHandle()->startSystemResize(edges);
            return true;
        }
        if (event->type() == QEvent::MouseMove && !(me->buttons() & Qt::LeftButton)) {
            Qt::CursorShape shape = Qt::ArrowCursor;
            if ((edges & Qt::LeftEdge && edges & Qt::TopEdge) || (edges & Qt::RightEdge && edges & Qt::BottomEdge))
                shape = Qt::SizeFDiagCursor;
            else if ((edges & Qt::RightEdge && edges & Qt::TopEdge) || (edges & Qt::LeftEdge && edges & Qt::BottomEdge))
                shape = Qt::SizeBDiagCursor;
            else if (edges & (Qt::LeftEdge | Qt::RightEdge))
                shape = Qt::SizeHorCursor;
            else if (edges & (Qt::TopEdge | Qt::BottomEdge))
                shape = Qt::SizeVerCursor;
            if (edges && !m_cursorOverridden) {
                QApplication::setOverrideCursor(shape);
                m_cursorOverridden = true;
                m_cursorShape = shape;
            } else if (edges && m_cursorOverridden && shape != m_cursorShape) {
                QApplication::changeOverrideCursor(shape);
                m_cursorShape = shape;
            } else if (!edges && m_cursorOverridden) {
                restoreResizeCursor();
            }
        }
    }
    if (event->type() == QEvent::Leave && obj == this) {
        restoreResizeCursor();
        if (m_fullscreen || m_pip) {
            m_nearTop = false;
            m_nearBottom = false;
            if (!m_awayTimer.isActive())
                m_awayTimer.start();
        }
    }
    if (event->type() == QEvent::MouseMove && (m_fullscreen || m_pip) && obj->isWidgetType() &&
        static_cast<QWidget *>(obj)->window() == this)
        overlayHover(m_videoArea->mapFromGlobal(static_cast<QMouseEvent *>(event)->globalPosition().toPoint()));
    return QMainWindow::eventFilter(obj, event);
}

void MainWindow::changeEvent(QEvent *e)
{
    if (e->type() == QEvent::WindowStateChange) {
        m_title->setMaximized(isMaximized());
        if (isMinimized()) {
            if (prefs().flag("ui/pauseOnMinimize") && m_player->isPlaying())
                m_player->pause();
            Thumbnailer::trimScaledCache();
        }
        if (m_video)
            m_video->updateAnimTimer();
        if (m_timeline)
            m_timeline->updateTick();
        if (!isFullScreen() && m_fullscreen)
            setFullscreen(false); // left fullscreen through the compositor
        else if (isFullScreen() && !m_fullscreen)
            setFullscreen(true); // entered fullscreen through the compositor
    }
    QMainWindow::changeEvent(e);
}

void MainWindow::saveSession()
{
    QSettings s;
    s.setValue("session/queue", m_queue);
    s.setValue("session/index", m_index);
    s.setValue("session/time", Disc::isDiscLocation(m_current) ? 0 : m_player->time());
}

void MainWindow::restoreSession()
{
    QSettings s;
    const QStringList queue = s.value("session/queue").toStringList();
    const int index = s.value("session/index", -1).toInt();
    if (queue.isEmpty() || index < 0 || index >= queue.size() || !m_queue.isEmpty())
        return;
    m_queue = queue;
    m_index = index;
    m_current = queue.at(index);
    const qint64 startMs = Disc::isDiscLocation(m_current) ? 0 : s.value("session/time").toLongLong();
    m_player->open(m_current, startMs, true);
    updateQueueViews();
}

void MainWindow::closeEvent(QCloseEvent *e)
{
    savePosition();
    saveSession();
    QSettings s;
    const QByteArray geom = (m_fullscreen && !m_normalGeometry.isEmpty()) ? m_normalGeometry
                            : (m_pip && !m_pipRestore.isEmpty())          ? m_pipRestore
                                                                          : saveGeometry();
    if (m_fullscreen)
        setFullscreen(false);
    s.setValue("window/geometry", geom);
    if (m_inhibitCookie) {
        QDBusMessage msg = QDBusMessage::createMethodCall(
            QStringLiteral("org.freedesktop.ScreenSaver"), QStringLiteral("/org/freedesktop/ScreenSaver"),
            QStringLiteral("org.freedesktop.ScreenSaver"), QStringLiteral("UnInhibit"));
        msg << m_inhibitCookie;
        QDBusConnection::sessionBus().send(msg);
        m_inhibitCookie = 0;
    }
    m_player->stop();
    QMainWindow::closeEvent(e);
}
