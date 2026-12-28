// EntryDelegate: paints the grid tiles, list rows and details rows, and answers
// the questions the view asks about their geometry (which button is under the
// mouse, how tall is this row, where do the columns sit).

#include "libraryview.h"
#include "librarydetails.h"
#include "libraryroles.h"
#include "netfeeds.h"
#include "prefs.h"
#include "theme.h"
#include "widgets.h"

#include <QPainter>
#include <QPainterPath>


// ---------------------------------------------------------------------------
// EntryDelegate

static QString iconForKind(EntryKind k)
{
    switch (k) {
    case EntryKind::Folder: return "folder";
    case EntryKind::Video: return "film";
    case EntryKind::Audio: return "note";
    case EntryKind::Playlist: return "playlist";
    case EntryKind::Stream: return "stream";
    case EntryKind::Action: return "plus";
    case EntryKind::Category: return "song";
    case EntryKind::Group: return "album";
    }
    return "file";
}

bool EntryDelegate::hasTileButtons(const QModelIndex &index)
{
    const auto kind = EntryKind(index.data(KindRole).toInt());
    return kind == EntryKind::Group || kind == EntryKind::Playlist;
}

QRectF EntryDelegate::tileButtonRect(const QRect &itemRect, TileButton b) const
{
    // Same thumbnail rectangle as paint().
    const QRectF cell = QRectF(itemRect).adjusted(0, 0, -20, 0);
    const QRectF thumb(cell.left(), cell.top(), cell.width(), square ? cell.width() : cell.width() * 9.0 / 16.0);
    const double d = qBound(28.0, thumb.width() * 0.19, 44.0), m = qMax(8.0, d * 0.25);
    const double y = thumb.bottom() - m - d;
    return b == PlayButton ? QRectF(thumb.left() + m, y, d, d) : QRectF(thumb.right() - m - d, y, d, d);
}

EntryDelegate::TileButton EntryDelegate::tileButtonAt(const QRect &itemRect, const QModelIndex &index,
                                                      const QPoint &pos) const
{
    if (!grid || !hasTileButtons(index))
        return NoButton;
    for (TileButton b : {PlayButton, MoreButton}) {
        const QRectF r = tileButtonRect(itemRect, b);
        const QPointF d = QPointF(pos) - r.center();
        if (d.x() * d.x() + d.y() * d.y() <= (r.width() / 2 + 2) * (r.width() / 2 + 2))
            return b;
    }
    return NoButton;
}

// The music queue's sizes: a two-line row, and the titles above sections.
namespace {
constexpr int kQueueRow = 58, kRecentTitle = 46, kNowTitle = 40, kNextTitle = 46, kNextFrom = 20, kSectionGap = 18;
// The "Music" / "Videos" title above the first row of each kind on Home and Recent.
constexpr int kMediaGroupHeader = 30;

struct QueueTitles {
    bool recent = false, now = false, next = false;
    bool gap = false; // a divider above, after an earlier section
};

QueueTitles queueTitles(const EntryDelegate::MusicQueue &q, const QModelIndex &index)
{
    QueueTitles t;
    if (!q.on)
        return t;
    const int order = index.data(OrderRole).toInt();
    t.recent = q.current > 0 && (q.recentFolded ? order == q.current : order == 0);
    t.now = order == q.current;
    t.next = order == q.current + 1;
    t.gap = (t.now || t.next) && (index.row() > 0 || t.recent);
    return t;
}

QString trackCount(int n)
{
    return n == 1 ? QObject::tr("1 track") : QObject::tr("%1 tracks").arg(n);
}
} // namespace

int EntryDelegate::mediaGroupHeader(const QModelIndex &index) const
{
    if (!groupMedia)
        return 0;
    const auto kind = EntryKind(index.data(KindRole).toInt());
    if (kind != EntryKind::Audio && kind != EntryKind::Video)
        return 0; // folders, categories and actions don't start a group
    // Whether any row of the same kind comes before this one: the first one
    // carries the title. The list is ordered music first, then videos, so
    // reaching the other kind means this is the start of its own group.
    for (int row = index.row() - 1; row >= 0; --row) {
        const EntryKind above = EntryKind(index.sibling(row, index.column()).data(KindRole).toInt());
        if (above == kind)
            return 0;
        if (above == EntryKind::Audio || above == EntryKind::Video)
            break;
    }
    return kMediaGroupHeader;
}

