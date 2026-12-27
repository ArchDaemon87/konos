#include "profiles.h"
#include "effects.h"
#include "prefs.h"
#include "shortcuts.h"
#include "theme.h"
#include "widgets.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSettings>

Profiles &Profiles::instance()
{
    static Profiles p;
    return p;
}

bool Profiles::isShared(const QString &key)
{
    static const QStringList shared = {"profiles/", "session/", "window/", "updates/", "opensubtitles/",
                                       "onboarding/", "library/", "sort/"};
    for (const QString &prefix : shared)
        if (key.startsWith(prefix))
            return true;
    return false;
}

QStringList Profiles::names() const
{
    const QStringList saved = QSettings().value("profiles/names").toStringList();
    return saved.isEmpty() ? QStringList{tr("Movies"), tr("Shows"), tr("Music"), tr("Work")} : saved;
}

QString Profiles::current() const
{
    const QString c = QSettings().value("profiles/current").toString();
    return c.isEmpty() ? names().value(0) : c;
}

void Profiles::setNames(const QStringList &names)
{
    QSettings().setValue("profiles/names", names);
}

QString Profiles::fileFor(const QString &name) const
{
    static const QRegularExpression unsafe("[^\\w\\- ]");
    QString safe = name;
    safe.replace(unsafe, "_");
    // Avoid collisions between names that sanitize identically (e.g. "Rock/Pop" vs "Rock:Pop").
    if (safe != name)
        safe += '-' + QString::fromLatin1(QCryptographicHash::hash(name.toUtf8(), QCryptographicHash::Sha1).toHex().left(8));
    return QFileInfo(QSettings().fileName()).path() + "/profiles/" + safe + ".conf";
}

void Profiles::saveCurrent() const
{
    fx().flush();
    QDir().mkpath(QFileInfo(fileFor(current())).path());
    QSettings main;
    QSettings out(fileFor(current()), QSettings::IniFormat);
    out.clear();
    for (const QString &key : main.allKeys())
        if (!isShared(key))
            out.setValue(key, main.value(key));
    out.sync();
}

void Profiles::switchTo(const QString &name)
{
    if (name == current() || !names().contains(name))
        return;
    saveCurrent();
    QSettings main;
    QStringList changedKeys;
    if (QFile::exists(fileFor(name))) {
        QSettings in(fileFor(name), QSettings::IniFormat);
        const QStringList wanted = in.allKeys();
        for (const QString &key : main.allKeys())
            if (!isShared(key) && !wanted.contains(key)) {
                main.remove(key);
                changedKeys << key;
            }
        for (const QString &key : wanted) {
            if (isShared(key))
                continue;
            const QVariant v = in.value(key);
            const QVariant cur = main.value(key);
            if (!main.contains(key) || cur.typeId() == QMetaType::QStringList || v.typeId() == QMetaType::QStringList ||
                cur != v) {
                main.setValue(key, v);
                changedKeys << key;
            }
        }
    }
    // A profile used for the first time starts as a copy of the settings in use.
    main.setValue("profiles/current", name);
    main.sync();
    prefs().reload();
    Shortcuts::instance().reload();

    // Tell everything that reads these settings.
    for (const QString &key : changedKeys)
        emit prefs().changed(key);
    Theme::loadSaved();
    const EffectsData before = fx().data();
    fx().load();
    const EffectsData &after = fx().data();
    const bool eqChanged = before.eqEnabled != after.eqEnabled || before.eqPreset != after.eqPreset ||
                           before.eqPreamp != after.eqPreamp || before.eqBands != after.eqBands ||
                           before.eqTwoPass != after.eqTwoPass;
    const bool audioChanged = before.compEnabled != after.compEnabled || before.compRmsPeak != after.compRmsPeak ||
                              before.compAttack != after.compAttack || before.compRelease != after.compRelease ||
                              before.compThreshold != after.compThreshold || before.compRatio != after.compRatio ||
                              before.compKnee != after.compKnee || before.compMakeup != after.compMakeup ||
                              before.spatialEnabled != after.spatialEnabled || before.spatialMode != after.spatialMode ||
                              before.reverbSize != after.reverbSize || before.reverbWidth != after.reverbWidth ||
                              before.reverbWet != after.reverbWet || before.reverbDry != after.reverbDry ||
                              before.reverbDamp != after.reverbDamp || before.widenEnabled != after.widenEnabled ||
                              before.widenDelay != after.widenDelay || before.widenFeedback != after.widenFeedback ||
                              before.widenCrossfeed != after.widenCrossfeed || before.widenDry != after.widenDry ||
                              before.normalize != after.normalize;
    const bool videoChanged = before.hue != after.hue || before.brightness != after.brightness ||
                              before.contrast != after.contrast || before.saturation != after.saturation ||
                              before.gamma != after.gamma || before.sharpen != after.sharpen;
    const bool cropChanged = before.cropTop != after.cropTop || before.cropBottom != after.cropBottom ||
                             before.cropLeft != after.cropLeft || before.cropRight != after.cropRight ||
                             before.cropLinkVertical != after.cropLinkVertical ||
                             before.cropLinkHorizontal != after.cropLinkHorizontal;
    const bool subChanged = before.subFont != after.subFont || before.subColor != after.subColor ||
                            before.subOutline != after.subOutline || before.subSize != after.subSize ||
                            before.subSizePixels != after.subSizePixels ||
                            before.subOutlineThickness != after.subOutlineThickness ||
                            before.subBackgroundOpacity != after.subBackgroundOpacity ||
                            before.subMargin != after.subMargin || before.subEmbeddedStyle != after.subEmbeddedStyle;
    if (eqChanged)
        fx().notifyChanged(Effects::Equalizer);
    if (audioChanged)
        fx().notifyChanged(Effects::AudioFilters);
    if (videoChanged)
        fx().notifyChanged(Effects::VideoAdjust);
    if (cropChanged)
        fx().notifyChanged(Effects::Crop);
    if (subChanged)
        fx().notifyChanged(Effects::SubtitleStyle);
    emit Shortcuts::instance().changed();
    emit changed();
}

