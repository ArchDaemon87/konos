#include "datafile.h"
#include "musiceditors.h"
#include "artistimages.h"
#include "artsources.h"
#include "filedialogs.h"
#include "library.h"
#include "musicindex.h"
#include "prefs.h"
#include "taglibopen.h"
#include "theme.h"
#include "widgets.h"

#include <QApplication>
#include <QCheckBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QBuffer>
#include <QImage>
#include <QSet>
#include <QSharedPointer>
#include <QStandardPaths>
#include <QThreadPool>
#include <QNetworkReply>
#include <QPushButton>
#include <QTimer>
#include <QTreeWidget>
#include <QCollator>
#include <QRegularExpressionValidator>
#include <QDropEvent>
#include <QMimeData>
#include <QVBoxLayout>
#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>
#include <taglib/tvariant.h>

using Dialog::button;
using Dialog::field;

namespace {


QLabel *caption(const QString &text)
{
    return Dialog::caption(text, false);
}

// "Bathory", "Simon & Garfunkel", "A feat. B" from a MusicBrainz artist-credit.
QString credit(const QJsonArray &credits)
{
    QString out;
    for (const QJsonValue &v : credits)
        out += v.toObject().value("name").toString() + v.toObject().value("joinphrase").toString();
    return out.trimmed();
}

TagLib::String tl(const QString &s) { return TagLib::String(s.toStdString(), TagLib::String::UTF8); }

using ArtSources::musicBrainz;

// "All sources" or one of them, for a picker's search; remembers the choice.
Dropdown *sourcePicker(const QStringList &sources, const QString &prefKey)
{
    auto *d = new Dropdown;
    d->setToolTip(QObject::tr("Where to search. More sources can be switched on in Settings → Library."));
    d->addItem(QObject::tr("All sources"), QString());
    for (const QString &source : sources)
        d->addItem(ArtSources::label(source), source);
    const int i = d->findData(prefs().string(prefKey));
    d->setCurrentIndex(i < 0 ? 0 : i);
    QObject::connect(d, &QComboBox::currentIndexChanged, d,
                     [d, prefKey] { prefs().set(prefKey, d->currentData().toString()); });
    return d;
}

QStringList chosenSources(const Dropdown *picker, const QStringList &all)
{
    const QString one = picker->currentData().toString();
    return one.isEmpty() ? all : QStringList{one};
}

bool isLink(const QString &s) { return s.startsWith("https://") || s.startsWith("http://"); }

// "Or paste a link to a picture" and its button, under a picker's results.
QHBoxLayout *linkRow(QLineEdit *&field, QPushButton *&use)
{
    auto *row = new QHBoxLayout;
    field = Dialog::field(QObject::tr("Or paste a link to a picture (https://…)"));
    use = Dialog::button(QObject::tr("Use Link"));
    use->setEnabled(false);
    QObject::connect(field, &QLineEdit::textChanged, use, [use](const QString &text) { use->setEnabled(isLink(text.trimmed())); });
    row->addWidget(field, 1);
    row->addWidget(use);
    return row;
}

// Loads a grid tile's picture from the first of urls that works (a source's
// small copy, then the full picture). ok: one did.
void loadThumb(QObject *owner, QListWidgetItem *item, QStringList urls, std::function<bool()> stale,
               std::function<void(bool ok)> finished)
{
    while (!urls.isEmpty()) {
        QNetworkReply *reply = ArtSources::get(urls.takeFirst(), 30000);
        if (!reply)
            continue;
        QObject::connect(reply, &QNetworkReply::finished, reply, &QObject::deleteLater);
        QObject::connect(owner, &QObject::destroyed, reply, &QNetworkReply::abort, Qt::QueuedConnection);
        QPointer<QObject> guard(owner);
        QObject::connect(reply, &QNetworkReply::finished, owner, [guard, reply, item, urls, stale, finished] {
            if (!guard || stale())
                return;
            QPixmap pm;
            if (!reply->property("tooBig").toBool() && reply->error() == QNetworkReply::NoError &&
                pm.loadFromData(reply->readAll())) {
                item->setIcon(QIcon(pm));
                finished(true);
            } else if (!urls.isEmpty()) {
                loadThumb(guard, item, urls, stale, finished);
            } else {
                finished(false);
            }
        });
        return;
    }
    finished(false);
}

// Searches each source and adds what it finds to the grid as it arrives,
// each picture showing once its thumbnail has loaded (so links that lead
// nowhere never show). stale: a newer search has started.
void searchSources(QObject *owner, QListWidget *grid, QLabel *status, const QStringList &sources,
                   std::function<bool()> stale, std::function<void(const QString &, ArtSources::Done)> run,
                   const QString &pickText, const QString &noneText)
{
    grid->clear();
    if (sources.isEmpty()) {
        status->setText(noneText);
        return;
    }
    status->setText(sources.size() == 1 ? QObject::tr("Searching %1…").arg(ArtSources::label(sources.first()))
                                        : QObject::tr("Searching %1 sources…").arg(sources.size()));
    QPixmap blank(grid->iconSize());
    blank.fill(theme().tone(QColor(0x22, 0x22, 0x22)));
    auto pending = QSharedPointer<int>::create(int(sources.size()));
    auto thumbs = QSharedPointer<int>::create(0);
    auto errors = QSharedPointer<QStringList>::create();
    auto shown = [grid] {
        int n = 0;
        for (int i = 0; i < grid->count(); ++i)
            n += !grid->item(i)->isHidden();
        return n;
    };
    auto settle = [status, pending, thumbs, errors, shown, pickText, noneText] {
        if (*pending > 0 || *thumbs > 0)
            return;
        if (shown() > 0)
            status->setText(pickText);
        else if (!errors->isEmpty())
            status->setText(errors->join(' '));
        else
            status->setText(noneText);
    };
    for (const QString &source : sources) {
        run(source, [owner, grid, status, stale, blank, pending, thumbs, errors, settle,
                     pickText](const QList<ArtSources::Result> &results, const QString &error) {
            if (stale())
                return;
            --*pending;
            if (!error.isEmpty())
                *errors << error;
            for (const ArtSources::Result &r : results) {
                QStringList about{ArtSources::label(r.source)};
                if (!r.subtitle.isEmpty())
                    about << r.subtitle;
                auto *item = new QListWidgetItem(QIcon(blank), r.title + "\n" + about.join(" · "));
                item->setData(Qt::UserRole, r.full);
                item->setToolTip(item->text());
                grid->addItem(item);
                item->setHidden(true); // (only takes once it's in the list)
                ++*thumbs;
                QStringList urls{r.thumb};
                if (r.full != r.thumb && !r.full.contains("coverartarchive.org/")) // (no "…/front" size games)
                    urls << r.full;
                loadThumb(owner, item, urls, stale, [item, status, thumbs, settle, pickText](bool ok) {
                    if (ok) {
                        item->setHidden(false);
                        status->setText(pickText);
                    }
                    --*thumbs;
                    settle();
                });
            }
            settle();
        });
    }
}

// Edit Metadata's songs. The number, title and artist columns are places on
// the album; the files are what goes in them. Dragging a row onto another
// moves its file there (the files between shift along), so files whose tags
// got mixed up can be lined up with the right titles. Each row keeps its
// file's path in column 3's UserRole.
class TrackTable : public QTreeWidget {
public:
    TrackTable()
    {
        setObjectName("TrackTable");
        setDragEnabled(true);
        setAcceptDrops(true);
        viewport()->setAcceptDrops(true);
        setDragDropMode(QAbstractItemView::InternalMove);
        setDropIndicatorShown(true);
        setSelectionMode(QAbstractItemView::SingleSelection);
    }

