#include "subtitleparse.h"

#include <QRegularExpression>
#include <QStringDecoder>
#include <QStringList>

#include <algorithm>

namespace {

QString decodeText(const QByteArray &data)
{
    // UTF-8 (with or without BOM) or UTF-16 with BOM; otherwise Windows-1252,
    // which is what most older subtitle files are.
    auto utf = QStringDecoder::encodingForData(data);
    QStringDecoder dec(utf.value_or(QStringConverter::Utf8));
    QString text = dec(data);
    if (dec.hasError() && !utf) {
        QStringDecoder latin("windows-1252");
        text = latin.isValid() ? latin(data) : QString::fromLatin1(data);
    }
    return text;
}

QString cleanLine(QString t)
{
    if (t.contains('{')) {
        // Remove ASS vector drawing blocks ({\p1}...{\p0}) before general override tags.
        static const QRegularExpression assDraw(
            R"(\{[^}]*\\p[1-9]\d*(?![a-zA-Z])[^}]*\}.*?(?:\{[^}]*\\p0(?![a-zA-Z0-9])[^}]*\}|$))",
            QRegularExpression::DotMatchesEverythingOption);
        t.replace(assDraw, QString());
        static const QRegularExpression assTags(R"(\{[^}]*\})");
        t.replace(assTags, QString());
    }
    if (t.contains('<')) {
        static const QRegularExpression htmlTags(R"(<[^>]*>)");
        t.replace(htmlTags, QString());
    }
    if (t.contains('&')) {
        t.replace(QLatin1String("&nbsp;"), QLatin1String(" "));
        t.replace(QLatin1String("&lt;"), QLatin1String("<"));
        t.replace(QLatin1String("&gt;"), QLatin1String(">"));
        t.replace(QLatin1String("&quot;"), QLatin1String("\""));
        t.replace(QLatin1String("&#39;"), QLatin1String("'"));
        t.replace(QLatin1String("&apos;"), QLatin1String("'"));
        t.replace(QLatin1String("&amp;"), QLatin1String("&"));
    }
    t.replace("\\N", " ").replace("\\n", " ").replace("\\h", " ");
    t.replace('\n', ' ');
    return t.simplified();
}

bool isAssScript(const QString &text)
{
    static const QRegularExpression eventsHeader(R"((?:^|\r?\n)\s*\[Events\]\s*(?:\r?\n|$))",
                                                 QRegularExpression::CaseInsensitiveOption);
    return eventsHeader.match(text).hasMatch();
}

} // namespace

QList<SubtitleCue> parseSubtitleCues(const QByteArray &data)
{
    QString text = decodeText(data);
    text.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    text.replace(QChar('\r'), QChar('\n'));
    QList<SubtitleCue> out;

    if (isAssScript(text)) {
        // SSA/ASS: "Dialogue: layer,0:00:01.23,0:00:03.45,Style,Name,…,Text"
        static const QRegularExpression time(R"((\d+):(\d\d):(\d\d)[.:](\d\d))");
        auto ms = [](QStringView s) -> qint64 {
            const auto m = time.matchView(s);
            if (!m.hasMatch())
                return -1;
            return ((m.capturedView(1).toLongLong() * 60 + m.capturedView(2).toInt()) * 60 +
                    m.capturedView(3).toInt()) *
                       1000 +
                   m.capturedView(4).toInt() * 10;
        };
        int startField = 1, endField = 2, textField = 9;
        bool inEvents = false;
        for (const QString &raw : text.split('\n')) {
            const QString line = raw.trimmed();
            if (line.startsWith('[')) {
                inEvents = line.compare("[Events]", Qt::CaseInsensitive) == 0;
                continue;
            }
            if (!inEvents)
                continue;
            if (line.startsWith("Format:", Qt::CaseInsensitive)) {
                const QStringList fields = line.mid(7).split(',');
                for (int i = 0; i < fields.size(); ++i) {
                    const QString f = fields[i].trimmed();
                    if (f.compare("Start", Qt::CaseInsensitive) == 0)
                        startField = i;
                    else if (f.compare("End", Qt::CaseInsensitive) == 0)
                        endField = i;
                    else if (f.compare("Text", Qt::CaseInsensitive) == 0)
                        textField = i;
                }
                continue;
            }
            if (!line.startsWith("Dialogue:", Qt::CaseInsensitive))
                continue;
            // Split only up to textField commas so dialogue text stays intact.
            const QString body = line.mid(9);
            QList<QStringView> parts;
            parts.reserve(textField + 1);
            qsizetype pos = 0;
            for (int f = 0; f < textField; ++f) {
                const qsizetype comma = body.indexOf(',', pos);
                if (comma < 0)
                    break;
                parts.append(QStringView(body).sliced(pos, comma - pos));
                pos = comma + 1;
            }
            if (parts.size() < textField)
                continue;
            parts.append(QStringView(body).sliced(pos));
            if (startField >= parts.size() || endField >= parts.size() || textField >= parts.size())
                continue;
            const qint64 a = ms(parts[startField]), b = ms(parts[endField]);
            if (a < 0 || b <= a)
                continue;
            const QString t = cleanLine(parts[textField].toString());
            if (!t.isEmpty())
                out.append({a, b, t});
        }
    } else {
        // SRT / WebVTT: "00:00:01,234 --> 00:00:03,456" then text up to a blank line.
        static const QRegularExpression cue(
            R"(((?:\d+:)?\d{1,2}:\d\d[.,]\d{1,3})\s*-->\s*((?:\d+:)?\d{1,2}:\d\d[.,]\d{1,3}))");
        auto ms = [](QString s) -> qint64 {
            s.replace(',', '.');
            const QStringList hms = s.section('.', 0, 0).split(':');
            qint64 secs = 0;
            for (const QString &p : hms)
                secs = secs * 60 + p.toLongLong();
            const QString frac = QString(s.section('.', 1) + "000").left(3);
            return secs * 1000 + frac.toInt();
        };
        const QStringList lines = text.split('\n');
        auto isDigitsOnly = [](const QString &s) {
            if (s.isEmpty())
                return false;
            for (const QChar ch : s)
                if (!ch.isDigit())
                    return false;
            return true;
        };
        for (int i = 0; i < lines.size(); ++i) {
            const auto m = cue.match(lines[i]);
            if (!m.hasMatch())
                continue;
            QStringList body;
            int j = i + 1;
            for (; j < lines.size(); ++j) {
                const QString trimmed = lines[j].trimmed();
                if (trimmed.isEmpty() || cue.match(trimmed).hasMatch())
                    break;
                // Stop before a cue number immediately followed by a new timestamp line
                // when an SRT file omits the blank separator line.
                if (isDigitsOnly(trimmed) && j + 1 < lines.size() && cue.match(lines[j + 1]).hasMatch())
                    break;
                body << trimmed;
            }
            const QString t = cleanLine(body.join(' '));
            const qint64 a = ms(m.captured(1)), b = ms(m.captured(2));
            if (!t.isEmpty() && b > a)
                out.append({a, b, t});
            i = j - 1;
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const SubtitleCue &a, const SubtitleCue &b) { return a.start < b.start; });
    return out;
}