int EntryDelegate::queueHeaderHeight(const QModelIndex &index) const
{
    const QueueTitles t = queueTitles(musicQueue, index);
    return (t.recent ? kRecentTitle : 0) + (t.gap ? kSectionGap : 0) + (t.now ? kNowTitle : 0) +
           (t.next ? kNextTitle + (musicQueue.nextAlbum.isEmpty() ? 0 : kNextFrom) : 0);
}

bool EntryDelegate::onRecentTitle(const QRect &itemRect, const QModelIndex &index, const QPoint &pos) const
{
    if (!queueTitles(musicQueue, index).recent)
        return false;
    return QRect(itemRect.left(), itemRect.top(), itemRect.width(), kRecentTitle).contains(pos);
}

QSize EntryDelegate::sizeHint(const QStyleOptionViewItem &, const QModelIndex &index) const
{
    if (index.data(AnchorRole).isValid()) // an open album's songs: as set
        return index.data(Qt::SizeHintRole).toSize();
    if (!grid && musicQueue.on)
        return QSize(200, kQueueRow + queueHeaderHeight(index));
    // Without a fixed grid (an album's songs are open), a hair narrower so
    // the row wraps where the grid did.
    return grid ? tileSize - QSize(freeLayout ? 4 : 0, 0) : QSize(200, 44 + mediaGroupHeader(index));
}