    void moveFile(int from, int to)
    {
        const int n = topLevelItemCount();
        if (from == to || from < 0 || to < 0 || from >= n || to >= n)
            return;
        QList<std::pair<QString, QString>> files; // name, path
        for (int i = 0; i < n; ++i)
            files.append({topLevelItem(i)->text(3), topLevelItem(i)->data(3, Qt::UserRole).toString()});
        files.move(from, to);
        setFiles(files);
        setCurrentItem(topLevelItem(to));
    }

    // Files in the order of their names (01 …, 02 …), for files named right but tagged wrong.
    void orderFilesByName()
    {
        QStringList paths;
        for (int i = 0; i < topLevelItemCount(); ++i)
            paths << topLevelItem(i)->data(3, Qt::UserRole).toString();
        QCollator collator;
        collator.setNumericMode(true);
        collator.setCaseSensitivity(Qt::CaseInsensitive);
        std::stable_sort(paths.begin(), paths.end(), [&collator](const QString &a, const QString &b) {
            return collator.compare(QFileInfo(a).fileName(), QFileInfo(b).fileName()) < 0;
        });
        QList<std::pair<QString, QString>> files;
        for (const QString &p : paths)
            files.append({QFileInfo(p).fileName(), p});
        setFiles(files);
    }

protected:
    void dropEvent(QDropEvent *e) override
    {
        // The file moves to the row it's dropped on; the rows themselves stay.
        const QModelIndex at = indexAt(e->position().toPoint());
        const int from = currentIndex().row();
        const int to = at.isValid() ? at.row() : topLevelItemCount() - 1;
        e->setDropAction(Qt::IgnoreAction);
        e->accept();
        stopAutoScroll();
        setState(NoState);
        if (e->mimeData()->hasFormat("application/x-qabstractitemmodeldatalist"))
            moveFile(from, to);
        viewport()->update();
    }

private:
    void setFiles(const QList<std::pair<QString, QString>> &files)
    {
        for (int i = 0; i < files.size() && i < topLevelItemCount(); ++i) {
            QTreeWidgetItem *item = topLevelItem(i);
            item->setText(3, files[i].first);
            item->setToolTip(3, files[i].second);
            item->setData(3, Qt::UserRole, files[i].second);
        }
    }
};

// "Edit Metadata", or "Edit Metadata — 3 albums" for songs from several.
QString editorTitle(const QStringList &tracks)
{
    QSet<QString> keys;
    for (const QString &p : tracks) {
        const MusicIndex::Track *t = musicIndex().track(p);
        keys.insert(t ? MusicIndex::albumKey(t->album, t->displayAlbumArtist()) : p);
    }
    return keys.size() > 1 ? QObject::tr("Edit Metadata — %1 albums").arg(keys.size()) : QObject::tr("Edit Metadata");
}

// The note under editors that write into files.
QWidget *overwriteNote(const QString &text)
{
    auto *w = new QWidget;
    auto *h = new QHBoxLayout(w);
    h->setContentsMargins(0, 0, 0, 0);
    h->setSpacing(8);
    auto *icon = new QLabel;
    icon->setPixmap(theme().pixmap("info", theme().accent(), 16, w->devicePixelRatioF()));
    icon->setAlignment(Qt::AlignTop);
    h->addWidget(icon);
    auto *label = new QLabel(text);
    label->setWordWrap(true);
    h->addWidget(label, 1);
    return w;
}
struct EmbedPlan {
    QSet<QString> vlcCopies;
    QSet<QString> folders;
};

// Collect GUI-thread-only cache paths before handing off TagLib/image work to a worker thread.
EmbedPlan collectEmbedPlan(const QStringList &tracks)
{
    EmbedPlan plan;
    const QString vlcCacheRoot =
        QDir::cleanPath(QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) + "/vlc/art") + "/";
    for (const QString &path : tracks) {
        for (const QString &art : {library().meta(path).art,
                                   musicIndex().track(path) ? musicIndex().track(path)->art : QString()})
            if (!art.isEmpty() && QDir::cleanPath(art).startsWith(vlcCacheRoot))
                plan.vlcCopies.insert(art);
        plan.folders.insert(QFileInfo(path).absolutePath());
    }
    return plan;
}

// Worker-thread safe: zero access to Library, MusicIndex, or Thumbnailer singletons.
QString embedAlbumArtWorker(const QStringList &tracks, const QByteArray &image, bool folderCopy, const EmbedPlan &plan)
{
    QImage picture;
    if (!picture.loadFromData(image))
        return QObject::tr("That isn't a picture Konos can read.");
    // Cap embedded artwork at 1200x1200 so multi-megapixel art doesn't bloat every track.
    constexpr int kMaxCoverDim = 1200;
    bool rescaled = false;
    if (picture.width() > kMaxCoverDim || picture.height() > kMaxCoverDim) {
        picture = picture.scaled(kMaxCoverDim, kMaxCoverDim, Qt::KeepAspectRatio, Qt::SmoothTransformation);
        rescaled = true;
    }
    // JPEG and PNG go in as they are unless rescaled; anything else becomes a JPEG.
    QByteArray data, mime = "image/jpeg";
    if (!rescaled && image.startsWith("\x89PNG")) {
        data = image;
        mime = "image/png";
    } else if (!rescaled && image.startsWith("\xFF\xD8")) {
        data = image;
    } else {
        QBuffer buffer(&data);
        buffer.open(QIODevice::WriteOnly);
        picture.save(&buffer, "JPEG", 92);
    }
    QByteArray jpeg = data; // for the .jpg copies
    if (mime != "image/jpeg") {
        jpeg.clear();
        QBuffer buffer(&jpeg);
        buffer.open(QIODevice::WriteOnly);
        picture.save(&buffer, "JPEG", 92);
    }

    QStringList failed;
    for (const QString &path : tracks) {
        TagLib::FileRef file = openTagLibFile(path, false);
        TagLib::VariantMap cover;
        cover.insert("data", TagLib::ByteVector(data.constData(), uint(data.size())));
        cover.insert("mimeType", TagLib::String(mime.constData()));
        cover.insert("pictureType", TagLib::String("Front Cover"));
        cover.insert("description", TagLib::String());
        if (file.isNull() || !file.setComplexProperties("PICTURE", {cover}) || !file.save())
            failed << QFileInfo(path).fileName();
    }
    for (const QString &art : plan.vlcCopies)
        DataFile::write(art, jpeg);
    if (folderCopy)
        for (const QString &dir : plan.folders)
            DataFile::write(dir + "/cover.jpg", jpeg); // replaces one there only once it's complete
    if (failed.isEmpty())
        return {};
    return QObject::tr("Couldn't write the cover into %1. Check the files aren't read-only.").arg(failed.join(", "));
}

