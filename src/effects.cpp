#include "effects.h"

#include <QCoreApplication>
#include <QSettings>

namespace {
struct EqPreset {
    const char *name;
    float preamp;
    float bands[Effects::kEqBandCount]; // 60, 170, 310, 600, 1k, 3k, 6k, 12k, 14k, 16k Hz
};

// Standard 10-band ISO equalizer presets (matching the classic media-player set).
constexpr EqPreset kEqPresets[] = {
    {"Flat",                12.0f, { 0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f,  0.0f}},
    {"Classical",           12.0f, {-1.1f, -1.1f, -1.1f, -1.1f, -1.1f, -1.1f, -7.0f, -7.0f, -7.0f, -9.6f}},
    {"Club",                 6.0f, {-1.1f, -1.1f,  8.0f,  5.6f,  5.6f,  5.6f,  3.2f, -1.1f, -1.1f, -1.1f}},
    {"Dance",                5.0f, { 9.6f,  7.2f,  2.4f, -1.1f, -1.1f, -5.6f, -7.2f, -7.2f, -1.1f, -1.1f}},
    {"Full bass",            5.0f, {-8.0f,  9.6f,  9.6f,  5.6f,  1.6f, -4.0f, -8.0f, -10.3f, -11.2f, -11.2f}},
    {"Full bass and treble", 4.0f, { 7.2f,  5.6f, -1.1f, -7.2f, -4.8f,  1.6f,  8.0f, 11.2f, 12.0f, 12.0f}},
    {"Full treble",          3.0f, {-9.6f, -9.6f, -9.6f, -4.0f,  2.4f, 11.2f, 16.0f, 16.0f, 16.0f, 16.7f}},
    {"Headphones",           4.0f, { 4.8f, 11.2f,  5.6f, -3.2f, -2.4f,  1.6f,  4.8f,  9.6f, 12.8f, 14.4f}},
    {"Large Hall",           5.0f, {10.3f, 10.3f,  5.6f,  5.6f, -1.1f, -4.8f, -4.8f, -4.8f, -1.1f, -1.1f}},
    {"Live",                 7.0f, {-4.8f, -1.1f,  4.0f,  5.6f,  5.6f,  5.6f,  4.0f,  2.4f,  2.4f,  2.4f}},
    {"Party",                6.0f, { 7.2f,  7.2f, -1.1f, -1.1f, -1.1f, -1.1f, -1.1f, -1.1f,  7.2f,  7.2f}},
    {"Pop",                  6.0f, {-1.6f,  4.8f,  7.2f,  8.0f,  5.6f, -1.1f, -2.4f, -2.4f, -1.6f, -1.6f}},
    {"Reggae",               8.0f, {-1.1f, -1.1f, -1.1f, -5.6f, -1.1f,  6.4f,  6.4f, -1.1f, -1.1f, -1.1f}},
    {"Rock",                 5.0f, { 8.0f,  4.8f, -5.6f, -8.0f, -3.2f,  4.0f,  8.8f, 11.2f, 11.2f, 11.2f}},
    {"Ska",                  6.0f, {-2.4f, -4.8f, -4.0f, -1.1f,  4.0f,  5.6f,  8.8f,  9.6f, 11.2f,  9.6f}},
    {"Soft",                 5.0f, { 4.8f,  1.6f, -1.1f, -2.4f, -1.1f,  4.0f,  8.0f,  9.6f, 11.2f, 12.0f}},
    {"Soft rock",            7.0f, { 4.0f,  4.0f,  2.4f, -1.1f, -4.0f, -5.6f, -3.2f, -1.1f,  2.4f,  8.8f}},
    {"Techno",               5.0f, { 8.0f,  5.6f, -1.1f, -5.6f, -4.8f, -1.1f,  8.0f,  9.6f,  9.6f,  8.8f}},
};
constexpr int kEqPresetCount = int(sizeof(kEqPresets) / sizeof(kEqPresets[0]));
} // namespace

bool EffectsData::videoAdjustDefault() const
{
    return hue == 0.0f && brightness == 1.0f && contrast == 1.0f && saturation == 1.0f && gamma == 1.0f &&
           sharpen == 0.0f;
}

Effects::Effects()
{
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(500);
    connect(&m_saveTimer, &QTimer::timeout, this, &Effects::save);
    if (QCoreApplication::instance())
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &Effects::flush);
}

void Effects::flush()
{
    if (m_saveTimer.isActive()) {
        m_saveTimer.stop();
        save();
    }
}

Effects &Effects::instance()
{
    static Effects e;
    return e;
}

void Effects::commit(Group group, bool live)
{
    m_saveTimer.start();
    emit changed(group, live);
}

void Effects::notifyChanged(Group group, bool live)
{
    emit changed(group, live);
}

