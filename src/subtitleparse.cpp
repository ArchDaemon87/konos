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
    static const QRegularExpression assTags(R"(\{[^}]*\})"), htmlTags(R"(<[^>]*>)");
    t.replace(assTags, QString());
    t.replace(htmlTags, QString());
    t.replace("\\N", " ").replace("\\n", " ").replace("\\h", " ");
    t.replace('\n', ' ');
    return t.simplified();
}

} // namespace

QList<SubtitleCue> parseSubtitleCues(const QByteArray &data)
{
    const QString text = decodeText(data);
    QList<SubtitleCue> out;

    if (text.contains("[Events]")) {
        // SSA/ASS: "Dialogue: layer,0:00:01.23,0:00:03.45,Style,Name,…,Text"
        static const QRegularExpression time(R"((\d+):(\d\d):(\d\d)[.:](\d\d))");
        auto ms = [](const QString &s) -> qint64 {
            const auto m = time.match(s);
            if (!m.hasMatch())
                return -1;
            return ((m.captured(1).toLongLong() * 60 + m.captured(2).toInt()) * 60 + m.captured(3).toInt()) * 1000 +
                   m.captured(4).toInt() * 10;
        };
        int textField = 9;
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
                for (int i = 0; i < fields.size(); ++i)
                    if (fields[i].trimmed().compare("Text", Qt::CaseInsensitive) == 0)
                        textField = i;
                continue;
            }
            if (!line.startsWith("Dialogue:", Qt::CaseInsensitive))
                continue;
            const QStringList parts = line.mid(9).split(',');
            if (parts.size() <= textField)
                continue;
            const qint64 a = ms(parts[1]), b = ms(parts[2]);
            if (a < 0 || b <= a)
                continue;
            const QString t = cleanLine(parts.mid(textField).join(','));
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
            const QString frac = (s.section('.', 1) + "000").left(3);
            return secs * 1000 + frac.toInt();
        };
        const QStringList lines = text.split('\n');
        for (int i = 0; i < lines.size(); ++i) {
            const auto m = cue.match(lines[i]);
            if (!m.hasMatch())
                continue;
            QStringList body;
            int j = i + 1;
            for (; j < lines.size() && !lines[j].trimmed().isEmpty(); ++j)
                body << lines[j].trimmed();
            const QString t = cleanLine(body.join(' '));
            const qint64 a = ms(m.captured(1)), b = ms(m.captured(2));
            if (!t.isEmpty() && b > a)
                out.append({a, b, t});
            i = j - 1;
        }
    }
    std::sort(out.begin(), out.end(), [](const SubtitleCue &a, const SubtitleCue &b) { return a.start < b.start; });
    return out;
}