void EntryDelegate::paintQueueRow(QPainter *p, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    const Palette &c = theme().pal();
    const MusicQueue &q = musicQueue;
    const QueueTitles t = queueTitles(q, index);
    const int order = index.data(OrderRole).toInt();
    const bool shuffle = prefs().flag("playback/shuffle");
    const qreal dpr = p->device()->devicePixelRatioF();
    p->save();
    p->setRenderHint(QPainter::Antialiasing);
    p->setRenderHint(QPainter::SmoothPixmapTransform);

    QFont titleFont = option.font;
    titleFont.setPixelSize(17);
    titleFont.setWeight(QFont::DemiBold);
    QFont small = option.font;
    small.setPixelSize(13);
    const QRect full = option.rect;
    int y = full.top();

    if (t.recent) {
        const QRect band(full.left() + 4, y, full.width() - 8, kRecentTitle);
        p->setFont(titleFont);
        p->setPen(c.textDim);
        p->drawText(band, Qt::AlignVCenter | Qt::AlignLeft, shuffle ? QObject::tr("Earlier in the Queue")
                                                                     : QObject::tr("Recently Played"));
        const QRect chevron(band.right() - 18, band.center().y() - 8, 16, 16);
        p->drawPixmap(chevron.topLeft(), theme().pixmap(q.recentFolded ? "chevron-down" : "chevron-up", c.textMuted, 16, dpr));
        p->setFont(small);
        p->setPen(c.textMuted);
        p->drawText(band.adjusted(0, 0, -28, 0), Qt::AlignVCenter | Qt::AlignRight, trackCount(q.current));
        y += kRecentTitle;
    }
    if (t.gap) {
        p->setPen(QPen(c.border, 1));
        p->drawLine(QPointF(full.left() + 4, y + kSectionGap / 2 + 0.5), QPointF(full.right() - 4, y + kSectionGap / 2 + 0.5));
        y += kSectionGap;
    }
    if (t.now) {
        p->setFont(titleFont);
        p->setPen(c.text);
        p->drawText(QRect(full.left() + 4, y, full.width() - 8, kNowTitle), Qt::AlignVCenter | Qt::AlignLeft,
                    QObject::tr("Now Playing"));
        y += kNowTitle;
    }
    if (t.next) {
        const int h = kNextTitle + (q.nextAlbum.isEmpty() ? 0 : kNextFrom);
        QRect band(full.left() + 4, y, full.width() - 8, h);
        // The album's cover on the right, when everything next comes from it.
        if (!q.nextCover.isEmpty() && !q.nextAlbum.isEmpty()) {
            const QPixmap cover = Thumbnailer::instance().get(q.nextCover);
            if (!cover.isNull()) {
                const QRectF tile(band.right() - 40, band.center().y() - 20, 40, 40);
                QPainterPath clip;
                clip.addRoundedRect(tile, 4, 4);
                p->save();
                p->setClipPath(clip);
                p->drawPixmap(tile.topLeft(), Thumbnailer::scaled(cover, tile.size().toSize(), dpr, Qt::KeepAspectRatioByExpanding));
                p->restore();
                band.setRight(band.right() - 52);
            }
        }
        QString right;
        if (!shuffle && q.current + 2 <= q.total)
            right = QObject::tr("%1 of %2").arg(q.current + 2).arg(q.total);
        p->setFont(small);
        p->setPen(c.textMuted);
        const int rw = right.isEmpty() ? 0 : QFontMetrics(small).horizontalAdvance(right) + 12;
        const QRect top(band.left(), band.top() + (q.nextAlbum.isEmpty() ? 0 : 4), band.width(), kNextTitle - (q.nextAlbum.isEmpty() ? 0 : 4));
        if (!right.isEmpty())
            p->drawText(top, Qt::AlignVCenter | Qt::AlignRight, right);
        p->setFont(titleFont);
        p->setPen(c.text);
        p->drawText(top.adjusted(0, 0, -rw, 0), Qt::AlignVCenter | Qt::AlignLeft,
                    QFontMetrics(titleFont).elidedText(shuffle ? QObject::tr("Also in the Queue") : QObject::tr("Playing Next"),
                                                       Qt::ElideRight, top.width() - rw));
        if (!q.nextAlbum.isEmpty()) {
            QFont from = option.font;
            from.setPixelSize(14);
            p->setFont(from);
            p->setPen(c.textMuted);
            const QRect line(band.left(), top.bottom() - 10, band.width(), kNextFrom + 6);
            p->drawText(line, Qt::AlignVCenter | Qt::AlignLeft,
                        QFontMetrics(from).elidedText(QObject::tr("From %1").arg(q.nextAlbum), Qt::ElideRight, line.width()));
        }
        y += h;
    }

    // The track itself.
    const QRectF r(full.left(), y + 2, full.width(), kQueueRow - 4);
    const bool current = order == q.current;
    const bool earlier = q.current >= 0 && order < q.current;
    const bool later = order > q.current;
    const bool hover = option.state & QStyle::State_MouseOver;
    const bool selected = option.state & QStyle::State_Selected;
    if (current || hover || selected) {
        p->setPen(Qt::NoPen);
        p->setBrush(selected ? c.selected : c.hover);
        p->drawRoundedRect(r, 8, 8);
    }
    double x = r.left() + 8;
    if (later && !shuffle) { // its place in the queue
        QFont nf = small;
        nf.setFeature(QFont::Tag("tnum"), 1);
        p->setFont(nf);
        p->setPen(c.textMuted);
        p->drawText(QRectF(x - 4, r.top(), 26, r.height()), Qt::AlignVCenter | Qt::AlignRight, QString::number(order + 1));
        x += 30;
    }
    const QRectF tile(x, r.center().y() - 20, 40, 40);
    const QPixmap cover = EntryKind(index.data(KindRole).toInt()) == EntryKind::Audio ? thumbnail(index) : QPixmap();
    if (!cover.isNull()) {
        QPainterPath clip;
        clip.addRoundedRect(tile, 4, 4);
        p->save();
        p->setClipPath(clip);
        p->drawPixmap(tile.topLeft(), Thumbnailer::scaled(cover, tile.size().toSize(), dpr, Qt::KeepAspectRatioByExpanding));
        p->restore();
    } else {
        QColor bg = theme().accent();
        bg.setAlpha(theme().isDark() ? 46 : 36);
        p->setPen(Qt::NoPen);
        p->setBrush(bg);
        p->drawRoundedRect(tile, 4, 4);
        const QString icon = EntryKind(index.data(KindRole).toInt()) == EntryKind::Audio ? QString("song")
                                                                                           : iconForKind(EntryKind(index.data(KindRole).toInt()));
        p->drawPixmap(QPointF(tile.center().x() - 10, tile.center().y() - 10), theme().pixmap(icon, theme().accent(), 20, dpr));
    }
    const QRectF text(tile.right() + 14, r.top(), r.right() - tile.right() - 26, r.height());
    QStringList by;
    for (int role : {int(ArtistRole), int(AlbumRole)})
        if (!index.data(role).toString().isEmpty())
            by << index.data(role).toString();
    const QString sub = by.join(QString(" – "));
    QFont f = option.font;
    f.setPixelSize(14);
    p->setFont(f);
    p->setPen(earlier ? c.textDim : c.text);
    const QRectF titleRect = sub.isEmpty() ? text : QRectF(text.left(), text.center().y() - 20, text.width(), 20);
    p->drawText(titleRect, Qt::AlignLeft | (sub.isEmpty() ? Qt::AlignVCenter : Qt::AlignBottom),
                QFontMetrics(f).elidedText(index.data(Qt::DisplayRole).toString(), Qt::ElideRight, int(text.width())));
    if (!sub.isEmpty()) {
        p->setFont(small);
        p->setPen(c.textMuted);
        p->drawText(QRectF(text.left(), text.center().y() + 2, text.width(), 18), Qt::AlignLeft | Qt::AlignTop,
                    QFontMetrics(small).elidedText(sub, Qt::ElideRight, int(text.width())));
    }
    p->restore();
}