void finishEmbedOnGuiThread(const QStringList &tracks, const QSet<QString> &folders, bool triggerRescan)
{
    for (const QString &p : tracks)
        Thumbnailer::instance().forget(p);
    for (const QString &dir : folders)
        Thumbnailer::instance().forget(dir);
    if (triggerRescan)
        musicIndex().rescan();
}
} // namespace

bool confirmOverwrite(QWidget *parent, const QString &title, const QString &what, int songs)
{
    QMessageBox box(QMessageBox::Warning, title,
                    songs == 1 ? QObject::tr("This writes %1 into the song file itself.").arg(what)
                               : QObject::tr("This writes %1 into all %2 song files themselves.").arg(what).arg(songs),
                    QMessageBox::NoButton, parent);
    box.setInformativeText(QObject::tr("It replaces what's there now and can't be undone."));
    QPushButton *go = box.addButton(QObject::tr("Write to Files"), QMessageBox::AcceptRole);
    box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(QMessageBox::Cancel);
    box.exec();
    return box.clickedButton() == go;
}

QString embedAlbumArt(const QStringList &tracks, const QByteArray &image, bool folderCopy, bool triggerRescan)
{
    const EmbedPlan plan = collectEmbedPlan(tracks);
    const QString err = embedAlbumArtWorker(tracks, image, folderCopy, plan);
    finishEmbedOnGuiThread(tracks, plan.folders, triggerRescan);
    return err;
}

// ---------------------------------------------------------------------------
// PanelOverlay

PanelOverlay::PanelOverlay(const QString &title, QSize maxSize, QWidget *window)
    : Overlay(window, maxSize)
{
    setAttribute(Qt::WA_DeleteOnClose);
    setAccessibleName(title);
    auto *v = new QVBoxLayout(m_panel);
    v->setContentsMargins(20, 14, 20, 20);
    v->setSpacing(14);
    auto *head = new QHBoxLayout;
    auto *label = new QLabel(title);
    label->setProperty("role", "title");
    head->addWidget(label, 1);
    auto *closeButton = new IconButton("close");
    closeButton->setToolTip(tr("Close (Esc)"));
    connect(closeButton, &IconButton::clicked, this, &PanelOverlay::dismiss);
    head->addWidget(closeButton);
    v->addLayout(head);
    m_body = new QVBoxLayout;
    m_body->setSpacing(12);
    v->addLayout(m_body, 1);
    hide();
}

void PanelOverlay::dismiss()
{
    if (parentWidget())
        parentWidget()->setFocus();
    QWidget::close();
}

// ---------------------------------------------------------------------------
// ArtistPictureOverlay

ArtistPictureOverlay::ArtistPictureOverlay(const QString &artist, QWidget *window)
    : PanelOverlay(tr("Artist Image — %1").arg(artist), {900, 680}, window), m_artist(artist)
{
    auto *bar = new QHBoxLayout;
    m_source = sourcePicker(ArtSources::artistSources(), "art/artistSource");
    m_query = field(tr("Artist name"));
    m_query->setText(artist);
    auto *find = button(tr("Search"));
    bar->addWidget(m_source);
    bar->addWidget(m_query, 1);
    bar->addWidget(find);
    body()->addLayout(bar);

    m_results = new QListWidget;
    m_results->setViewMode(QListView::IconMode);
    m_results->setIconSize({150, 150});
    m_results->setGridSize({176, 206});
    m_results->setResizeMode(QListView::Adjust);
    m_results->setMovement(QListView::Static);
    m_results->setWordWrap(true);
    m_results->setUniformItemSizes(true);
    body()->addWidget(m_results, 1);
    QPushButton *useLink;
    body()->addLayout(linkRow(m_link, useLink));

    auto *foot = new QHBoxLayout;
    auto *fromFile = button(tr("From File…"));
    foot->addWidget(fromFile);
    if (ArtistImages::instance().hasChoice(artist)) {
        auto *automatic = button(tr("Automatic"));
        automatic->setToolTip(tr("Forget the picture you chose and find one again"));
        connect(automatic, &QPushButton::clicked, this, [this] {
            ArtistImages::instance().resetChoice(m_artist);
            dismiss();
        });
        foot->addWidget(automatic);
    }
    m_status = new QLabel;
    m_status->setProperty("role", "dim");
    foot->addWidget(m_status, 1);
    m_use = button(tr("Use Picture"), true);
    m_use->setEnabled(false);
    foot->addWidget(m_use);
    body()->addLayout(foot);

    connect(find, &QPushButton::clicked, this, &ArtistPictureOverlay::search);
    connect(m_query, &QLineEdit::returnPressed, this, &ArtistPictureOverlay::search);
    connect(m_source, &QComboBox::currentIndexChanged, this, &ArtistPictureOverlay::search);
    auto pasted = [this] {
        if (isLink(m_link->text().trimmed()))
            use(m_link->text().trimmed());
    };
    connect(useLink, &QPushButton::clicked, this, pasted);
    connect(m_link, &QLineEdit::returnPressed, this, pasted);
    connect(m_results, &QListWidget::currentItemChanged, this,
            [this](QListWidgetItem *item) { m_use->setEnabled(item); });
    connect(m_results, &QListWidget::itemDoubleClicked, this,
            [this](QListWidgetItem *item) { use(item->data(Qt::UserRole).toString()); });
    connect(m_use, &QPushButton::clicked, this, [this] {
        if (QListWidgetItem *item = m_results->currentItem())
            use(item->data(Qt::UserRole).toString());
    });
    connect(fromFile, &QPushButton::clicked, this, [this] {
        const QPointer<ArtistPictureOverlay> self(this);
        const QString file = FileDialogs::openFile(parentWidget(), tr("Choose a picture of %1").arg(m_artist), QDir::homePath(),
                                                   tr("Images (*.jpg *.jpeg *.png *.webp *.bmp)"));
        if (self && !file.isEmpty())
            use(file);
    });
    QTimer::singleShot(0, this, &ArtistPictureOverlay::search);
}

void ArtistPictureOverlay::search()
{
    const QString query = m_query->text().trimmed();
    if (query.isEmpty())
        return;
    const int generation = ++m_generation;
    m_use->setEnabled(false);
    QPointer<ArtistPictureOverlay> self(this);
    searchSources(this, m_results, m_status, chosenSources(m_source, ArtSources::artistSources()),
                  [self, generation] { return !self || generation != self->m_generation; },
                  [this, query](const QString &source, ArtSources::Done done) {
                      ArtSources::searchArtists(this, source, query, done);
                  },
                  tr("Pick the right picture."),
                  tr("No pictures found. Try another spelling or source, paste a link, or use a file."));
}

