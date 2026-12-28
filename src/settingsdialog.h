#pragma once

#include <QWidget>

#include "overlay.h"

class IconButton;
class Player;
class QLabel;
class QLineEdit;
class QStackedWidget;

// Full settings window shown as an overlay over the main window
// (search + App/Media/System navigation on the left, pages on the right).
class SettingsOverlay : public Overlay {
    Q_OBJECT
public:
    enum Page { General, Interface, Privacy, Controls, Playback, Video, Audio, Subtitles, Library,
                Network, Performance, Recording, Extensions };

    SettingsOverlay(Player *player, QWidget *parent);
    void open(Page page = General);

signals:
    void openUrlRequested(const QString &url);
    void recordToggled();
    void rescanLibraryRequested();
    void shortcutsRequested();
    void pluginsRequested();

private:
    void ensurePage(int page);
    void setPage(int page);
    void filter(const QString &text);
    QWidget *wrap(QWidget *content);

    QWidget *pageGeneral();
    QWidget *pageInterface();
    QWidget *pagePrivacy();
    QWidget *pageControls();
    QWidget *pagePlayback();
    QWidget *pageVideo();
    QWidget *pageAudio();
    QWidget *pageSubtitles();
    QWidget *pageLibrary();
    QWidget *pageNetwork();
    QWidget *pagePerformance();
    QWidget *pageRecording();
    QWidget *pageExtensions();

    Player *m_player;
    QLineEdit *m_search;
    QLabel *m_title;
    QStackedWidget *m_stack;
    QList<IconButton *> m_nav;
    QList<QLabel *> m_groupLabels;
    QStringList m_titles;
    QList<QStringList> m_keywords;
    QList<bool> m_pageBuilt;
    bool m_extensionsLoaded = false;
};
