// Where the window is built: the widget tree (buildUi) and the actions every
// menu and shortcut shares (createActions). Split from mainwindow.cpp because
// building the window and running playback have nothing to do with each other.

#include "mainwindow.h"
#include "drives.h"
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
#include <QAbstractItemView>
#include <QListView>
#include <QListWidget>
#include "chrome.h"
#include "effects.h"
#include "filedialogs.h"
#include "library.h"
#include "player.h"
#include "mpris.h"
#include "prefs.h"
#include "quicksettings.h"
#include "settingsdialog.h"
#include "opensubtitles.h"
#include "subtitleoverlay.h"
#include "theme.h"
#include "updatecheck.h"
#include "version.h"
#include "videowidget.h"
#include "widgets.h"

#include <QAction>
#include <QActionGroup>
#include <QClipboard>
#include <QElapsedTimer>
#include <QSaveFile>
#include <QTextStream>
#include <QUrl>
#include <QApplication>
#include <QCloseEvent>
#include <QDBusInterface>
#include <QDBusReply>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QDragEnterEvent>
#include <QFileInfo>
#include <QPushButton>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QMenu>
#include <QPainter>
#include <QMessageBox>
#include <QMimeData>
#include <QSettings>
#include <QShortcutEvent>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QVBoxLayout>
#include <QWindow>
#include <random>
#include <vlc/vlc.h>


// UI construction