void ArtistPictureOverlay::use(const QString &urlOrFile)
{
    if (m_busy || urlOrFile.isEmpty())
        return;
    m_busy = true;
    m_use->setEnabled(false);
    m_status->setText(tr("Saving…"));
    QPointer<ArtistPictureOverlay> self(this);
    ArtistImages::instance().choose(m_artist, urlOrFile, [self](const QString &error) {
        if (!self)
            return;
        self->m_busy = false;
        if (error.isEmpty()) {
            self->dismiss();
            return;
        }
        self->m_status->setText(error);
        self->m_use->setEnabled(self->m_results->currentItem());
    });
}

// ---------------------------------------------------------------------------
// AlbumEditorOverlay

AlbumEditorOverlay::AlbumEditorOverlay(const QStringList &tracks, QWidget *window)
    : PanelOverlay(editorTitle(tracks), {1180, 800}, window), m_tracks(tracks)
{
    // Album fields: what the songs share. Where they differ (songs from
    // several albums), the field starts empty and is left alone on saving
    // unless something is typed into it.
    const MusicIndex::Track *first = tracks.isEmpty() ? nullptr : musicIndex().track(tracks.first());
    QStringList albums, albumArtists, genres, years, albumKeys;
    for (const QString &p : tracks) {
        const MusicIndex::Track *t = musicIndex().track(p);
        albums << (t ? t->album : QString());
        // Untagged: the album artist worked out from the album, so saving
        // writes what Konos shows (and groups by).
        albumArtists << (t ? (t->albumArtist.isEmpty() ? t->impliedAlbumArtist : t->albumArtist) : QString());
        genres << (t ? t->genre : QString());
        years << (t && t->year ? QString::number(t->year) : QString());
        albumKeys << (t ? MusicIndex::albumKey(t->album, t->displayAlbumArtist()) : p);
    }
    albumKeys.removeDuplicates();
    m_oneAlbum = albumKeys.size() <= 1;
    auto *grid = new QGridLayout;
    grid->setHorizontalSpacing(14);
    grid->setVerticalSpacing(6);
    m_album = field();
    m_albumArtist = field();
    m_year = field();
    m_year->setMaximumWidth(110);
    m_year->setValidator(new QRegularExpressionValidator(QRegularExpression("\\d{0,4}"), m_year));
    m_genre = field();
    auto fillIn = [this](QLineEdit *f, QStringList values) {
        values.removeDuplicates();
        if (values.size() > 1) {
            f->setPlaceholderText(tr("Several — kept as they are"));
            m_mixed << f;
        } else {
            f->setText(values.value(0));
        }
    };
    fillIn(m_album, albums);
    fillIn(m_albumArtist, albumArtists);
    fillIn(m_genre, genres);
    fillIn(m_year, years);
    if (first && !m_mixed.contains(m_albumArtist) && m_albumArtist->text().isEmpty())
        m_albumArtist->setPlaceholderText(first->displayAlbumArtist());
    grid->addWidget(caption(tr("Album")), 0, 0);
    grid->addWidget(caption(tr("Album artist")), 0, 1);
    grid->addWidget(caption(tr("Year")), 0, 2);
    grid->addWidget(caption(tr("Genre")), 0, 3);
    grid->addWidget(m_album, 1, 0);
    grid->addWidget(m_albumArtist, 1, 1);
    grid->addWidget(m_year, 1, 2);
    grid->addWidget(m_genre, 1, 3);
    grid->setColumnStretch(0, 3);
    grid->setColumnStretch(1, 3);
    grid->setColumnStretch(3, 2);
    body()->addLayout(grid);

    auto *split = new QHBoxLayout;
    split->setSpacing(18);

    // Songs: number, title, artist (double-click to edit), file.
    auto *left = new QVBoxLayout;
    auto *songsBar = new QHBoxLayout;
    songsBar->addWidget(caption(m_oneAlbum ? tr("Songs — double-click a name to edit it; drag a row to move its file")
                                           : tr("Songs — double-click a name to edit it")), 1);
    auto *byName = button(tr("Order Files by Name"));
    byName->setToolTip(tr("Put the files in the order of their names (01, 02, …), for files named right but tagged wrong"));
    songsBar->addWidget(byName);
    left->addLayout(songsBar);
    auto *table = new TrackTable;
    m_table = table;
    connect(byName, &QPushButton::clicked, this, [table] { table->orderFilesByName(); });
    if (!m_oneAlbum) { // moving files about only makes sense within one album
        byName->hide();
        table->setDragEnabled(false);
        table->setAcceptDrops(false);
    }
    m_table->setRootIsDecorated(false);
    m_table->setColumnCount(4);
    m_table->setHeaderLabels({tr("#"), tr("Title"), tr("Artist"), tr("File")});
    m_table->header()->setStretchLastSection(false);
    m_table->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_table->header()->setSectionResizeMode(1, QHeaderView::Stretch);
    m_table->header()->setSectionResizeMode(2, QHeaderView::Interactive);
    m_table->header()->setSectionResizeMode(3, QHeaderView::Interactive);
    m_table->setColumnWidth(2, 130);
    m_table->setColumnWidth(3, 220);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    for (const QString &p : tracks) {
        const MusicIndex::Track *t = musicIndex().track(p);
        auto *item = new QTreeWidgetItem(m_table);
        item->setFlags(item->flags() | Qt::ItemIsEditable);
        item->setText(0, t && t->number ? QString::number(t->number) : QString());
        item->setText(1, t ? t->displayTitle() : QFileInfo(p).completeBaseName());
        item->setText(2, t ? t->artist : QString());
        item->setText(3, QFileInfo(p).fileName());
        item->setToolTip(3, p);
        item->setData(3, Qt::UserRole, p);
        item->setForeground(3, theme().pal().textMuted);
    }
    connect(m_table, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *item, int column) {
        if (column <= 2)
            m_table->editItem(item, column);
    });
    left->addWidget(m_table, 1);
    split->addLayout(left, 4);

    // MusicBrainz: search, pick a release, and the fields fill in (one album
    // at a time, so not for songs from several).
    auto *rightBox = new QWidget;
    auto *right = new QVBoxLayout(rightBox);
    right->setContentsMargins(0, 0, 0, 0);
    right->addWidget(caption(tr("Fill in from MusicBrainz")));
    auto *bar = new QHBoxLayout;
    m_query = field(tr("Album and artist"));
    m_query->setText(QString(m_album->text() + " " + (m_albumArtist->text().isEmpty() ? (first ? first->artist : QString())
                                                                                      : m_albumArtist->text()))
                         .trimmed());
    auto *find = button(tr("Search"));
    bar->addWidget(m_query, 1);
    bar->addWidget(find);
    right->addLayout(bar);
    m_releases = new QListWidget;
    m_releases->setWordWrap(true);
    right->addWidget(m_releases, 1);
    m_embedCover = new QCheckBox(tr("Embed its cover in the files too"));
    m_embedCover->setEnabled(false);
    right->addWidget(m_embedCover);
    split->addWidget(rightBox, 2);
    if (!m_oneAlbum) {
        rightBox->hide();
        auto *note = Dialog::caption(tr("These songs are from %1 albums. Filling in from MusicBrainz works on one "
                                        "album at a time: open Edit Metadata on a single album for that.")
                                         .arg(albumKeys.size()));
        note->setAlignment(Qt::AlignTop);
        note->setMaximumWidth(300);
        split->addWidget(note, 0);
    }
    body()->addLayout(split, 1);
    body()->addWidget(overwriteNote(tr("Saving writes these tags into the files themselves, replacing the tags they "
                                       "have now (and their cover, if you embed one). This can't be undone.")));

    auto *foot = new QHBoxLayout;
    m_status = new QLabel(tracks.size() == 1 ? tr("1 song") : tr("%1 songs").arg(tracks.size()));
    m_status->setProperty("role", "dim");
    m_status->setWordWrap(true);
    foot->addWidget(m_status, 1);
    auto *cancel = button(tr("Cancel"));
    m_save = button(tr("Save to Files"), true);
    foot->addWidget(cancel);
    foot->addWidget(m_save);
    body()->addLayout(foot);

    connect(find, &QPushButton::clicked, this, &AlbumEditorOverlay::searchMusicBrainz);
    connect(m_query, &QLineEdit::returnPressed, this, &AlbumEditorOverlay::searchMusicBrainz);
    connect(m_releases, &QListWidget::itemClicked, this,
            [this](QListWidgetItem *item) { loadRelease(item->data(Qt::UserRole).toString()); });
    connect(cancel, &QPushButton::clicked, this, &AlbumEditorOverlay::close);
    connect(m_save, &QPushButton::clicked, this, &AlbumEditorOverlay::save);
    if (m_oneAlbum && !m_query->text().isEmpty())
        QTimer::singleShot(0, this, &AlbumEditorOverlay::searchMusicBrainz);
}

