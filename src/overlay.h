#pragma once

#include <QSize>
#include <QWidget>

// The frame every in-window overlay shares: it covers its window with a dimmed
// backdrop, centres a panel of at most maxSize inside it, follows the window's
// resizes, and goes away on Escape or on a click outside the panel.
//
// A subclass builds the panel's contents (m_panel is already a styled widget
// with the panel look) and says what going away means by overriding dismiss().
class Overlay : public QWidget {
    Q_OBJECT
public:
    explicit Overlay(QWidget *window, const QSize &maxSize);

    // Put the panel in place, show the overlay and give it the keyboard.
    void open();
    // Hide, and hand the keyboard back to the window. Overridden where going
    // away also means stopping work (a subtitle search still in flight).
    virtual void dismiss();

protected:
    void layoutPanel();
    bool eventFilter(QObject *obj, QEvent *event) override;
    void paintEvent(QPaintEvent *) override;
    void mousePressEvent(QMouseEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;

    QWidget *m_panel = nullptr;
    QSize m_max;
};