void MainWindow::buildUi()
{
    auto *root = new QWidget(this);
    root->setObjectName("Root");
    root->setAttribute(Qt::WA_StyledBackground);
    setCentralWidget(root);
    m_rootLayout = new QVBoxLayout(root);
    m_rootLayout->setContentsMargins(0, 0, 0, 0);
    m_rootLayout->setSpacing(0);

    m_title = new TitleBar(root);
    m_rootLayout->addWidget(m_title);

    auto *body = new QWidget(root);
    auto *bodyLay = new QHBoxLayout(body);
    bodyLay->setContentsMargins(0, 0, 0, 0);
    bodyLay->setSpacing(0);

    m_rail = new NavBar(false, body);
    m_navHolder = new QWidget(body);
    m_navHolder->setObjectName("Root");
    auto *navLay = new QVBoxLayout(m_navHolder);
    navLay->setContentsMargins(8, 8, 0, 8);
    m_nav = new NavBar(true, m_navHolder);
    navLay->addWidget(m_nav);

    m_side = new LibraryView(LibraryView::Compact, body);
    m_side->setFixedWidth(392);
    m_library = new LibraryView(LibraryView::Full, body);

    m_videoArea = new QWidget(body);
    m_videoArea->setObjectName("VideoArea");
    m_videoArea->setAttribute(Qt::WA_StyledBackground);
    auto *videoLay = new QVBoxLayout(m_videoArea);
    videoLay->setContentsMargins(0, 0, 0, 0);
    m_video = new VideoWidget(m_player, m_videoArea);
    videoLay->addWidget(m_video);
    m_toast = new Toast(m_videoArea);
    // Update notices go over the whole window (the library or the player).
    m_updateToast = new Toast(this);
    m_updateToast->setBottomMargin(96);
    connect(&UpdateCheck::instance(), &UpdateCheck::finished, this,
            [this](bool newer, const QString &version, const QString &page, const QString &, bool manual) {
                if (!newer || manual)
                    return;
                m_updateToast->raise();
                if (UpdateCheck::canSelfUpdate() && !UpdateCheck::instance().appImageUrl().isEmpty()) {
                    m_updateToast->showAt(Toast::Bottom, tr("Konos %1 is out.").arg(version), tr("Update Now"), [this] {
                        m_updateToast->showAt(Toast::Bottom, tr("Downloading the update…"), {}, {}, 600000);
                        UpdateCheck::instance().installUpdate();
                    }, 20000);
                    return;
                }
                m_updateToast->showAt(Toast::Bottom,
                                      UpdateCheck::updatedByPacman()
                                          ? tr("Konos %1 is out. Update with: sudo pacman -Syu").arg(version)
                                          : tr("Konos %1 is out.").arg(version),
                                      tr("What's New"), [page] {
                                          const QUrl u(page);
                                          if (u.isValid() && (u.scheme() == "https" || u.scheme() == "http"))
                                              QDesktopServices::openUrl(u);
                                      }, 15000);
            });
    connect(&UpdateCheck::instance(), &UpdateCheck::progress, this, [this](int percent) {
        m_updateToast->showAt(Toast::Bottom, tr("Downloading the update… %1%").arg(percent), {}, {}, 600000);
    });
    connect(&UpdateCheck::instance(), &UpdateCheck::installed, this, [this](bool ok, const QString &error) {
        m_updateToast->raise();
        if (ok)
            m_updateToast->showAt(Toast::Bottom, tr("Update installed. It starts the next time you open Konos."), {}, {}, 10000);
        else
            m_updateToast->showAt(Toast::Bottom, error, {}, {}, 10000);
    });
    if (qEnvironmentVariableIsEmpty("KONOS_SCRIPT")) // not during scripted test runs
        QTimer::singleShot(5000, this, [] { UpdateCheck::instance().checkAutomatically(); });
    m_timeline = new SubtitleTimeline(m_player, m_videoArea);
    m_timeline->hide();
    m_infoCard = new MediaInfoCard(m_player, m_videoArea);
    m_infoCard->hide();
    m_videoArea->installEventFilter(this);

    m_content = new QStackedWidget(body);
    m_content->setObjectName("Content");
    m_content->addWidget(m_library);
    m_content->addWidget(m_videoArea);

    m_panel = new PlayerPanel(m_player, body);
    m_panel->setFixedWidth(392);

    m_mini = new MiniPlayer(m_player, m_library);
    connect(m_mini, &MiniPlayer::expandRequested, this, &MainWindow::showPlayer);
    connect(m_mini, &MiniPlayer::closeRequested, this, [this] {
        m_miniDismissed = true;
        updateMiniPlayer();
    });
    m_libraryQueue = prefs().flag("ui/libraryQueue");

    bodyLay->addWidget(m_rail);
    bodyLay->addWidget(m_navHolder);
    bodyLay->addWidget(m_side);
    bodyLay->addWidget(m_content, 1);
    bodyLay->addWidget(m_panel);
    m_rootLayout->addWidget(body, 1);

    m_controls = new ControlBar(m_player, root);
    m_rootLayout->addWidget(m_controls);

    // QuickSettings, SettingsOverlay and SubtitleOverlay are built lazily on first open.

    // --- wiring ---
    connect(m_title, &TitleBar::menuRequested, this, [this](const QPoint &pos) {
        QMenu *menu = buildMainMenu();
        menu->exec(pos);
        menu->deleteLater();
    });
    connect(m_title, &TitleBar::sidebarToggled, this, &MainWindow::toggleSidebar);
    connect(m_title, &TitleBar::locationClicked, this, [this] { showLibrary(m_side->section()); });
    connect(m_title, &TitleBar::minimizeRequested, this, &QWidget::showMinimized);
    connect(m_title, &TitleBar::maximizeRequested, this, [this] { isMaximized() ? showNormal() : showMaximized(); });
    connect(m_title, &TitleBar::fullscreenRequested, this, [this] { setFullscreen(!m_fullscreen); });
    connect(m_title, &TitleBar::pipRequested, this, [this] { setPip(!m_pip); });
    connect(m_title, &TitleBar::closeRequested, this, &QWidget::close);

    // The bar is beside the player too, where a section means "browse it over
    // there" rather than "leave the player".
    connect(m_nav, &NavBar::sectionClicked, this, [this](Section section) {
        // Beside the player a section browses in the panel — except Home, which
        // is a screen of its own and always goes there.
        if (m_view == View::Player && section != Section::Home)
            openSidePanel(section);
        else
            showLibrary(section);
    });
    // Videos' views live in its own fold in the bar; picking one opens it.
    connect(m_nav, &NavBar::videoViewClicked, this, [this](const QString &view) {
        if (m_view == View::Player) {
            m_side->showVideos(view);
            m_sidePanel = true;
            m_sidePanelDismissed = false;
            m_sidebar = true;
            updateLayout();
            return;
        }
        m_library->showVideos(view);
        setView(View::Library);
    });
    connect(m_nav, &NavBar::discClicked, this, [this] {
        const QList<Disc::Drive> discs = Drives::insertedVideoDiscs();
        if (discs.isEmpty())
            return;
        if (discs.size() == 1) {
            playDisc(discs.first());
            return;
        }
        QMenu menu(this);
        for (const Disc::Drive &d : discs)
            menu.addAction(theme().icon("disc", theme().accent()), d.name(), this, [this, d] { playDisc(d); });
        menu.exec(QCursor::pos());
    });
    // Music's views live in its own fold in the bar; picking one opens it.
    connect(m_nav, &NavBar::musicViewClicked, this, [this](const QString &view) {
        if (m_view == View::Player) { // browse it beside the cover
            m_side->showMusic(view);
            m_sidePanel = true;
            m_sidePanelDismissed = false;
            m_sidebar = true;
            updateLayout();
            return;
        }
        m_library->showMusic(view);
        setView(View::Library);
    });
    connect(m_nav, &NavBar::pinClicked, this, [this](const Library::Pin &pin) {
        m_library->openPin(pin);
        if (pin.kind != "file")
            setView(View::Library);
    });
    connect(m_rail, &NavBar::pinClicked, this, [this](const Library::Pin &pin) {
        if (pin.kind == "file") {
            m_side->openPin(pin);
            return;
        }
        openSidePanel(Section::Home); // opens the panel; the pin then picks what it shows
        m_side->openPin(pin);
    });
    connect(m_rail, &NavBar::sectionClicked, this, &MainWindow::openSidePanel);
    auto addMenu = [this](const QPoint &pos) {
        QMenu menu(this);
        const QColor a = theme().accent();
        menu.addAction(theme().icon("open-media", a), tr("Open file…"), this, &MainWindow::openFiles);
        menu.addAction(theme().icon("folder", a), tr("Open folder…"), this, &MainWindow::openFolder);
        menu.addAction(theme().icon("globe", a), tr("Open network stream…"), this, &MainWindow::openNetwork);
        addDiscEntries(&menu);
        menu.addSeparator();
        menu.addAction(theme().icon("plus", a), tr("Add library folder…"), this, [this] {
            const QString dir = FileDialogs::existingDirectory(this, tr("Add library folder"));
            if (dir.isEmpty())
                return;
            const bool music = QMessageBox::question(this, tr("Add library folder"),
                                                     tr("Is “%1” a music folder?").arg(QFileInfo(dir).fileName()),
                                                     QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
            const QString key = music ? "library/musicFolders" : "library/videoFolders";
            QStringList folders = prefs().list(key);
            if (!folders.contains(dir))
                prefs().set(key, folders << dir);
        });
        menu.exec(pos);
    };
    connect(m_nav, &NavBar::addClicked, this, addMenu);
    connect(m_rail, &NavBar::addClicked, this, addMenu);

    for (LibraryView *lv : {m_library, m_side, m_panel->queue()}) {
        connect(lv, &LibraryView::playRequested, this, &MainWindow::playItems);
        connect(lv, &LibraryView::playFromRequested, this, &MainWindow::playFrom);
        connect(lv, &LibraryView::enqueueRequested, this, &MainWindow::enqueue);
        connect(lv, &LibraryView::enqueueAndPlayRequested, this, [this](const QStringList &items) {
            const QStringList expanded = library().expand(items);
            if (expanded.isEmpty())
                return;
            const int at = int(m_queue.size());
            m_queue << expanded;
            m_shuffleHistory.clear();
            playIndex(at);
            showPlayer();
            updateQueueViews();
        });
        connect(lv, &LibraryView::playNextRequested, this, [this, lv](const QStringList &items) {
            emit lv->queueInsertRequested(items, m_index + 1); // at the end when nothing follows
        });
        connect(lv, &LibraryView::queueJumpRequested, this, &MainWindow::playIndex);
        connect(lv, &LibraryView::queueRemoveRequested, this, [this](int i) {
            if (i < 0 || i >= m_queue.size())
                return;
            m_queue.removeAt(i);
            if (i < m_index)
                --m_index;
            else if (i == m_index) {
                if (m_queue.isEmpty()) {
                    m_index = -1;
                    m_player->stop();
                } else {
                    playIndex(qMin(i, int(m_queue.size()) - 1));
                    return;
                }
            }
            updateQueueViews();
        });
        connect(lv, &LibraryView::queueClearRequested, this, [this] {
            savePosition();
            m_queue.clear();
            m_index = -1;
            m_player->stop();
            updateQueueViews();
        });
        connect(lv, &LibraryView::openNetworkRequested, this, &MainWindow::openNetwork);
        connect(lv, &LibraryView::infoRequested, this,
                [this](const QString &location) { (new MediaInfoOverlay(location, this))->open(); });
        connect(lv, &LibraryView::addFilesRequested, this, [this] {
            const QStringList files = FileDialogs::openFiles(
                this, tr("Add to queue"), QStandardPaths::writableLocation(QStandardPaths::MoviesLocation),
                FileDialogs::mediaFilter(true));
            if (!files.isEmpty())
                enqueue(files);
        });
        connect(lv, &LibraryView::queueMoveRequested, this, [this](QList<int> rows, int at) {
            // Rebuild the order: the moved rows go, as a block, where position `at` was.
            const int n = int(m_queue.size());
            rows.erase(std::remove_if(rows.begin(), rows.end(), [n](int r) { return r < 0 || r >= n; }), rows.end());
            std::sort(rows.begin(), rows.end());
            rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
            if (rows.isEmpty())
                return;
            QList<int> order;
            for (int i = 0; i <= n; ++i) {
                if (i == qBound(0, at, n))
                    order << rows;
                if (i < n && !rows.contains(i))
                    order << i;
            }
            QStringList moved;
            for (int i : order)
                moved << m_queue.at(i);
            if (moved == m_queue)
                return;
            m_queue = moved;
            m_index = int(order.indexOf(m_index));
            m_shuffleHistory.clear();
            updateQueueViews();
        });
        connect(lv, &LibraryView::queueRemoveRowsRequested, this, [this](QList<int> rows) {
            std::sort(rows.begin(), rows.end(), std::greater<int>());
            rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
            bool removedCurrent = false;
            for (int i : rows) {
                if (i < 0 || i >= m_queue.size())
                    continue;
                m_queue.removeAt(i);
                if (i < m_index)
                    --m_index;
                else if (i == m_index)
                    removedCurrent = true;
            }
            m_shuffleHistory.clear();
            if (removedCurrent) {
                // Carry on with whatever now sits where the playing item was.
                const int next = qMin(m_index, int(m_queue.size()) - 1);
                if (next < 0) {
                    m_index = -1;
                    m_player->stop();
                } else {
                    playIndex(next);
                    updateQueueViews();
                    return;
                }
            }
            updateQueueViews();
        });
        connect(lv, &LibraryView::queueInsertRequested, this, [this](const QStringList &items, int at) {
            if (m_queue.isEmpty() || at < 0 || at >= m_queue.size()) {
                enqueue(items);
                return;
            }
            const QStringList expanded = library().expand(items);
            if (expanded.isEmpty())
                return;
            for (int i = 0; i < expanded.size(); ++i)
                m_queue.insert(at + i, expanded.at(i));
            if (at <= m_index)
                m_index += int(expanded.size());
            m_shuffleHistory.clear();
            m_toast->show(expanded.size() == 1 ? tr("Added 1 item to the queue")
                                               : tr("Added %1 items to the queue").arg(expanded.size()), {}, {}, 1800);
            updateQueueViews();
        });
        connect(lv, &LibraryView::addFolderRequested, this, [this, lv] {
            const QString dir = FileDialogs::existingDirectory(this, tr("Add library folder"));
            if (dir.isEmpty())
                return;
            const QString key = lv->section() == Section::Music ? "library/musicFolders" : "library/videoFolders";
            QStringList folders = prefs().list(key);
            if (!folders.contains(dir))
                prefs().set(key, folders << dir);
        });
        connect(lv, &LibraryView::filesRemoved, this, [this](const QStringList &paths) {
            if (paths.isEmpty())
                return;
            QSet<QString> drop;
            for (const QString &p : paths) {
                drop.insert(p);
                drop.insert(QDir::cleanPath(p));
            }
            auto matches = [&drop](const QString &p) { return !p.isEmpty() && (drop.contains(p) || drop.contains(QDir::cleanPath(p))); };
            bool stopCurrent = matches(m_current) || matches(m_player->location());
            bool queueChanged = false;
            for (int i = int(m_queue.size()) - 1; i >= 0; --i) {
                if (!matches(m_queue.at(i)))
                    continue;
                m_queue.removeAt(i);
                queueChanged = true;
                if (i < m_index)
                    --m_index;
                else if (i == m_index)
                    stopCurrent = true;
            }
            if (queueChanged)
                m_shuffleHistory.clear();
            if (stopCurrent) {
                m_index = -1;
                m_current.clear();
                m_player->stop();
                m_library->setNowPlaying({});
                m_side->setNowPlaying({});
            }
            if (queueChanged || stopCurrent)
                updateQueueViews();
        });
        connect(lv, &LibraryView::statusMessage, this, [this](const QString &text) {
            if (text.isEmpty() || !m_updateToast)
                return;
            m_updateToast->raise();
            m_updateToast->showAt(Toast::Bottom, text, {}, {}, 3000);
        });
    }
    connect(m_side, &LibraryView::popOutRequested, this, [this] {
        showLibrary(m_side->section());
    });
    connect(m_side, &LibraryView::sectionShown, this, [this](Section s) {
        m_rail->setCurrent(s, m_sidePanel);
        m_title->setLocation(s);
    });
    connect(m_library, &LibraryView::sectionShown, this, [this](Section s) {
        m_nav->setCurrent(s);
        m_nav->setMusicView(s == Section::Music ? m_library->musicView() : QString());
    });

    connect(m_controls, &ControlBar::previousClicked, this, &MainWindow::previous);
    connect(m_controls, &ControlBar::nextClicked, this, [this] { next(true); });
    connect(m_controls, &ControlBar::audioClicked, this,
            [this] { quick()->openAt(m_controls->audioButton(), QuickSettings::AudioTab); });
    connect(m_controls, &ControlBar::subtitlesClicked, this,
            [this] { quick()->openAt(m_controls->subtitleButton(), QuickSettings::SubtitlesTab); });
    connect(m_controls, &ControlBar::settingsClicked, this,
            [this] { quick()->openAt(m_controls->settingsButton(), QuickSettings::PlaybackTab); });
    connect(m_controls, &ControlBar::actionRequested, this, &MainWindow::controlAction);
    auto updateFavorite = [this] {
        m_controls->setFavorite(!m_current.isEmpty() && library().isPinned("file", m_current));
    };
    connect(m_player, &Player::mediaChanged, this, updateFavorite);
    connect(&library(), &Library::pinsChanged, this, updateFavorite);
    connect(m_controls, &ControlBar::queueClicked, this, [this] {
        if (m_view != View::Player) { // the queue beside the library
            m_libraryQueue = !(m_libraryQueue && m_panel->tab() == PlayerPanel::QueueTab);
            m_panel->setTab(PlayerPanel::QueueTab);
            prefs().set("ui/libraryQueue", m_libraryQueue);
            updateLayout();
            return;
        }
        openPlayerPanel(PlayerPanel::QueueTab);
    });
    connect(m_panel, &PlayerPanel::tabChanged, this, [this](PlayerPanel::Tab tab) {
        prefs().set("ui/rightTab", int(tab));
        updateLayout();
    });

    connect(m_video, &VideoWidget::doubleClicked, this, [this] {
        if (m_view != View::Player)
            return;
        switch (prefs().integer("controls/doubleClick")) {
        case 0:
            m_pip ? setPip(false) : setFullscreen(!m_fullscreen);
            break;
        case 1:
            m_player->togglePause();
            break;
        default:
            break;
        }
    });
    connect(m_video, &VideoWidget::clicked, this, [this](const QPoint &pos) {
        if (m_view != View::Player) { // the mini player
            showPlayer();
            return;
        }
        if (m_player->inDiscMenu()) {
            if (const auto p = m_video->framePoint(pos))
                m_player->pointerOnVideo(*p, true);
            return;
        }
        if (prefs().flag("ui/clickPause"))
            m_player->togglePause();
    });
    connect(m_video, &VideoWidget::contextMenuRequested, this, [this](const QPoint &pos) {
        QMenu *menu = buildContextMenu();
        menu->exec(pos);
        menu->deleteLater();
    });
    connect(m_video, &VideoWidget::mouseMoved, this, [this](const QPoint &pos) {
        if (m_view != View::Player)
            return;
        if (m_player->inDiscMenu())
            if (const auto p = m_video->framePoint(pos))
                m_player->pointerOnVideo(*p, false);
    });
    connect(m_video, &VideoWidget::wheelScrolled, this, [this](int delta) {
        const int mode = prefs().integer("controls/wheel");
        const int dir = delta > 0 ? 1 : (delta < 0 ? -1 : 0);
        if (mode == 0)
            m_player->setVolume(m_player->volume() + dir * prefs().integer("controls/volumeStep"));
        else if (mode == 1)
            m_player->seekRelative(dir * prefs().integer("controls/seekStep") * 1000);
    });
    connect(m_video, &VideoWidget::wheelScrolledSideways, this, [this](int delta) {
        const int mode = prefs().integer("controls/hwheel");
        const int dir = delta > 0 ? 1 : (delta < 0 ? -1 : 0);
        if (mode == 0)
            m_player->seekRelative(dir * prefs().integer("controls/seekStep") * 1000);
        else if (mode == 1)
            m_player->setVolume(m_player->volume() + dir * prefs().integer("controls/volumeStep"));
    });
}

void MainWindow::createActions()
{
    // Every shortcut has an id in Shortcuts, which supplies the keys (the
    // user's choice, or the default) and keeps them up to date.
    auto make = [this](const QString &icon, const QString &text, const QString &id, auto slot) {
        auto *a = new QAction(theme().icon(icon, theme().accent()), text, this);
        a->setProperty("iconName", icon);
        Shortcuts::instance().bind(a, id);
        a->setShortcutContext(Qt::WindowShortcut);
        connect(a, &QAction::triggered, this, slot);
        addAction(a);
        return a;
    };
    m_actPlay = make("play", tr("Play"), "play", [this] { m_queue.isEmpty() && !m_player->hasMedia() ? openFiles() : m_player->togglePause(); });
    m_actStop = make("stop", tr("Stop"), "stop", [this] {
        savePosition();
        m_player->stop();
    });
    m_actPrev = make("prev", tr("Previous Item"), "prev", [this] { previous(); });
    m_actNext = make("next", tr("Next Item"), "next", [this] { next(true); });
    m_actRecord = make("record", tr("Record"), "record", [this] { toggleRecording(); });
    m_actHideUi = make("hide-ui", tr("Hide UI"), "hideUi", [this] { setHideUi(!m_hideUi); });
    m_actQuit = make("quit", tr("Quit Konos"), "quit", [this] { close(); });
    m_actFullscreen = make("fullscreen", tr("Fullscreen"), "fullscreen", [this] { setFullscreen(!m_fullscreen); });
    m_actSnapshot = make("camera", tr("Take Snapshot"), "snapshot", [this] { takeSnapshot(); });
    m_actMute = make("mute", tr("Mute"), "mute", [this] {
        m_player->setMuted(!m_player->isMuted());
        m_toast->show(m_player->isMuted() ? tr("Muted") : tr("Sound on"), {}, {}, 1200);
    });
    m_actOpen = make("open-media", tr("Open File…"), "open", [this] { openFile(); });
    m_actOpenMany = make("files", tr("Open Multiple Files…"), "openMany", [this] { openFiles(); });
    m_actOpenDir = make("folder", tr("Open Directory…"), "openDir", [this] { openFolder(); });
    m_actOpenNet = make("stream", tr("Open Network Stream…"), "network", [this] { openNetwork(); });
    m_actDisc = make("disc", tr("Open Disc"), "disc", [this] { openDisc(); });
    m_actCapture = make("capture", tr("Open Capture Device…"), "capture", [this] { openCapture(); });
    m_actClipboard = make("link", tr("Open Location from Clipboard"), "clipboard", [this] { openClipboard(); });
    m_actSavePlaylist = make("save-down", tr("Save Playlist to File…"), "savePlaylist", [this] { savePlaylistFile(); });
    m_actConvert = make("convert", tr("Convert / Save…"), "convert", [this] { openConvert({}); });
    m_actStream = make("upload", tr("Stream…"), "stream", [this] { openStream(); });
    m_actShortcuts = make("keyboard", tr("Keyboard Shortcuts"), "shortcuts", [this] { showShortcuts(); });
    m_actAbout = make("info", tr("About Konos"), "about", [this] { (new AboutOverlay(this))->open(); });
    m_actSettings = make("settings", tr("Settings"), "settings", [this] { settings()->open(); });
    m_actSidebar = make("sidebar", tr("Toggle Sidebar"), "sidebar", [this] {
        if (m_view == View::Player)
            toggleSidebar();
    });
    m_actLibrary = make("videos", tr("Library / Player"), "library", [this] {
        if (m_view == View::Library)
            showPlayer();
        else
            showLibrary(m_library->section());
    });

    // Shortcuts without a menu entry.
    auto key = [this](const QString &id, auto slot) {
        auto *a = new QAction(this);
        Shortcuts::instance().bind(a, id);
        a->setShortcutContext(Qt::WindowShortcut);
        connect(a, &QAction::triggered, this, slot);
        addAction(a);
    };
    key("bookmark", [this] {
        if (!m_player->hasMedia())
            return;
        m_panel->addBookmark();
        m_toast->show(tr("Bookmark added"), {}, {}, 1500);
    });
    key("escape", [this] {
        for (Overlay *overlay : findChildren<Overlay *>()) {
            if (overlay->isVisible()) {
                overlay->dismiss();
                return;
            }
        }
        if (m_quick && m_quick->isVisible())
            m_quick->hide();
        else if (m_fullscreen)
            setFullscreen(false);
        else if (m_pip)
            setPip(false);
        else if (m_hideUi)
            setHideUi(false);
    });
    // In a DVD menu the arrow keys and Enter move between the disc's buttons.
    // Seeking says how far it went (and, via the key hint, which key did it).
    auto seekBy = [this](int seconds) {
        if (!m_player->hasMedia())
            return;
        m_player->seekRelative(qint64(seconds) * 1000);
        const QString amount = qAbs(seconds) >= 60 && qAbs(seconds) % 60 == 0 ? tr("%1 min").arg(qAbs(seconds) / 60)
                                                                               : tr("%1 s").arg(qAbs(seconds));
        m_toast->show(seconds > 0 ? tr("Forward %1").arg(amount) : tr("Back %1").arg(amount), {}, {}, 900);
    };
    key("seekFwd", [this, seekBy] {
        m_player->inDiscMenu() ? m_player->navigate(Player::Nav::Right) : seekBy(prefs().integer("controls/seekStep"));
    });
    key("seekBack", [this, seekBy] {
        m_player->inDiscMenu() ? m_player->navigate(Player::Nav::Left) : seekBy(-prefs().integer("controls/seekStep"));
    });
    key("jumpFwd", [seekBy] { seekBy(60); });
    key("jumpBack", [seekBy] { seekBy(-60); });
    // VLC's keys for cycling the aspect ratio, subtitle track and audio track.
    key("aspect", [this] { cycleAspect(); });
    auto cycleTrack = [this](bool subtitles) {
        const QList<Player::Track> tracks = subtitles ? m_player->subtitleTracks() : m_player->audioTracks();
        if (tracks.size() < 2) {
            m_toast->show(subtitles ? tr("No subtitles") : tr("No other audio tracks"), {}, {}, 1400);
            return;
        }
        const int current = subtitles ? m_player->subtitleTrack() : m_player->audioTrack();
        int at = 0;
        for (int i = 0; i < tracks.size(); ++i)
            if (tracks[i].id == current)
                at = i;
        const Player::Track next = tracks[(at + 1) % tracks.size()];
        subtitles ? m_player->setSubtitleTrack(next.id) : m_player->setAudioTrack(next.id);
        const QString name = next.id < 0 ? tr("Off") : next.name;
        m_toast->show(subtitles ? tr("Subtitles: %1").arg(name) : tr("Audio: %1").arg(name), {}, {}, 1600);
    };
    key("subTrack", [cycleTrack] { cycleTrack(true); });
    key("audioTrack", [cycleTrack] { cycleTrack(false); });
    key("volUp", [this] {
        m_player->inDiscMenu() ? m_player->navigate(Player::Nav::Up)
                               : m_player->setVolume(m_player->volume() + prefs().integer("controls/volumeStep"));
    });
    key("volDown", [this] {
        m_player->inDiscMenu() ? m_player->navigate(Player::Nav::Down)
                               : m_player->setVolume(m_player->volume() - prefs().integer("controls/volumeStep"));
    });
    // Only enabled while a disc menu is showing, so Enter still reaches text fields otherwise.
    m_actMenuEnter = new QAction(this);
    m_actMenuEnter->setShortcuts({QKeySequence(Qt::Key_Return), QKeySequence(Qt::Key_Enter)});
    m_actMenuEnter->setShortcutContext(Qt::WindowShortcut);
    m_actMenuEnter->setEnabled(false);
    connect(m_actMenuEnter, &QAction::triggered, this, [this] { m_player->navigate(Player::Nav::Activate); });
    addAction(m_actMenuEnter);
    key("faster", [this] { m_player->setRate(m_player->rate() + 0.1f); m_toast->show(tr("Speed %1×").arg(m_player->rate(), 0, 'f', 2), {}, {}, 1200); });
    key("slower", [this] { m_player->setRate(m_player->rate() - 0.1f); m_toast->show(tr("Speed %1×").arg(m_player->rate(), 0, 'f', 2), {}, {}, 1200); });
    key("normalSpeed", [this] { m_player->setRate(1.0f); m_toast->show(tr("Normal speed"), {}, {}, 1200); });
}

QuickSettings *MainWindow::quick()
{
    if (!m_quick) {
        m_quick = new QuickSettings(m_player, m_video, centralWidget());
        m_quick->setSleepMinutes(m_sleepAtEnd ? -1 : m_sleepMinutes);
        connect(m_quick, &QuickSettings::advancedSettingsRequested, this, [this](int tab) {
            static const SettingsOverlay::Page pages[] = {SettingsOverlay::Playback, SettingsOverlay::Video,
                                                          SettingsOverlay::Audio, SettingsOverlay::Subtitles};
            settings()->open(pages[qBound(0, tab, 3)]);
        });
        connect(m_quick, &QuickSettings::snapshotRequested, this, &MainWindow::takeSnapshot);
        connect(m_quick, &QuickSettings::sleepTimerRequested, this, &MainWindow::setSleepTimer);
        connect(m_quick, &QuickSettings::loadSubtitleRequested, this, &MainWindow::openSubtitle);
        connect(m_quick, &QuickSettings::findSubtitlesRequested, this, [this] { subtitles()->open(); });
    }
    return m_quick;
}

SettingsOverlay *MainWindow::settings()
{
    if (!m_settings) {
        m_settings = new SettingsOverlay(m_player, centralWidget());
        connect(m_settings, &SettingsOverlay::openUrlRequested, this, [this](const QString &url) {
            library().addStream(url);
            playItems({url}, 0);
        });
        connect(m_settings, &SettingsOverlay::recordToggled, this, &MainWindow::toggleRecording);
        connect(m_settings, &SettingsOverlay::pluginsRequested, this, [this] {
            m_settings->dismiss();
            (new PluginsOverlay(this))->open();
        });
        connect(m_settings, &SettingsOverlay::shortcutsRequested, this, [this] {
            m_settings->dismiss();
            showShortcuts();
        });
    }
    return m_settings;
}

SubtitleOverlay *MainWindow::subtitles()
{
    if (!m_subtitles) {
        m_subtitles = new SubtitleOverlay(m_player, centralWidget());
        m_subtitles->setQueueProvider([this] { return m_queue; });
        connect(m_subtitles, &SubtitleOverlay::settingsRequested, this,
                [this] { settings()->open(SettingsOverlay::Subtitles); });
        connect(m_subtitles, &SubtitleOverlay::message, this,
                [this](const QString &text) { m_toast->show(text, {}, {}, 1600); });
    }
    return m_subtitles;
}