void AlbumEditorOverlay::musicBrainz(const QString &path, const QList<QPair<QString, QString>> &query,
                                     std::function<void(const QJsonObject &, const QString &)> done)
{
    ArtSources::musicBrainz(this, path, query, std::move(done));
}

void AlbumEditorOverlay::searchMusicBrainz()
{
    const QString text = m_query->text().trimmed();
    if (text.isEmpty())
        return;
    const int generation = ++m_generation;
    m_releases->clear();
    m_status->setText(tr("Searching MusicBrainz…"));
    // Search the album and artist fields when both are known, else free text.
    QString query = text;
    const QString album = m_album->text().trimmed(), artist = m_albumArtist->text().trimmed().isEmpty()
                                                                  ? m_albumArtist->placeholderText().trimmed()
                                                                  : m_albumArtist->text().trimmed();
    auto quoted = [](QString s) { return "\"" + s.replace('"', ' ') + "\""; };
    if (!album.isEmpty() && text == QString(album + " " + artist).trimmed())
        query = "release:" + quoted(album) + (artist.isEmpty() ? QString() : " AND artist:" + quoted(artist));
    musicBrainz("release/", {{"query", query}, {"limit", "25"}}, [this, generation](const QJsonObject &reply,
                                                                                  const QString &error) {
        if (generation != m_generation)
            return;
        if (!error.isEmpty()) {
            m_status->setText(error);
            return;
        }
        const QJsonArray releases = reply.value("releases").toArray();
        for (const QJsonValue &v : releases) {
            const QJsonObject r = v.toObject();
            QStringList formats;
            for (const QJsonValue &m : r.value("media").toArray())
                if (!m.toObject().value("format").toString().isEmpty())
                    formats << m.toObject().value("format").toString();
            formats.removeDuplicates();
            QStringList info;
            if (!r.value("date").toString().isEmpty())
                info << r.value("date").toString().left(4);
            if (!r.value("country").toString().isEmpty())
                info << r.value("country").toString();
            if (!formats.isEmpty())
                info << formats.join(" + ");
            info << (r.value("track-count").toInt() == 1 ? tr("1 track") : tr("%1 tracks").arg(r.value("track-count").toInt()));
            auto *item = new QListWidgetItem(r.value("title").toString() + " — " + credit(r.value("artist-credit").toArray()) +
                                             "\n" + info.join(" · "));
            item->setData(Qt::UserRole, r.value("id").toString());
            m_releases->addItem(item);
        }
        m_status->setText(releases.isEmpty() ? tr("No releases found. Try different words.")
                                             : tr("Pick the release that matches your copy (%1 songs here).")
                                                   .arg(m_tracks.size()));
    });
}

void AlbumEditorOverlay::loadRelease(const QString &id)
{
    if (id.isEmpty())
        return;
    const int generation = ++m_generation;
    m_status->setText(tr("Loading the release…"));
    musicBrainz("release/" + id, {{"inc", "recordings+artist-credits+genres+release-groups"}},
                [this, generation, id](const QJsonObject &release, const QString &error) {
                    if (generation != m_generation)
                        return;
                    if (!error.isEmpty()) {
                        m_status->setText(error);
                        return;
                    }
                    m_releaseId = id;
                    // Its cover goes in by choice, ticked when the songs have none yet.
                    const QJsonObject art = release.value("cover-art-archive").toObject();
                    bool hasCover = false;
                    for (const QString &p : m_tracks)
                        if (const auto *t = musicIndex().track(p); t && !t->art.isEmpty())
                            hasCover = true;
                    m_embedCover->setEnabled(art.value("front").toBool());
                    m_embedCover->setChecked(art.value("front").toBool() && !hasCover);
                    fill(release);
                });
}

void AlbumEditorOverlay::fill(const QJsonObject &release)
{
    m_album->setText(release.value("title").toString());
    m_albumArtist->setText(credit(release.value("artist-credit").toArray()));
    // The original release year, not this pressing's.
    const QString date = release.value("release-group").toObject().value("first-release-date").toString();
    const QString year = (date.isEmpty() ? release.value("date").toString() : date).left(4);
    if (!year.isEmpty())
        m_year->setText(year);
    QJsonArray genres = release.value("genres").toArray();
    if (genres.isEmpty())
        genres = release.value("release-group").toObject().value("genres").toArray();
    int best = -1;
    for (const QJsonValue &g : genres)
        if (g.toObject().value("count").toInt() > best) {
            best = g.toObject().value("count").toInt();
            m_genre->setText(g.toObject().value("name").toString());
        }

    // All discs' tracks in order.
    struct Song {
        int position;
        QString title, artist;
    };
    QList<Song> songs;
    for (const QJsonValue &m : release.value("media").toArray())
        for (const QJsonValue &t : m.toObject().value("tracks").toArray()) {
            const QJsonObject o = t.toObject();
            songs.append({int(songs.size()) + 1, o.value("title").toString(), credit(o.value("artist-credit").toArray())});
        }
    // Same number of songs: match in order. Otherwise by track number.
    const int rows = m_table->topLevelItemCount();
    int matched = 0;
    for (int i = 0; i < rows; ++i) {
        QTreeWidgetItem *item = m_table->topLevelItem(i);
        int at = -1;
        if (songs.size() == rows)
            at = i;
        else if (const int n = item->text(0).toInt(); n >= 1 && n <= songs.size())
            at = n - 1;
        if (at < 0)
            continue;
        item->setText(0, QString::number(songs[at].position));
        item->setText(1, songs[at].title);
        item->setText(2, songs[at].artist);
        ++matched;
    }
    m_status->setText(songs.size() == rows
                          ? tr("Filled in from MusicBrainz. Check it over, then Save to Files.")
                          : tr("This release has %1 tracks and you have %2; matched %3 by track number. Check it over.")
                                .arg(songs.size())
                                .arg(rows)
                                .arg(matched));
}