static bool isWebImage(const QString &s)
{
    return s.startsWith("https://") || s.startsWith("http://");
}

QPixmap EntryDelegate::thumbnail(const QModelIndex &index) const
{
    const QString thumb = index.data(ThumbRole).toString();
    const QString src = thumb.isEmpty() ? index.data(PathRole).toString() : thumb;
    if (isWebImage(src))
        return EntryKind(index.data(KindRole).toInt()) == EntryKind::Stream && thumb.isEmpty()
                   ? QPixmap() // a stream's own address isn't a picture
                   : NetFeeds::instance().image(src);
    if (!src.startsWith('/'))
        return {}; // network lists, actions
    return Thumbnailer::instance().get(src);
}

QString EntryDelegate::columnTitle(Column c)
{
    switch (c) {
    case Column::Name: return QObject::tr("Name");
    case Column::Artist: return QObject::tr("Artist");
    case Column::Album: return QObject::tr("Album");
    case Column::Year: return QObject::tr("Year");
    case Column::Duration: return QObject::tr("Length");
    case Column::Size: return QObject::tr("Size");
    case Column::Modified: return QObject::tr("Modified");
    case Column::Progress: return QObject::tr("Progress");
    case Column::Songs: return QObject::tr("Songs");
    case Column::Detail: return QObject::tr("Details");
    }
    return {};
}

QList<QPair<Column, QRectF>> EntryDelegate::columnRects(const QRectF &row) const
{
    if (columns.isEmpty())
        return {};
    if (m_cachedCols == columns && qFuzzyCompare(m_cachedRowLeft, row.left()) &&
        qFuzzyCompare(m_cachedRowWidth, row.width())) {
        QList<QPair<Column, QRectF>> out = m_cachedColRects;
        for (auto &pair : out) {
            pair.second.setTop(row.top());
            pair.second.setHeight(row.height());
        }
        return out;
    }
    auto fixedWidth = [](Column c) {
        switch (c) {
        case Column::Year: return 56;
        case Column::Duration: return 72;
        case Column::Size: return 84;
        case Column::Modified: return 150;
        case Column::Progress: return 118;
        case Column::Songs: return 84;
        default: return 0; // shares what's left
        }
    };
    auto weight = [](Column c) { return c == Column::Name ? 3.0 : 2.0; };
    const double gap = 14;
    double fixed = 0, weights = 0;
    for (Column c : columns) {
        fixed += fixedWidth(c);
        weights += fixedWidth(c) ? 0 : weight(c);
    }
    const double inner = row.width() - 12; // a little room on the right
    const double flexible = qMax(80.0, inner - fixed - gap * (columns.size() - 1));
    QList<QPair<Column, QRectF>> out;
    out.reserve(columns.size());
    double x = row.left();
    for (Column c : columns) {
        const double w = fixedWidth(c) ? fixedWidth(c) : flexible * weight(c) / qMax(1.0, weights);
        out << qMakePair(c, QRectF(x, row.top(), w, row.height()));
        x += w + gap;
    }
    m_cachedCols = columns;
    m_cachedRowLeft = row.left();
    m_cachedRowWidth = row.width();
    m_cachedColRects = out;
    return out;
}

