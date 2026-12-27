#include "filedialogs.h"
#include "portalfilepicker.h"

#include <QCoreApplication>
#include <QDir>
#include <QEventLoop>
#include <QFileInfo>
#include <QMessageBox>
#include <QObject>
#include <QPointer>
#include <QWidget>
#include <memory>

namespace {

FilePicker *g_overridePicker = nullptr;

FilePicker &activePicker()
{
    if (g_overridePicker)
        return *g_overridePicker;
    // Parent to QCoreApplication so D-Bus watcher tears down before Qt exit, not at atexit().
    static QPointer<PortalFilePicker> portal;
    if (!portal)
        portal = new PortalFilePicker(QCoreApplication::instance());
    return *portal;
}

QStringList runPicker(QWidget *parent, const FilePicker::Request &request)
{
    struct State {
        QEventLoop loop;
        QStringList chosen;
        QString error;
        bool done = false;
        bool alive = true;
    };
    auto st = std::make_shared<State>();
    const QPointer<QWidget> guardedParent(parent);

    activePicker().pick(request, [st](const QStringList &paths, const QString &err) {
        if (!st->alive)
            return;
        st->chosen = paths;
        st->error = err;
        st->done = true;
        st->loop.quit();
    });
    if (!st->done)
        st->loop.exec();
    st->alive = false;

    if (!st->error.isEmpty()) {
        qWarning("File dialog failed: %s", qPrintable(st->error));
        if (guardedParent)
            QMessageBox::warning(guardedParent, request.title.isEmpty() ? QObject::tr("File dialog") : request.title,
                                 st->error);
    }
    return st->chosen;
}

} // namespace

namespace FileDialogs {

void setPicker(FilePicker *picker)
{
    g_overridePicker = picker;
}

QString mediaFilter(bool playlists)
{
    return QObject::tr("Media files (*.mp4 *.mkv *.avi *.mov *.webm *.m4v *.wmv *.flv *.mpg *.mpeg *.ts *.m2ts "
                       "*.3gp *.ogv *.vob *.mp3 *.flac *.ogg *.opus *.m4a *.aac *.wav *.wma *.aiff *.ape *.mka%1)"
                       ";;All files (*)")
        .arg(playlists ? " *.m3u *.m3u8 *.pls *.xspf" : "");
}

QStringList openFiles(QWidget *parent, const QString &title, const QString &dir, const QString &filter)
{
    FilePicker::Request req;
    req.title = title;
    req.currentFolder = dir.isEmpty() ? QDir::homePath() : dir;
    req.filters = PortalFilePicker::parseQtFilters(filter);
    req.multiple = true;
    return runPicker(parent, req);
}

QString openFile(QWidget *parent, const QString &title, const QString &dir, const QString &filter)
{
    FilePicker::Request req;
    req.title = title;
    req.currentFolder = dir.isEmpty() ? QDir::homePath() : dir;
    req.filters = PortalFilePicker::parseQtFilters(filter);
    return runPicker(parent, req).value(0);
}

QString existingDirectory(QWidget *parent, const QString &title, const QString &dir)
{
    FilePicker::Request req;
    req.title = title;
    req.currentFolder = dir.isEmpty() ? QDir::homePath() : dir;
    req.directory = true;
    return runPicker(parent, req).value(0);
}

QString saveFile(QWidget *parent, const QString &title, const QString &path, const QString &filter)
{
    const QFileInfo info(path);
    FilePicker::Request req;
    req.title = title;
    req.save = true;
    if (path.isEmpty()) {
        req.currentFolder = QDir::homePath();
    } else if (info.isDir()) {
        req.currentFolder = path;
    } else {
        req.currentFolder = info.absolutePath();
        req.currentName = info.fileName();
    }
    req.filters = PortalFilePicker::parseQtFilters(filter);
    return runPicker(parent, req).value(0);
}

} // namespace FileDialogs