void AlbumEditorOverlay::save()
{
    // A cell still being typed in counts, Enter pressed or not.
    for (QLineEdit *editor : m_table->viewport()->findChildren<QLineEdit *>(Qt::FindDirectChildrenOnly))
        QMetaObject::invokeMethod(m_table, "commitData", Q_ARG(QWidget *, editor));
    QPointer<AlbumEditorOverlay> self(this);
    if (!confirmOverwrite(window(), tr("Edit Metadata"),
                          m_embedCover->isChecked() ? tr("these tags and the cover") : tr("these tags"),
                          int(m_tracks.size())) ||
        !self)
        return;
    m_save->setEnabled(false);
    m_status->setText(tr("Writing tags…"));

    // Snapshot all edited rows so TagLib file I/O runs off the UI thread.
    struct TrackEdit {
        QString path, trackNo, title, artist;
    };
    QList<TrackEdit> edits;
    const int rows = m_table->topLevelItemCount();
    edits.reserve(rows);
    for (int i = 0; i < rows; ++i) {
        const QTreeWidgetItem *item = m_table->topLevelItem(i);
        edits.append({item->data(3, Qt::UserRole).toString(), item->text(0), item->text(1), item->text(2)});
    }
    struct SharedField {
        const char *key;
        QString value;
        bool apply;
    };
    const QList<SharedField> shared = {
        {"ALBUM", m_album->text(), !m_mixed.contains(m_album) || !m_album->text().trimmed().isEmpty()},
        {"ALBUMARTIST", m_albumArtist->text(), !m_mixed.contains(m_albumArtist) || !m_albumArtist->text().trimmed().isEmpty()},
        {"DATE", m_year->text(), !m_mixed.contains(m_year) || !m_year->text().trimmed().isEmpty()},
        {"GENRE", m_genre->text(), !m_mixed.contains(m_genre) || !m_genre->text().trimmed().isEmpty()},
    };
    const QString releaseId = m_releaseId;
    const bool wantCover = m_embedCover->isChecked() && !releaseId.isEmpty();
    const QStringList tracks = m_tracks;

    QThreadPool::globalInstance()->start([self, edits, shared, releaseId, wantCover, tracks] {
        QStringList failed;
        for (const TrackEdit &e : edits) {
            TagLib::FileRef file = openTagLibFile(e.path, false);
            if (file.isNull() || !file.tag()) {
                failed << QFileInfo(e.path).fileName();
                continue;
            }
            TagLib::PropertyMap props = file.properties();
            auto put = [&props](const char *key, const QString &value) {
                if (value.trimmed().isEmpty())
                    props.erase(key);
                else
                    props.replace(key, TagLib::StringList(tl(value.trimmed())));
            };
            // Preserve full ISO dates (e.g. "2021-05-14") and track totals ("3/12") when the
            // leading year / track number was not changed by the user.
            auto existingFirst = [&props](const char *key) -> QString {
                const auto it = props.find(key);
                return (it != props.end() && !it->second.isEmpty()) ? QString::fromStdString(it->second.front().to8Bit(true)).trimmed()
                                                                    : QString();
            };
            put("TITLE", e.title);
            put("ARTIST", e.artist);
            const QString curTrack = existingFirst("TRACKNUMBER");
            const QString wantTrack = e.trackNo.trimmed();
            if (wantTrack.isEmpty() || curTrack.section('/', 0, 0).toInt() != wantTrack.toInt() || wantTrack.contains('/'))
                put("TRACKNUMBER", wantTrack);
            for (const SharedField &sf : shared) {
                if (!sf.apply)
                    continue;
                if (qstrcmp(sf.key, "DATE") == 0) {
                    const QString curDate = existingFirst("DATE");
                    const QString wantDate = sf.value.trimmed();
                    if (!wantDate.isEmpty() && curDate.startsWith(wantDate) && curDate.size() > wantDate.size())
                        continue; // keep full ISO release date when year is unchanged
                }
                put(sf.key, sf.value);
            }
            if (!releaseId.isEmpty())
                put("MUSICBRAINZ_ALBUMID", releaseId);
            file.setProperties(props);
            if (!file.save())
                failed << QFileInfo(e.path).fileName();
        }
        QMetaObject::invokeMethod(qApp, [self, failed, wantCover, releaseId, tracks] {
            if (!self) {
                musicIndex().rescan();
                return;
            }
            auto needRescanOnClose = std::make_shared<bool>(true);
            auto finish = [self, failed, needRescanOnClose] {
                *needRescanOnClose = false;
                musicIndex().rescan(); // the files changed, so they're read again
                if (!self)
                    return;
                if (failed.isEmpty()) {
                    self->dismiss();
                    return;
                }
                self->m_save->setEnabled(true);
                self->m_status->setText(
                    tr("Couldn't write to %1. Check the files aren't read-only.").arg(failed.join(", ")));
            };
            if (!wantCover) {
                finish();
                return;
            }
            self->m_status->setText(tr("Downloading the cover…"));
            // Tags are already written to disk; trigger rescan once if the overlay closes mid-download.
            connect(self, &QObject::destroyed, qApp, [needRescanOnClose] {
                if (*needRescanOnClose && !QCoreApplication::closingDown()) {
                    *needRescanOnClose = false;
                    musicIndex().rescan();
                }
            });
            ArtSources::download(self, "https://coverartarchive.org/release/" + releaseId + "/front",
                                 [self, finish, tracks, needRescanOnClose](const QByteArray &image, const QString &error) mutable {
                if (!self) {
                    if (*needRescanOnClose && !QCoreApplication::closingDown()) {
                        *needRescanOnClose = false;
                        musicIndex().rescan();
                    }
                    return;
                }
                if (!error.isEmpty()) {
                    *needRescanOnClose = false;
                    musicIndex().rescan(); // tags were already saved to disk
                    self->m_save->setEnabled(true);
                    self->m_status->setText(error);
                    return;
                }
                self->m_status->setText(tr("Embedding…"));
                const EmbedPlan plan = collectEmbedPlan(tracks);
                QThreadPool::globalInstance()->start([self, finish, tracks, image, plan, needRescanOnClose]() mutable {
                    const QString embedErr = embedAlbumArtWorker(tracks, image, false, plan);
                    QMetaObject::invokeMethod(qApp, [self, finish, tracks, folders = plan.folders, embedErr, needRescanOnClose]() mutable {
                        finishEmbedOnGuiThread(tracks, folders, false);
                        if (!self) {
                            if (*needRescanOnClose && !QCoreApplication::closingDown()) {
                                *needRescanOnClose = false;
                                musicIndex().rescan();
                            }
                            return;
                        }
                        if (!embedErr.isEmpty()) {
                            *needRescanOnClose = false;
                            musicIndex().rescan();
                            self->m_save->setEnabled(true);
                            self->m_status->setText(embedErr);
                            return;
                        }
                        finish();
                    }, Qt::QueuedConnection);
                });
            });
        }, Qt::QueuedConnection);
    });
}