void EntryDelegate::paint(QPainter *p, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    const Palette &c = theme().pal();
    const auto kind = EntryKind(index.data(KindRole).toInt());
    const QString path = index.data(PathRole).toString();
    const QString name = index.data(Qt::DisplayRole).toString();
    const bool hover = option.state & QStyle::State_MouseOver;
    const bool selected = option.state & QStyle::State_Selected;
    const bool current = index.data(Qt::UserRole + 50).toBool();
    if (index.data(AnchorRole).isValid())
        return; // an open album's songs: a widget of their own
    if (!grid && musicQueue.on) {
        paintQueueRow(p, option, index);
        return;
    }
    // Only videos are "watched"; music just plays.
    const double progress = kind == EntryKind::Video ? library().progress(path) : 0.0;
    const bool watched = progress >= 0.95;

    p->save();
    p->setRenderHint(QPainter::Antialiasing);
    p->setRenderHint(QPainter::SmoothPixmapTransform);

    if (!grid) {
        const int band = mediaGroupHeader(index);
        if (band > 0) {
            QFont hf = option.font;
            hf.setPixelSize(14);
            hf.setWeight(QFont::DemiBold);
            p->setFont(hf);
            p->setPen(c.textDim);
            const QRectF title(option.rect.left() + 12, option.rect.top(), option.rect.width() - 24, band);
            p->drawText(title, Qt::AlignBottom | Qt::AlignLeft,
                        kind == EntryKind::Audio ? QObject::tr("Music") : QObject::tr("Videos"));
        }
        const QRectF r = QRectF(option.rect).adjusted(0, 1 + band, 0, -1);
        if (hover || selected) {
            p->setPen(Qt::NoPen);
            p->setBrush(selected ? c.selected : c.hover);
            p->drawRoundedRect(r, 6, 6);
        }
        const QColor iconColor = current ? theme().accent() : c.textDim;
        const QString iconName = index.data(IconRole).toString().isEmpty() ? iconForKind(kind) : index.data(IconRole).toString();
        const qreal dpr = p->device()->devicePixelRatioF();
        QPixmap cover;
        if (kind == EntryKind::Audio || kind == EntryKind::Group || isWebImage(index.data(ThumbRole).toString()))
            cover = thumbnail(index);
        const QRectF tile(r.left() + 4, r.center().y() - 15, 30, 30);
        if (!cover.isNull()) {
            // Small cover, cropped to a square.
            QPainterPath clip;
            clip.addRoundedRect(tile, 4, 4);
            p->save();
            p->setClipPath(clip);
            p->drawPixmap(tile.topLeft(), Thumbnailer::scaled(cover, tile.size().toSize(), dpr, Qt::KeepAspectRatioByExpanding));
            p->restore();
            if (current) {
                p->setPen(QPen(theme().accent(), 1.5));
                p->setBrush(Qt::NoBrush);
                p->drawRoundedRect(tile.adjusted(0.5, 0.5, -0.5, -0.5), 4, 4);
            }
        } else if (kind == EntryKind::Audio || kind == EntryKind::Group) {
            // No cover: an accent-tinted tile, like Listen Again on Home.
            QColor bg = theme().accent();
            bg.setAlpha(theme().isDark() ? 46 : 36);
            p->setPen(Qt::NoPen);
            p->setBrush(bg);
            p->drawRoundedRect(tile, 4, 4);
            p->drawPixmap(QPointF(tile.center().x() - 9, tile.center().y() - 9),
                          theme().pixmap(kind == EntryKind::Audio ? "song" : iconName, theme().accent(), 18, dpr));
        } else {
            p->drawPixmap(QPointF(r.left() + 9, r.center().y() - 10), theme().pixmap(iconName, iconColor, 20, dpr));
        }
        QFont f = option.font;
        f.setPixelSize(14);
        p->setFont(f);
        QColor textColor = current ? theme().accent() : (kind == EntryKind::Action ? c.textDim : c.text);
        if (watched && !current)
            textColor = c.textDim;
        p->setPen(textColor);
        QRectF textRect = r.adjusted(42, 0, -12, 0);
        const auto cols = columnRects(r.adjusted(4, 0, 0, 0));
        if (!cols.isEmpty())
            textRect.setRight(cols.first().second.right());
        QString right = cols.isEmpty() ? index.data(DetailRole).toString() : QString();
        if (cols.isEmpty() && right.isEmpty() && kind == EntryKind::Video) {
            if (progress > 0.01 && !watched)
                right = QString("%1%").arg(int(progress * 100));
            else if (watched)
                right = QObject::tr("Watched");
        }
        if (!right.isEmpty()) {
            QFont sf = f;
            sf.setPixelSize(12);
            const int rw = QFontMetrics(sf).horizontalAdvance(right) + 6;
            p->setFont(sf);
            p->setPen(c.textMuted);
            p->drawText(textRect, Qt::AlignVCenter | Qt::AlignRight, right);
            textRect.setRight(textRect.right() - rw - 8);
            p->setFont(f);
            p->setPen(textColor);
        }
        p->drawText(textRect, Qt::AlignVCenter | Qt::AlignLeft,
                    QFontMetrics(f).elidedText(name, Qt::ElideRight, int(textRect.width())));
        if (cols.size() > 1)
            paintDetails(p, option.font, index, cols, progress);
        p->restore();
        return;
    }

    // Grid tile: 16:9 thumbnail + name underneath.
    const QRectF cell = QRectF(option.rect).adjusted(0, 0, -20, 0);
    const QRectF thumb(cell.left(), cell.top(), cell.width(), square ? cell.width() : cell.width() * 9.0 / 16.0);
    if (selected) { // a tinted backdrop behind the whole tile, name included
        p->setPen(Qt::NoPen);
        p->setBrush(c.selected);
        p->drawRoundedRect(QRectF(cell.left(), cell.top(), cell.width(), option.rect.height() - 4), 6, 6);
    }
    QPainterPath clip;
    clip.addRoundedRect(thumb, 6, 6);
    p->setClipPath(clip);
    p->fillRect(thumb, kind == EntryKind::Video ? QColor(0, 0, 0) : (theme().isDark() ? theme().tone(QColor(0x1c, 0x1c, 0x1c)) : c.surface));

    const QPixmap pm = kind == EntryKind::Action || kind == EntryKind::Category ? QPixmap() : thumbnail(index);
    if (!pm.isNull() && isWebImage(index.data(ThumbRole).toString())) {
        // Station logos and podcast artwork: the whole picture, centred.
        const QSizeF box = thumb.size() * (kind == EntryKind::Stream ? 0.62 : 1.0);
        const QPixmap fit = Thumbnailer::scaled(pm, box.toSize(), p->device()->devicePixelRatioF(), Qt::KeepAspectRatio);
        const QSizeF fs = fit.deviceIndependentSize();
        p->drawPixmap(QPointF(thumb.center().x() - fs.width() / 2, thumb.center().y() - fs.height() / 2), fit);
    } else if (!pm.isNull()) {
        if (kind == EntryKind::Folder && !square && pm.height() > pm.width() * 1.15) {
            // Portrait box art (movie/TV posters) in a 16:9 Videos tile: fit the full poster
            // centered instead of cropping off the top and bottom title.
            const QPixmap fit = Thumbnailer::scaled(pm, thumb.size().toSize(), p->device()->devicePixelRatioF(),
                                                    Qt::KeepAspectRatio);
            const QSizeF fs = fit.deviceIndependentSize();
            p->drawPixmap(QPointF(thumb.center().x() - fs.width() / 2, thumb.center().y() - fs.height() / 2), fit);
        } else {
            // Cover the tile (crop to fill).
            const QPixmap cover = Thumbnailer::scaled(pm, thumb.size().toSize(), p->device()->devicePixelRatioF(),
                                                      Qt::KeepAspectRatioByExpanding);
            p->drawPixmap(thumb.topLeft(), cover);
        }
    } else {
        const int s = qMin(48, int(thumb.height() / 3));
        const QColor ic = kind == EntryKind::Action ? c.textDim : c.textMuted;
        const QString iconName = index.data(IconRole).toString().isEmpty() ? iconForKind(kind) : index.data(IconRole).toString();
        p->drawPixmap(QPointF(thumb.center().x() - s / 2.0, thumb.center().y() - s / 2.0),
                      theme().pixmap(iconName, ic, s, p->device()->devicePixelRatioF()));
    }
    if (hover) {
        p->fillRect(thumb, QColor(255, 255, 255, 18));
        if (kind == EntryKind::Video || kind == EntryKind::Audio || kind == EntryKind::Stream) {
            const QRectF circle(thumb.center().x() - 24, thumb.center().y() - 24, 48, 48);
            p->setPen(Qt::NoPen);
            p->setBrush(QColor(0, 0, 0, 150));
            p->drawEllipse(circle);
            p->drawPixmap(QPointF(circle.center().x() - 10, circle.center().y() - 11),
                          theme().pixmap("play-fill", QColor(0xf0, 0xf0, 0xf0), 22, p->device()->devicePixelRatioF()));
        } else if (hasTileButtons(index)) {
            // Play (bottom left) and ⋯ (bottom right), lighter under the pointer.
            const qreal dpr = p->device()->devicePixelRatioF();
            const TileButton under = tileButtonAt(option.rect, index, mouse);
            for (TileButton b : {PlayButton, MoreButton}) {
                const QRectF r = tileButtonRect(option.rect, b);
                p->setPen(QPen(QColor(255, 255, 255, under == b ? 70 : 30), 1));
                p->setBrush(under == b ? QColor(48, 48, 48, 235) : QColor(20, 20, 20, 205));
                p->drawEllipse(r.adjusted(0.5, 0.5, -0.5, -0.5));
                const int s = int(r.width() * 0.46);
                // The triangle's weight sits left of its box: nudge it right.
                const double nudge = b == PlayButton ? r.width() * 0.04 : 0;
                p->drawPixmap(QPointF(r.center().x() - s / 2.0 + nudge, r.center().y() - s / 2.0),
                              theme().pixmap(b == PlayButton ? "play-fill" : "more", QColor(0xf4, 0xf4, 0xf4), s, dpr));
            }
        }
    }
    if (progress > 0.01) {
        const QRectF bar(thumb.left() + 3, thumb.bottom() - 4, (thumb.width() - 6) * progress, 3);
        p->setPen(Qt::NoPen);
        p->setBrush(theme().accent());
        p->drawRoundedRect(bar, 1.5, 1.5);
    }
    if (current) {
        p->setClipping(false);
        p->setPen(QPen(theme().accent(), 2));
        p->setBrush(Qt::NoBrush);
        p->drawRoundedRect(thumb.adjusted(1, 1, -1, -1), 6, 6);
    }
    p->setClipping(false);
    if (selected) { // check badge in the corner
        const QRectF badge(thumb.left() + 8, thumb.top() + 8, 24, 24);
        p->setPen(QPen(QColor(0, 0, 0, 90), 1));
        p->setBrush(theme().accent());
        p->drawEllipse(badge);
        p->drawPixmap(QPointF(badge.left() + 3, badge.top() + 3),
                      theme().pixmap("check", QColor(0xff, 0xff, 0xff), 18, p->device()->devicePixelRatioF()));
    }

    QFont f = option.font;
    f.setPixelSize(15);
    p->setFont(f);
    p->setPen(current ? theme().accent() : (watched ? c.textMuted : c.text));
    const QRectF textRect(cell.left(), thumb.bottom() + (square ? 8 : 10), cell.width(), 24);
    p->drawText(textRect, Qt::AlignLeft | Qt::AlignVCenter,
                QFontMetrics(f).elidedText(name, square ? Qt::ElideRight : Qt::ElideMiddle, int(textRect.width())));
    const QString detail = index.data(DetailRole).toString();
    if (square && !detail.isEmpty()) {
        QFont df = option.font;
        df.setPixelSize(13);
        p->setFont(df);
        p->setPen(c.textMuted);
        const QRectF detailRect(cell.left(), textRect.bottom(), cell.width(), 20);
        p->drawText(detailRect, Qt::AlignLeft | Qt::AlignVCenter,
                    QFontMetrics(df).elidedText(detail, Qt::ElideRight, int(detailRect.width())));
    }
    p->restore();
}

