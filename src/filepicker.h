#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <functional>

// Abstract file picker behind xdg-desktop-portal (pattern from Omacut,
// MIT, David Heinemeier Hansson). Tests inject a fake implementation.
class FilePicker : public QObject {
    Q_OBJECT
public:
    struct Filter {
        QString name;
        QStringList patterns;
    };

    struct Request {
        QString title;
        QString currentFolder;
        QString currentName;
        QList<Filter> filters;
        bool multiple = false;
        bool directory = false;
        bool save = false;
    };

    using Callback = std::function<void(const QStringList &paths, const QString &error)>;

    explicit FilePicker(QObject *parent = nullptr) : QObject(parent) {}
    ~FilePicker() override = default;

    virtual void pick(const Request &request, Callback callback) = 0;
};
