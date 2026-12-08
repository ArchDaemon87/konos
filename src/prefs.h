#pragma once

#include <QHash>
#include <QObject>
#include <QSettings>
#include <QVariant>

// Application preferences backed by QSettings, with in-memory caching and change notification.
class Prefs : public QObject {
    Q_OBJECT
public:
    static Prefs &instance();

    QVariant get(const QString &key) const;
    void set(const QString &key, const QVariant &value);
    void reload(); // drops the cache after external QSettings writes (e.g. profile switch)

    bool flag(const QString &key) const { return get(key).toBool(); }
    int integer(const QString &key) const { return get(key).toInt(); }
    QString string(const QString &key) const { return get(key).toString(); }
    QStringList list(const QString &key) const { return get(key).toStringList(); }

signals:
    void changed(const QString &key);

private:
    Prefs() = default;
    mutable QSettings m_settings;
    mutable QHash<QString, QVariant> m_cache;
};

inline Prefs &prefs() { return Prefs::instance(); }
