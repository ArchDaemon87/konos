#pragma once

#include <QByteArray>
#include <QList>
#include <QString>
#include <QtGlobal>

// One timed line of a subtitle track.
struct SubtitleCue {
    qint64 start, end; // milliseconds
    QString text;      // one line, formatting removed
};

// Parses SRT, WebVTT or SSA/ASS data into cues sorted by start time.
// Empty or malformed cues are dropped; the result is empty when nothing timed
// was found. Kept free of Qt GUI/network code so it can be tested on its own.
QList<SubtitleCue> parseSubtitleCues(const QByteArray &data);