// The columns after the name in a details row.
void EntryDelegate::paintDetails(QPainter *p, const QFont &baseFont, const QModelIndex &index,
                                 const QList<QPair<Column, QRectF>> &cols, double progress) const
{
    const Palette &c = theme().pal();
    const auto kind = EntryKind(index.data(KindRole).toInt());
    const bool media = kind == EntryKind::Video || kind == EntryKind::Audio;
    QFont f = baseFont;
    f.setPixelSize(13);
    p->setFont(f);
    const QFontMetrics fm(f);
    // Avoid constructing/tearing down a QLocale twice per row on every paint.
    const QLocale loc;
    for (int i = 1; i < cols.size(); ++i) {
        const auto [col, rect] = cols.at(i);
        QString text;
        Qt::Alignment align = Qt::AlignLeft;
        switch (col) {
        case Column::Artist: text = index.data(ArtistRole).toString(); break;
        case Column::Album: text = index.data(AlbumRole).toString(); break;
        case Column::Year:
            text = index.data(YearRole).toInt() > 0 ? QString::number(index.data(YearRole).toInt()) : QString();
            align = Qt::AlignRight;
            break;
        case Column::Duration: {
            const qint64 ms = lengthOf(index);
            if (ms > 0) {
                const qint64 sec = (ms + 500) / 1000;
                text = sec >= 3600 ? QString("%1:%2:%3").arg(sec / 3600).arg(sec / 60 % 60, 2, 10, QChar('0')).arg(sec % 60, 2, 10, QChar('0'))
                                   : QString("%1:%2").arg(sec / 60).arg(sec % 60, 2, 10, QChar('0'));
            }
            align = Qt::AlignRight;
            break;
        }
        case Column::Size:
            if (media && index.data(SizeRole).toLongLong() > 0)
                text = loc.formattedDataSize(index.data(SizeRole).toLongLong(), 1);
            align = Qt::AlignRight;
            break;
        case Column::Modified:
            if (index.data(DateRole).toDateTime().isValid())
                text = loc.toString(index.data(DateRole).toDateTime(), QLocale::ShortFormat);
            break;
        case Column::Progress: {
            if (kind != EntryKind::Video)
                break;
            if (progress >= 0.95) {
                text = QObject::tr("Watched");
            } else if (progress > 0.01) {
                const QRectF track(rect.left(), rect.center().y() - 2, 64, 4);
                p->setPen(Qt::NoPen);
                p->setBrush(c.hover);
                p->drawRoundedRect(track, 2, 2);
                p->setBrush(theme().accent());
                p->drawRoundedRect(QRectF(track.left(), track.top(), track.width() * progress, track.height()), 2, 2);
                p->setPen(c.textMuted);
                p->drawText(rect.adjusted(72, 0, 0, 0), Qt::AlignVCenter | Qt::AlignLeft,
                            QString("%1%").arg(int(progress * 100)));
            }
            break;
        }
        case Column::Songs: // "Artist · 1990 · 12 songs" → "12 songs"
            text = index.data(DetailRole).toString().section(QString(" · "), -1);
            break;
        case Column::Detail: text = index.data(DetailRole).toString(); break;
        case Column::Name: break;
        }
        if (text.isEmpty())
            continue;
        p->setPen(c.textMuted);
        p->drawText(rect, Qt::AlignVCenter | align, fm.elidedText(text, Qt::ElideRight, int(rect.width())));
    }
}

// Column titles above the details view; a click sorts by that column.

