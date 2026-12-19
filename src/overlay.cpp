#include "overlay.h"

#include <QEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>

Overlay::Overlay(QWidget *window, const QSize &maxSize) : QWidget(window), m_max(maxSize)
{
    setFocusPolicy(Qt::StrongFocus);
    if (window)
        window->installEventFilter(this); // so a resize re-centres the panel

    m_panel = new QWidget(this);
    m_panel->setObjectName("SettingsPanel");
    m_panel->setAttribute(Qt::WA_StyledBackground);
    hide();
}

void Overlay::open()
{
    layoutPanel();
    show();
    raise();
    // Preserve explicit child focus (e.g. text input in NewPlaylistOverlay).
    if (!focusWidget() || !isAncestorOf(focusWidget()))
        setFocus();
}

void Overlay::dismiss()
{
    hide();
    if (parentWidget())
        parentWidget()->setFocus();
}

void Overlay::layoutPanel()
{
    if (!parentWidget())
        return;
    setGeometry(parentWidget()->rect());
    const int w = qMin(m_max.width(), width() - 60);
    const int h = qMin(m_max.height(), height() - 60);
    m_panel->setGeometry((width() - w) / 2, (height() - h) / 2, w, h);
}

bool Overlay::eventFilter(QObject *obj, QEvent *event)
{
    if (obj == parentWidget() && event->type() == QEvent::Resize && isVisible())
        layoutPanel();
    return QWidget::eventFilter(obj, event);
}

void Overlay::paintEvent(QPaintEvent *)
{
    QPainter(this).fillRect(rect(), QColor(0, 0, 0, 150));
}

void Overlay::mousePressEvent(QMouseEvent *e)
{
    if (!m_panel->geometry().contains(e->position().toPoint()))
        dismiss();
}

void Overlay::keyPressEvent(QKeyEvent *e)
{
    if (e->key() == Qt::Key_Escape) {
        dismiss();
        return;
    }
    QWidget::keyPressEvent(e);
}