bool Profiles::create(const QString &rawName)
{
    const QString name = rawName.trimmed();
    if (name.isEmpty() || names().contains(name, Qt::CaseInsensitive))
        return false;
    saveCurrent();
    QFile::remove(fileFor(name)); // a leftover from a deleted profile of that name
    setNames(names() << name);
    switchTo(name); // no file yet: it keeps the settings in use
    return true;
}

bool Profiles::remove(const QString &name)
{
    if (name == current() || !names().contains(name) || names().size() < 2)
        return false;
    QStringList list = names();
    list.removeAll(name);
    setNames(list);
    QFile::remove(fileFor(name));
    emit changed();
    return true;
}

// ---------------------------------------------------------------------------
// NewProfileOverlay

NewProfileOverlay::NewProfileOverlay(QWidget *window) : PanelOverlay(tr("New Profile"), {520, 270}, window)
{
    auto *intro = Dialog::caption(tr("A new profile starts as a copy of the settings in use (“%1”). Change "
                                "anything after switching to it; the other profiles keep theirs.")
                                 .arg(Profiles::instance().current()));
    body()->addWidget(intro);
    auto *name = new QLineEdit;
    name->setPlaceholderText(tr("Name, like “Late Night”"));
    name->setFixedHeight(38);
    body()->addWidget(name);
    auto *status = new QLabel;
    status->setProperty("role", "dim");
    body()->addWidget(status);
    body()->addStretch();
    auto *foot = new QHBoxLayout;
    foot->addStretch();
    auto *cancel = Dialog::button(tr("Cancel"));
    auto *create = Dialog::button(tr("Create and Switch"), true);
    foot->addWidget(cancel);
    foot->addWidget(create);
    body()->addLayout(foot);
    connect(cancel, &QPushButton::clicked, this, &PanelOverlay::close);
    auto go = [this, name, status] {
        if (Profiles::instance().create(name->text()))
            close();
        else
            status->setText(name->text().trimmed().isEmpty() ? tr("Give it a name first.")
                                                             : tr("There's already a profile called that."));
    };
    connect(create, &QPushButton::clicked, this, go);
    connect(name, &QLineEdit::returnPressed, this, go);
    name->setFocus();
}