// ---------------------------------------------------------------------------
// AlbumArtOverlay

AlbumArtOverlay::AlbumArtOverlay(const QStringList &tracks, QWidget *window)
    : PanelOverlay(tr("Download Album Art"), {980, 760}, window), m_tracks(tracks)
{
    if (const MusicIndex::Track *t = tracks.isEmpty() ? nullptr : musicIndex().track(tracks.first())) {
        m_album = t->album;
        m_artist = t->albumArtist.isEmpty() ? t->artist : t->albumArtist;
    }
    auto *bar = new QHBoxLayout;
    m_source = sourcePicker(ArtSources::albumSources(), "art/albumSource");
    m_query = field(tr("Album and artist"));
    m_query->setText(QString(m_album + " " + m_artist).trimmed());
    auto *find = button(tr("Search"));
    bar->addWidget(m_source);
    bar->addWidget(m_query, 1);
    bar->addWidget(find);
    body()->addLayout(bar);

    m_results = new QListWidget;
    m_results->setViewMode(QListView::IconMode);
    m_results->setIconSize({170, 170});
    m_results->setGridSize({196, 250});
    m_results->setResizeMode(QListView::Adjust);
    m_results->setMovement(QListView::Static);
    m_results->setWordWrap(true);
    m_results->setUniformItemSizes(true);
    body()->addWidget(m_results, 1);
    QPushButton *useLink;
    body()->addLayout(linkRow(m_link, useLink));

    m_folderCopy = new QCheckBox(tr("Also save it as cover.jpg in the album folder"));
    // Ticked when there's a cover.jpg already, so it doesn't go on showing the old one.
    m_folderCopy->setChecked(!tracks.isEmpty() && QFile::exists(QFileInfo(tracks.first()).absolutePath() + "/cover.jpg"));
    body()->addWidget(m_folderCopy);
    body()->addWidget(overwriteNote(tr("The cover is embedded in the song files themselves, replacing any cover "
                                       "they have now. This can't be undone.")));

    auto *foot = new QHBoxLayout;
    auto *fromFile = button(tr("From File…"));
    foot->addWidget(fromFile);
    m_status = new QLabel;
    m_status->setProperty("role", "dim");
    m_status->setWordWrap(true);
    foot->addWidget(m_status, 1);
    auto *cancel = button(tr("Cancel"));
    m_use = button(tr("Embed in Files"), true);
    m_use->setFixedWidth(150);
    m_use->setEnabled(false);
    foot->addWidget(cancel);
    foot->addWidget(m_use);
    body()->addLayout(foot);

    connect(find, &QPushButton::clicked, this, &AlbumArtOverlay::search);
    connect(m_query, &QLineEdit::returnPressed, this, &AlbumArtOverlay::search);
    connect(m_source, &QComboBox::currentIndexChanged, this, &AlbumArtOverlay::search);
    auto pasted = [this] {
        if (isLink(m_link->text().trimmed()))
            apply(m_link->text().trimmed());
    };
    connect(useLink, &QPushButton::clicked, this, pasted);
    connect(m_link, &QLineEdit::returnPressed, this, pasted);
    connect(m_results, &QListWidget::currentItemChanged, this,
            [this](QListWidgetItem *item) { m_use->setEnabled(item && !item->isHidden()); });
    connect(m_results, &QListWidget::itemDoubleClicked, this,
            [this](QListWidgetItem *item) { apply(item->data(Qt::UserRole).toString()); });
    connect(m_use, &QPushButton::clicked, this, [this] {
        if (QListWidgetItem *item = m_results->currentItem())
            apply(item->data(Qt::UserRole).toString());
    });
    connect(cancel, &QPushButton::clicked, this, &AlbumArtOverlay::close);
    connect(fromFile, &QPushButton::clicked, this, [this] {
        const QPointer<AlbumArtOverlay> self(this);
        const QString file = FileDialogs::openFile(parentWidget(), tr("Choose a cover for %1").arg(m_album),
                                                   QFileInfo(m_tracks.value(0)).absolutePath(),
                                                   tr("Images (*.jpg *.jpeg *.png *.webp *.bmp)"));
        if (self && !file.isEmpty())
            apply(file);
    });
    if (!m_query->text().isEmpty())
        QTimer::singleShot(0, this, &AlbumArtOverlay::search);
}

void AlbumArtOverlay::search()
{
    const QString text = m_query->text().trimmed();
    if (text.isEmpty())
        return;
    const int generation = ++m_generation;
    m_use->setEnabled(false);
    QPointer<AlbumArtOverlay> self(this);
    searchSources(this, m_results, m_status, chosenSources(m_source, ArtSources::albumSources()),
                  [self, generation] { return !self || generation != self->m_generation; },
                  [this, text](const QString &source, ArtSources::Done done) {
                      ArtSources::searchAlbums(this, source, text, m_album, m_artist, done);
                  },
                  tr("Pick the cover that matches your copy."),
                  tr("No covers found. Try different words or another source, paste a link, or use a file."));
}

void AlbumArtOverlay::apply(const QString &urlOrFile)
{
    if (m_busy || urlOrFile.isEmpty())
        return;
    QPointer<AlbumArtOverlay> self(this);
    if (!confirmOverwrite(window(), tr("Download Album Art"), tr("this cover"), int(m_tracks.size())) || !self)
        return;
    m_busy = true;
    m_use->setEnabled(false);
    auto embed = [self](const QByteArray &image) {
        if (!self)
            return;
        const QStringList tracks = self->m_tracks;
        const bool folderCopy = self->m_folderCopy->isChecked();
        const EmbedPlan plan = collectEmbedPlan(tracks);
        // Run image scale/JPEG encode + TagLib file rewrites off the GUI thread.
        QThreadPool::globalInstance()->start([self, tracks, image, folderCopy, plan] {
            const QString error = embedAlbumArtWorker(tracks, image, folderCopy, plan);
            QMetaObject::invokeMethod(qApp, [self, tracks, folders = plan.folders, error] {
                finishEmbedOnGuiThread(tracks, folders, true);
                if (!self)
                    return;
                self->m_busy = false;
                if (error.isEmpty()) {
                    self->dismiss();
                    return;
                }
                self->m_status->setText(error);
                self->m_use->setEnabled(self->m_results->currentItem());
            }, Qt::QueuedConnection);
        });
    };
    if (!isLink(urlOrFile)) {
        QFile f(urlOrFile);
        constexpr qint64 kMaxArt = 16 << 20;
        if (!f.open(QIODevice::ReadOnly) || f.size() > kMaxArt) {
            m_busy = false;
            m_status->setText(tr("Couldn't read %1.").arg(QFileInfo(urlOrFile).fileName()));
            m_use->setEnabled(m_results->currentItem());
            return;
        }
        m_status->setText(tr("Embedding…"));
        embed(f.read(kMaxArt));
        return;
    }
    m_status->setText(tr("Downloading the cover…"));
    ArtSources::download(this, urlOrFile, [self, embed](const QByteArray &image, const QString &error) {
        if (!self)
            return;
        if (!error.isEmpty()) {
            self->m_busy = false;
            self->m_status->setText(error);
            self->m_use->setEnabled(self->m_results->currentItem());
            return;
        }
        self->m_status->setText(tr("Embedding…"));
        embed(image);
    });
}

