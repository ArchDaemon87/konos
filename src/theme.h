#pragma once

#include <QColor>
#include <QFileSystemWatcher>
#include <QHash>
#include <QIcon>
#include <QLocalSocket>
#include <QObject>
#include <QPixmap>
#include <QProcess>
#include <QTimer>

// Colour roles used throughout the UI. Values come from the redesign mockups.
struct Palette {
    QColor window;      // main content background
    QColor chrome;      // title bar, nav rail, control bar
    QColor panel;       // side panels / cards
    QColor surface;     // raised elements (dropdowns, buttons)
    QColor hover;       // hover highlight
    QColor selected;    // selected nav item
    QColor input;       // text fields, slider tracks (the near-black wells)
    QColor border;      // hairlines
    QColor text;        // primary text
    QColor textDim;     // secondary text / icons
    QColor textMuted;   // tertiary text
    QColor videoBg;     // behind the video
    QColor knobOff;     // toggle switch knob when off
};

class Theme : public QObject {
    Q_OBJECT
public:
    // Omarchy mode follows the desktop's current theme live and reacts to
    // Hyprland window rounding and shell text-size changes without polling.
    enum Mode { Dark = 0, Light = 1, System = 2, Omarchy = 3 };

    struct OmarchyPalette {
        QHash<QString, QColor> colors;
        bool light = false;
    };

    // Tests construct a standalone Theme with a temp directory, a fake hyprctl,
    // a local Hyprland event socket, and a temp shell.toml path.
    explicit Theme(const QString &omarchyDirectory, QObject *parent = nullptr, const QString &hyprctl = {},
                   const QString &hyprlandEvents = {}, const QString &shellConfigPath = {});
    ~Theme() override;

    static Theme &instance();
    static QList<QColor> accentChoices();
    static QStringList accentNames();
    static QStringList modeNames();

    static OmarchyPalette readOmarchyColors(const QString &path);
    static int readShellTextSize(const QString &userShellPath, const QString &themeShellPath = {});

    // Set and remember the theme mode / accent.
    static void pick(Mode mode);
    static void pickAccent(int index);
    static void loadSaved();

    QColor accent() const;
    // Darkened accent used for slider fills and selected backgrounds.
    QColor accentFill() const;
    // Readable text/icon colour drawn on top of an accent background (WCAG luminance).
    QColor onAccent() const;
    QColor dangerColor() const;
    QColor onDanger() const;
    QColor volumeColor() const;

    int accentIndex() const { return m_accent; }
    void setAccentIndex(int index);

    Mode mode() const { return m_mode; }
    void setMode(Mode mode);
    bool isDark() const;

    const Palette &pal() const;

    // Maps one of the stock greys onto the active palette's background-to-text
    // ramp, so hand-picked shades keep their contrast under an Omarchy theme.
    // Returns the colour unchanged otherwise.
    QColor tone(const QColor &stock) const;

    // The desktop theme's palette, accent, full color map, rounding, and text size.
    const Palette *omarchyPalette() const { return m_omLoaded ? &m_omarchy : nullptr; }
    QColor omarchyAccent() const;
    QColor omarchyColor(const QString &key) const;
    bool omarchyLight() const { return m_omLoaded && !m_omDark; }
    int radius() const { return m_radius; }
    int smallRadius() const { return qMin(4, m_radius); }
    int textSize() const { return m_textSize; }

    QString styleSheet() const;
    // Application palette, for what the style sheet doesn't reach (dialogs, views).
    class QPalette palette() const;

    // Renders one of the built-in line icons in the given colour.
    QIcon icon(const QString &name, const QColor &color = QColor()) const;
    QPixmap pixmap(const QString &name, const QColor &color, int size, qreal dpr = 2.0) const;

    // Paints the Konos mark (play button inside a K-shaped ring).
    static void paintLogo(class QPainter *p, const QRectF &rect);

signals:
    void changed();

private:
    bool omarchyActive() const;
    void loadOmarchy();
    void refreshRounding();
    void updateAccentCache();

    int m_accent = 0;
    Mode m_mode = Dark;
    QColor m_cachedAccent;
    QColor m_cachedAccentFill;
    QColor m_cachedOnAccent;
    Palette m_dark;
    Palette m_light;

    // Omarchy desktop theme, shell text size, and Hyprland rounding.
    QString m_omDir;
    QString m_shellConfig;
    bool m_omLoaded = false;
    bool m_omDark = true;
    QHash<QString, QColor> m_omColors;
    QColor m_omAccent;
    QColor m_omGreen;
    Palette m_omarchy;
    QFileSystemWatcher m_omWatcher;
    QTimer m_omReload;

    QString m_hyprctl;
    bool m_persistRadius = false;
    bool m_eventsConnectedOnce = false;
    int m_radius = 0;
    int m_textSize = 12;
    bool m_roundingAgain = false;
    QProcess m_roundingProcess;
    QTimer m_roundingTimeout;
    QLocalSocket m_events;
    QTimer m_reconnect;
};

inline Theme &theme() { return Theme::instance(); }

// Mix two colours; t = 0 gives a, t = 1 gives b.
QColor mixColor(const QColor &a, const QColor &b, qreal t);
