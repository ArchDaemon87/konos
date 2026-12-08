#pragma once

#include <QString>
#include <QStringList>

class FilePicker;
class QWidget;

// Native file pickers routed through xdg-desktop-portal (org.freedesktop.portal.FileChooser).
// An empty result means cancelled or unavailable. Tests may inject a fake FilePicker.
namespace FileDialogs {

// "Media files (*.mp4 …);;All files (*)"; with playlists, .m3u/.pls/.xspf too.
QString mediaFilter(bool playlists = false);

// Overrides the picker used by the functions below (nullptr restores the portal picker).
void setPicker(FilePicker *picker);

QStringList openFiles(QWidget *parent, const QString &title, const QString &dir, const QString &filter);
QString openFile(QWidget *parent, const QString &title, const QString &dir, const QString &filter);
QString existingDirectory(QWidget *parent, const QString &title, const QString &dir = {});
QString saveFile(QWidget *parent, const QString &title, const QString &path, const QString &filter = QString());

} // namespace FileDialogs