// ---------------------------------------------------------------------------
// FolderArtOverlay

FolderArtOverlay::FolderArtOverlay(const QString &folderPath, QWidget *window)
    : PanelOverlay(tr("Box Art — %1").arg(QFileInfo(QDir::cleanPath(folderPath)).fileName()), {940, 720}, window),
      m_folderPath(QDir::cleanPath(folderPath)),
      m_folderName(QFileInfo(QDir::cleanPath(folderPath)).fileName())
{
    auto *bar = new QHBoxLayout;
    m_source = sourcePicker(ArtSources::videoSources(), "art/videoSource");
    m_query = field(tr("Movie or show title"));
    m_query->setText(ArtSources::cleanVideoQuery(m_folderName));
    auto *find = button(tr("Search"));
    bar->addWidget(m_source);
    bar->addWidget(m_query, 1);
    bar->addWidget(find);
    body()->addLayout(bar);

    m_results = new QListWidget;
    m_results->setViewMode(QListView::IconMode);
    m_results->setIconSize({140, 200});
    m_results->setGridSize({172, 256});
    m_results->setResizeMode(QListView::Adjust);
    m_results->setMovement(QListView::Static);
    m_results->setWordWrap(true);
    m_results->setUniformItemSizes(true);
    body()->addWidget(m_results, 1);
    QPushButton *useLink;
    body()->addLayout(linkRow(m_link, useLink));

    m_folderCopy = new QCheckBox(tr("Also save as poster.jpg in the folder"));
    m_folderCopy->setChecked(QFile::exists(m_folderPath + QStringLiteral("/poster.jpg")));
    body()->addWidget(m_folderCopy);

    auto *foot = new QHBoxLayout;
    auto *fromFile = button(tr("From File…"));
    foot->addWidget(fromFile);
    if (Thumbnailer::hasCustomFolderArt(m_folderPath)) {
        auto *reset = button(tr("Reset"));
        reset->setToolTip(tr("Remove the custom box art for this folder"));
        connect(reset, &QPushButton::clicked, this, [this] {
            Thumbnailer::instance().clearFolderArt(m_folderPath);
            dismiss();
        });
        foot->addWidget(reset);
    }
    m_status = new QLabel;
    m_status->setProperty("role", "dim");
    m_status->setWordWrap(true);
    foot->addWidget(m_status, 1);
    m_use = button(tr("Use Picture"), true);
    m_use->setEnabled(false);
    foot->addWidget(m_use);
    body()->addLayout(foot);

    connect(find, &QPushButton::clicked, this, &FolderArtOverlay::search);
    connect(m_query, &QLineEdit::returnPressed, this, &FolderArtOverlay::search);
    connect(m_source, &QComboBox::currentIndexChanged, this, &FolderArtOverlay::search);
    auto pasted = [this] {
        if (isLink(m_link->text().trimmed()))
            apply(m_link->text().trimmed());
    };
    connect(useLink, &QPushButton::clicked, this, pasted);
    connect(m_link, &QLineEdit::returnPressed, this, pasted);
    connect(m_results, &QListWidget::currentItemChanged, this,
            [this](QListWidgetItem *item) { m_use->setEnabled(item && !item->isHidden()); });
    connect(m_results, &QListWidget::itemDoubleClicked, this,
            [this](QListWidgetItem *item) { apply(item->data(Qt::UserRole).toString()); });
    connect(m_use, &QPushButton::clicked, this, [this] {
        if (QListWidgetItem *item = m_results->currentItem())
            apply(item->data(Qt::UserRole).toString());
    });
    connect(fromFile, &QPushButton::clicked, this, [this] {
        const QPointer<FolderArtOverlay> self(this);
        const QString file = FileDialogs::openFile(parentWidget(), tr("Choose box art for %1").arg(m_folderName),
                                                   m_folderPath, tr("Images (*.jpg *.jpeg *.png *.webp *.bmp)"));
        if (self && !file.isEmpty())
            apply(file);
    });
    if (!m_query->text().isEmpty())
        QTimer::singleShot(0, this, &FolderArtOverlay::search);
}

void FolderArtOverlay::search()
{
    const QString text = m_query->text().trimmed();
    if (text.isEmpty())
        return;
    const int generation = ++m_generation;
    m_use->setEnabled(false);
    QPointer<FolderArtOverlay> self(this);
    searchSources(this, m_results, m_status, chosenSources(m_source, ArtSources::videoSources()),
                  [self, generation] { return !self || generation != self->m_generation; },
                  [this, text](const QString &source, ArtSources::Done done) {
                      ArtSources::searchVideos(this, source, text, done);
                  },
                  tr("Pick the right picture."),
                  tr("No pictures found. Try another spelling or source, paste a link, or use a file."));
}

void FolderArtOverlay::apply(const QString &urlOrFile)
{
    if (m_busy || urlOrFile.isEmpty())
        return;
    m_busy = true;
    m_use->setEnabled(false);
    QPointer<FolderArtOverlay> self(this);
    auto save = [self](const QByteArray &image) {
        if (!self)
            return;
        self->m_status->setText(tr("Saving…"));
        Thumbnailer::instance().setFolderArt(
            self->m_folderPath, image, self->m_folderCopy->isChecked(), [self](const QString &error) {
                if (!self)
                    return;
                self->m_busy = false;
                if (error.isEmpty()) {
                    self->dismiss();
                    return;
                }
                self->m_status->setText(error);
                self->m_use->setEnabled(self->m_results->currentItem());
            });
    };
    if (!isLink(urlOrFile)) {
        QFile f(urlOrFile);
        constexpr qint64 kMaxArt = 16 << 20;
        if (!f.open(QIODevice::ReadOnly) || f.size() > kMaxArt) {
            m_busy = false;
            m_status->setText(tr("Couldn't read %1.").arg(QFileInfo(urlOrFile).fileName()));
            m_use->setEnabled(m_results->currentItem());
            return;
        }
        save(f.read(kMaxArt));
        return;
    }
    m_status->setText(tr("Downloading the cover…"));
    ArtSources::download(this, urlOrFile, [self, save](const QByteArray &image, const QString &error) {
        if (!self)
            return;
        if (!error.isEmpty()) {
            self->m_busy = false;
            self->m_status->setText(error);
            self->m_use->setEnabled(self->m_results->currentItem());
            return;
        }
        save(image);
    });
}