void Effects::resetGroup(Group group)
{
    const EffectsData defaults;
    switch (group) {
    case Equalizer:
        m_data.eqEnabled = defaults.eqEnabled;
        m_data.eqPreset = defaults.eqPreset;
        m_data.eqPreamp = defaults.eqPreamp;
        m_data.eqBands = defaults.eqBands;
        m_data.eqTwoPass = defaults.eqTwoPass;
        break;
    case AudioFilters:
        m_data.compEnabled = false;
        m_data.compRmsPeak = defaults.compRmsPeak;
        m_data.compAttack = defaults.compAttack;
        m_data.compRelease = defaults.compRelease;
        m_data.compThreshold = defaults.compThreshold;
        m_data.compRatio = defaults.compRatio;
        m_data.compKnee = defaults.compKnee;
        m_data.compMakeup = defaults.compMakeup;
        m_data.spatialEnabled = false;
        m_data.spatialMode = defaults.spatialMode;
        m_data.reverbSize = defaults.reverbSize;
        m_data.reverbWidth = defaults.reverbWidth;
        m_data.reverbWet = defaults.reverbWet;
        m_data.reverbDry = defaults.reverbDry;
        m_data.reverbDamp = defaults.reverbDamp;
        m_data.widenEnabled = false;
        m_data.widenDelay = defaults.widenDelay;
        m_data.widenFeedback = defaults.widenFeedback;
        m_data.widenCrossfeed = defaults.widenCrossfeed;
        m_data.widenDry = defaults.widenDry;
        m_data.normalize = false;
        break;
    case VideoAdjust:
        m_data.hue = defaults.hue;
        m_data.brightness = defaults.brightness;
        m_data.contrast = defaults.contrast;
        m_data.saturation = defaults.saturation;
        m_data.gamma = defaults.gamma;
        m_data.sharpen = defaults.sharpen;
        break;
    case Crop:
        m_data.cropTop = m_data.cropBottom = m_data.cropLeft = m_data.cropRight = 0;
        break;
    case SubtitleStyle:
        m_data.subFont = defaults.subFont;
        m_data.subColor = defaults.subColor;
        m_data.subOutline = defaults.subOutline;
        m_data.subSize = defaults.subSize;
        m_data.subSizePixels = defaults.subSizePixels;
        m_data.subOutlineThickness = defaults.subOutlineThickness;
        m_data.subBackgroundOpacity = defaults.subBackgroundOpacity;
        m_data.subMargin = defaults.subMargin;
        m_data.subEmbeddedStyle = defaults.subEmbeddedStyle;
        break;
    }
    commit(group);
}

QStringList Effects::eqPresetNames()
{
    QStringList names;
    names.reserve(kEqPresetCount);
    for (int i = 0; i < kEqPresetCount; ++i)
        names << QString::fromLatin1(kEqPresets[i].name);
    return names;
}

QVector<float> Effects::eqPresetBands(int index)
{
    QVector<float> bands(kEqBandCount, 0.0f);
    if (index >= 0 && index < kEqPresetCount) {
        for (int i = 0; i < kEqBandCount; ++i)
            bands[i] = kEqPresets[index].bands[i];
    }
    return bands;
}

void Effects::applyEqPreset(int index)
{
    m_data.eqPreset = index;
    if (index >= 0 && index < kEqPresetCount) {
        m_data.eqPreamp = kEqPresets[index].preamp;
        for (int i = 0; i < kEqBandCount && i < m_data.eqBands.size(); ++i)
            m_data.eqBands[i] = kEqPresets[index].bands[i];
    }
    commit(Equalizer);
}

#define LOAD(field) m_data.field = s.value(#field, m_data.field).value<decltype(m_data.field)>()
#define SAVE(field) s.setValue(#field, m_data.field)

#define FIELDS(X)                                                                                        \
    X(eqEnabled); X(eqPreset); X(eqPreamp); X(eqTwoPass); X(compEnabled); X(compRmsPeak);               \
    X(compAttack); X(compRelease); X(compThreshold); X(compRatio); X(compKnee); X(compMakeup);           \
    X(spatialEnabled); X(spatialMode); X(reverbSize); X(reverbWidth); X(reverbWet); X(reverbDry);         \
    X(reverbDamp); X(widenEnabled); X(widenDelay); X(widenFeedback); X(widenCrossfeed); X(widenDry);      \
    X(normalize); X(hue); X(brightness); X(contrast); X(saturation); X(gamma); X(sharpen);               \
    X(cropTop); X(cropBottom); X(cropLeft); X(cropRight); X(cropLinkVertical); X(cropLinkHorizontal);    \
    X(subFont); X(subColor); X(subOutline); X(subSize); X(subSizePixels); X(subOutlineThickness);        \
    X(subBackgroundOpacity); X(subMargin); X(subEmbeddedStyle)

void Effects::load()
{
    m_saveTimer.stop();
    m_data = EffectsData{};
    QSettings s;
    s.beginGroup("effects");
    FIELDS(LOAD);
    if (!s.contains("subBackgroundOpacity") && s.value("subBackground").toBool())
        m_data.subBackgroundOpacity = 160; // was an on/off switch
    const QVariantList bands = s.value("eqBands").toList();
    if (bands.size() == m_data.eqBands.size())
        for (int i = 0; i < bands.size(); ++i)
            m_data.eqBands[i] = bands[i].toFloat();
    s.endGroup();
}

void Effects::save() const
{
    QSettings s;
    s.beginGroup("effects");
    FIELDS(SAVE);
    QVariantList bands;
    for (float b : m_data.eqBands)
        bands << b;
    s.setValue("eqBands", bands);
    s.endGroup();
}
