#pragma once

// The column headings above the details view. Header-only: it paints itself from
// the delegate's column layout, so the two cannot disagree about where a column
// starts.

#include <QListView>
#include <QMouseEvent>
#include <QPainter>
#include <QWidget>
#include <functional>

#include "libraryview.h"
#include "theme.h"

class DetailsHeader : public QWidget {
public:
    DetailsHeader(EntryDelegate *delegate, QListView *view, QWidget *parent)
        : QWidget(parent), m_delegate(delegate), m_view(view)
    {
        setFixedHeight(34);
        setCursor(Qt::PointingHandCursor);
    }
    std::function<void(Column)> clicked;
    Column sorted = Column::Name;
    bool sortedDesc = false;
    bool hasSort = false;

protected:
    QRectF rowRect() const
    {
        // Same horizontal extent as the rows inside the view.
        const QPoint origin = m_view->viewport()->mapTo(parentWidget(), QPoint(0, 0)) - pos();
        return QRectF(origin.x() + 4, 0, m_view->viewport()->width() - 4, height());
    }
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const Palette &c = theme().pal();
        QFont f = font();
        f.setPixelSize(12);
        f.setWeight(QFont::DemiBold);
        p.setFont(f);
        const auto cols = m_delegate->columnRects(rowRect());
        for (int i = 0; i < cols.size(); ++i) {
            auto [col, rect] = cols.at(i);
            if (i == 0)
                rect.setLeft(rect.left() + 38); // over the names, past the icons
            const bool right = col == Column::Year || col == Column::Duration || col == Column::Size;
            const bool active = hasSort && col == sorted;
            p.setPen(active ? c.text : c.textMuted);
            const QString title = EntryDelegate::columnTitle(col);
            p.drawText(rect, Qt::AlignVCenter | (right ? Qt::AlignRight : Qt::AlignLeft), title);
            if (active) {
                const int tw = QFontMetrics(f).horizontalAdvance(title);
                const double x = right ? rect.right() - tw - 14 : rect.left() + tw + 4;
                p.drawPixmap(QPointF(x, rect.center().y() - 6),
                             theme().pixmap(sortedDesc ? "chevron-down" : "chevron-up", c.text, 12, devicePixelRatioF()));
            }
        }
        p.setPen(QPen(c.border, 1));
        p.drawLine(QPointF(0, height() - 0.5), QPointF(width(), height() - 0.5));
    }
    void mousePressEvent(QMouseEvent *e) override
    {
        for (const auto &[col, rect] : m_delegate->columnRects(rowRect()))
            if (e->position().x() >= rect.left() - 7 && e->position().x() <= rect.right() + 7) {
                if (clicked)
                    clicked(col);
                return;
            }
    }

private:
    EntryDelegate *m_delegate;
    QListView *m_view;
};
