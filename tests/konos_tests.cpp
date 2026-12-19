#include <QAction>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QRegularExpression>
#include <QSettings>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

#include "audiospectrum.h"
#include "collation.h"
#include "database.h"
#include "datafile.h"
#include "drives.h"
#include "durations.h"
#include "filedialogs.h"
#include "filepicker.h"
#include "librarylocation.h"
#include "libraryview.h"
#include "locations.h"
#include "mainwindow.h"
#include "mediadialogs.h"
#include "musicindex.h"
#include "player.h"
#include "portalfilepicker.h"
#include "prefs.h"
#include "shortcuts.h"
#include "subtitlecues.h"
#include "subtitleparse.h"
#include "taglibopen.h"
#include "theme.h"
#include "translator.h"
#include "waveform.h"
#include <taglib/fileref.h>
#include <taglib/tag.h>
#include <taglib/tpropertymap.h>

namespace {

bool writeBytes(const QString &path, const QByteArray &contents)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

int lineCount(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

// A hyprctl that answers with response.json beside it and counts its calls.
QString fakeHyprctl(const QString &directory)
{
    const QString command = directory + "/hyprctl";
    writeBytes(command, "#!/bin/bash\necho >> '" + directory.toUtf8() + "/calls'\ncat '" + directory.toUtf8() +
                            "/response.json'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

QJsonObject readCatalog(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

// The placeholders in a text, sorted: %1 to %99, and the count (%n, %Ln).
QStringList placeholders(const QString &text)
{
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Every text the sources hand to qsTr() or tr(), and whether a call passes it
// a count. Walks code a token at a time, skipping comments and raw string literals.
QMap<QString, bool> translatables(const QString &folder, QStringList *problems)
{
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == 'R' && i + 1 < code.size() && code[i + 1] == '"') {
                const qsizetype open = code.indexOf('(', i + 2);
                if (open < 0) {
                    ++i;
                    continue;
                }
                const QString delim = code.mid(i + 2, open - (i + 2));
                const QString close = ')' + delim + '"';
                const qsizetype end = code.indexOf(close, open + 1);
                if (end < 0)
                    break;
                i = end + close.size();
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                if ((word != "qsTr" && word != "tr") || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}

class FakeFilePicker : public FilePicker {
public:
    Request lastRequest;
    QStringList reply;
    QString error;

    void pick(const Request &request, Callback callback) override
    {
        lastRequest = request;
        if (callback)
            callback(reply, error);
    }
};

} // namespace

// Unit tests for the parts of Konos that are plain logic: version ordering
// (which decides whether an update is offered), subtitle parsing (SRT, WebVTT
// and SSA/ASS), which files count as what, and where a library request lands.
// None of it needs a window, libVLC or a network.
class KonosTests : public QObject
{
    Q_OBJECT
private slots:
    void srtParsesCues();
    void srtWithBracketedEventsText();
    void vttParsesCues();
    void assParsesCues();
    void assReorderedColumnsAndCommasInText();
    void windows1252FallsBack();
    void cuesAreSortedAndInvalidOnesDropped();
    void simultaneousCuesPreserveOrder();
    void nonSubtitleDataGivesNothing();
    void dataFileRoundTripAndRecovery();
    void prefsCacheAndReload();
    void fileKinds_data();
    void fileKinds();
    void urlsAreToldApartFromPaths();
    void sectionsHaveANameAndAnIcon();
    void musicMeansArtists();
    void textSortsTheWayTheLibraryDoes();
    void themeFallsBack();
    void themeReadsThePaletteAndTextSize();
    void themeAsksHyprlandAgainOnlyWhenItReloads();
    void themeReachesHyprlandOnceItListens();
    void translatorFallsBackToEnglish();
    void translatorFollowsTheLanguageFile();
    void translatorSeesAFirstPick();
    void translatorPicksPluralForms();
    void englishCatalogListsEveryString();
    void catalogsMatchTheEnglishOne();
    void portalFiltersParseQtFormat();
    void fileDialogsDelegateToInjectedPicker();
    void playerOpenPausedDoesNotStartPlayback();
    void mountedDriveFiltering();
    void videosDropdownDefaultsAndViews();
    void deleteFilesFromDriveSafelyCleansEmptySubdirs();
    void musicExclusionAndLibraryForget();
    void nativeSpectrumFftSeparatesFrequencies();
    void tagLibReadsAudioTagsAndDuration();
    void nativeSubtitleCueLookupHandlesOverlapAndDelay();
    void libavWaveformAndDurationProbe();
    void libavThumbnailAndEmbeddedSubtitleExtract();
    void convertProfilesBuildVaapiAndCpuArgs();
    void sqliteMigrationAndPersistence();
    void windowLoadsAndAnswersTheKeyboard();
};

void KonosTests::srtParsesCues()
{
    const QByteArray data =
        "1\r\n"
        "00:00:01,000 --> 00:00:02,500\r\n"
        "<i>Hello</i>\r\n"
        "\r\n"
        "2\r\n"
        "00:00:03,000 --> 00:00:04,000\r\n"
        "Second line\r\n"
        "continues here\r\n"
        "\r\n";

    const auto cues = parseSubtitleCues(data);
    QCOMPARE(int(cues.size()), 2);
    QCOMPARE(cues[0].start, qint64(1000));
    QCOMPARE(cues[0].end, qint64(2500));
    QCOMPARE(cues[0].text, QStringLiteral("Hello"));
    QCOMPARE(cues[1].start, qint64(3000));
    QCOMPARE(cues[1].text, QStringLiteral("Second line continues here"));
}

void KonosTests::srtWithBracketedEventsText()
{
    // A literal "[Events]" inside SRT dialogue must not trick detection into ASS mode.
    const QByteArray data =
        "1\n"
        "00:00:01,000 --> 00:00:02,000\n"
        "See [Events] tonight\n"
        "\n";

    const auto cues = parseSubtitleCues(data);
    QCOMPARE(int(cues.size()), 1);
    QCOMPARE(cues[0].text, QStringLiteral("See [Events] tonight"));
}

void KonosTests::vttParsesCues()
{
    const QByteArray data =
        "WEBVTT\n"
        "\n"
        "00:00:00.500 --> 00:00:01.500\n"
        "Hi there\n";

    const auto cues = parseSubtitleCues(data);
    QCOMPARE(int(cues.size()), 1);
    QCOMPARE(cues[0].start, qint64(500));
    QCOMPARE(cues[0].end, qint64(1500));
    QCOMPARE(cues[0].text, QStringLiteral("Hi there"));
}

void KonosTests::assParsesCues()
{
    const QByteArray data =
        "[Script Info]\n"
        "Title: test\n"
        "\n"
        "[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:01.00,0:00:02.50,Default,,0,0,0,,{\\i1}Hello{\\i0}\n";

    const auto cues = parseSubtitleCues(data);
    QCOMPARE(int(cues.size()), 1);
    QCOMPARE(cues[0].start, qint64(1000));
    QCOMPARE(cues[0].end, qint64(2500));
    QCOMPARE(cues[0].text, QStringLiteral("Hello"));
}

void KonosTests::assReorderedColumnsAndCommasInText()
{
    const QByteArray data =
        "[Script Info]\n"
        "[Events]\n"
        "Format: Style, Start, End, Text\n"
        "Dialogue: Default,0:00:02.50,0:00:05.00,One, two, three\\Nfour\n";

    const auto cues = parseSubtitleCues(data);
    QCOMPARE(int(cues.size()), 1);
    QCOMPARE(cues[0].start, qint64(2500));
    QCOMPARE(cues[0].end, qint64(5000));
    QCOMPARE(cues[0].text, QStringLiteral("One, two, three four"));
}

void KonosTests::windows1252FallsBack()
{
    // 0xE9 is 'é' in Windows-1252 and invalid on its own in UTF-8.
    const QByteArray data =
        "1\n"
        "00:00:01,000 --> 00:00:02,000\n"
        "caf\xE9\n"
        "\n";

    const auto cues = parseSubtitleCues(data);
    QCOMPARE(int(cues.size()), 1);
    QCOMPARE(cues[0].text, QString::fromUtf8("café"));
}

void KonosTests::cuesAreSortedAndInvalidOnesDropped()
{
    const QByteArray data =
        "1\n"
        "00:00:05,000 --> 00:00:06,000\n"
        "Later\n"
        "\n"
        "2\n"
        "00:00:01,000 --> 00:00:02,000\n"
        "Earlier\n"
        "\n"
        "3\n"
        "00:00:09,000 --> 00:00:08,000\n"
        "Ends before it starts\n"
        "\n";

    const auto cues = parseSubtitleCues(data);
    QCOMPARE(int(cues.size()), 2);
    QCOMPARE(cues[0].text, QStringLiteral("Earlier"));
    QCOMPARE(cues[1].text, QStringLiteral("Later"));
}

void KonosTests::simultaneousCuesPreserveOrder()
{
    const QByteArray data =
        "1\n"
        "00:00:02,000 --> 00:00:04,000\n"
        "First\n"
        "\n"
        "2\n"
        "00:00:02,000 --> 00:00:04,000\n"
        "Second\n"
        "\n"
        "3\n"
        "00:00:02,000 --> 00:00:04,000\n"
        "Third\n"
        "\n";

    const auto cues = parseSubtitleCues(data);
    QCOMPARE(int(cues.size()), 3);
    QCOMPARE(cues[0].text, QStringLiteral("First"));
    QCOMPARE(cues[1].text, QStringLiteral("Second"));
    QCOMPARE(cues[2].text, QStringLiteral("Third"));
}

void KonosTests::nonSubtitleDataGivesNothing()
{
    QVERIFY(parseSubtitleCues("just some text\nwith no timings\n").isEmpty());
}

void KonosTests::dataFileRoundTripAndRecovery()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const QString nested = dir.filePath("sub/data.json");
    QVERIFY(DataFile::readJson(nested).isEmpty());
    const int asideBefore = int(DataFile::setAside().size());

    QJsonObject obj{{"answer", 42}, {"name", "Konos"}};
    QVERIFY(DataFile::write(nested, QJsonDocument(obj).toJson(QJsonDocument::Compact)));
    const QJsonObject loaded = DataFile::readJson(nested);
    QCOMPARE(loaded.value("answer").toInt(), 42);
    QCOMPARE(loaded.value("name").toString(), QStringLiteral("Konos"));
    QCOMPARE(int(DataFile::setAside().size()), asideBefore);

    // Corrupt JSON is moved aside to <name>.broken-* and readJson returns {}.
    QVERIFY(DataFile::write(nested, QByteArray("{not valid json")));
    QVERIFY(DataFile::readJson(nested).isEmpty());
    QVERIFY(!QFile::exists(nested));
    QCOMPARE(int(DataFile::setAside().size()), asideBefore + 1);
    QVERIFY(QFile::exists(DataFile::setAside().last()));
}

void KonosTests::prefsCacheAndReload()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    QCoreApplication::setOrganizationName("KonosUnitTest");
    QCoreApplication::setApplicationName("KonosUnitTest");
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, dir.path());

    Prefs &p = Prefs::instance();
    QCOMPARE(p.integer("ui/autoHideMs"), 2500);
    QCOMPARE(p.flag("ui/startInLibrary"), true);

    QSignalSpy spy(&p, &Prefs::changed);
    p.set("ui/autoHideMs", 4000);
    QCOMPARE(p.integer("ui/autoHideMs"), 4000);
    QCOMPARE(int(spy.count()), 1);

    // Setting the same value again is a no-op and does not re-emit changed().
    p.set("ui/autoHideMs", 4000);
    QCOMPARE(int(spy.count()), 1);

    // External writes to QSettings (e.g. profile switch) become visible after reload().
    {
        QSettings ext;
        ext.setValue("ui/autoHideMs", 1200);
        ext.sync();
    }
    QCOMPARE(p.integer("ui/autoHideMs"), 4000); // still served from cache
    p.reload();
    QCOMPARE(p.integer("ui/autoHideMs"), 1200);
}

// ---------------------------------------------------------------- locations

void KonosTests::fileKinds_data()
{
    QTest::addColumn<QString>("path");
    QTest::addColumn<QString>("what"); // "", "video", "audio", "playlist" or "subtitle"

    QTest::newRow("mkv") << "movie.mkv" << "video";
    QTest::newRow("suffix case is ignored") << "MOVIE.MKV" << "video";
    QTest::newRow("flac") << "song.flac" << "audio";
    QTest::newRow("audiobook") << "book.m4b" << "audio";
    QTest::newRow("m3u") << "list.m3u" << "playlist";
    QTest::newRow("m3u8 is a playlist, not audio") << "radio.m3u8" << "playlist";
    QTest::newRow("vtt") << "cues.vtt" << "subtitle";
    QTest::newRow("txt counts as a subtitle here") << "notes.txt" << "subtitle";
    QTest::newRow("no suffix") << "README" << "";
    QTest::newRow("a dot in a folder name is not a suffix") << "My.Movies" << "";
    QTest::newRow("a suffix only counts at the end") << "movie.mkv.part" << "";
}

void KonosTests::fileKinds()
{
    QFETCH(QString, path);
    QFETCH(QString, what);

    QCOMPARE(locations::isVideo(path), what == "video");
    QCOMPARE(locations::isAudio(path), what == "audio");
    QCOMPARE(locations::isPlaylist(path), what == "playlist");
    QCOMPARE(locations::isSubtitle(path), what == "subtitle");
    // One thing cannot be two kinds at once.
    const int kinds = (what == "video") + (what == "audio") + (what == "playlist") + (what == "subtitle");
    QCOMPARE(kinds <= 1, true);
}

void KonosTests::urlsAreToldApartFromPaths()
{
    QVERIFY(locations::isUrl("https://radio.example/live"));
    QVERIFY(locations::isUrl("rtsp://example/stream"));
    QVERIFY(!locations::isUrl("file:///home/x/movie.mp4"));
    QVERIFY(!locations::isUrl("/home/x/movie.mp4"));
    QVERIFY(!locations::isUrl("C:/media/movie.mp4")); // a drive letter is not a scheme

    QCOMPARE(locations::suffix("A.B.C.FLAC"), QString("flac"));

    // A URL to a song is audio; any other URL is a stream.
    QCOMPARE(locations::kindFor("https://host/song.mp3"), EntryKind::Audio);
    QCOMPARE(locations::kindFor("https://host/live"), EntryKind::Stream);
    QCOMPARE(locations::kindFor("song.flac"), EntryKind::Audio);
    QCOMPARE(locations::kindFor("movie.mkv"), EntryKind::Video);
}

// ---------------------------------------------------------------- the library's places

void KonosTests::sectionsHaveANameAndAnIcon()
{
    QCOMPARE(sectionName(Section::Home), QString("Home"));
    QCOMPARE(sectionName(Section::Queue), QString("Play Queue"));
    QCOMPARE(sectionIcon(Section::Music), QString("music"));
    QCOMPARE(sectionIcon(Section::Queue), QString("queue"));

    // Every section has both: a blank title or icon is a blank row in the sidebar.
    for (Section s : {Section::Home, Section::Videos, Section::Music, Section::Network, Section::Playlists,
                      Section::Recent, Section::Queue}) {
        QVERIFY(!sectionName(s).isEmpty());
        QVERIFY(!sectionIcon(s).isEmpty());
    }
}

void KonosTests::musicMeansArtists()
{
    // Music has no root page: asking for it without a view lands on Artists.
    Location music(Section::Music);
    QCOMPARE(normalized(music).music, QString("artists"));

    // A view that was asked for is left alone.
    Location albums(Section::Music, {}, {}, "albums");
    QCOMPARE(normalized(albums).music, QString("albums"));

    // A music folder (Home's frequent folders) opens under Folders, path and all.
    Location folder(Section::Music, "/home/x/Music/Led Zeppelin");
    const Location opened = normalized(folder);
    QCOMPARE(opened.music, QString("folders"));
    QCOMPARE(opened.path, QString("/home/x/Music/Led Zeppelin"));

    // Other sections are not rewritten.
    const Location videos(Section::Videos, "/home/x/Films");
    QCOMPARE(normalized(videos).music, QString());
    QCOMPARE(normalized(videos).section, Section::Videos);
}

void KonosTests::textSortsTheWayTheLibraryDoes()
{
    // Numbers compare as numbers, so an album's "Part 10" comes after "Part 2".
    QVERIFY(textBefore("Part 2", "Part 10"));
    QVERIFY(!textBefore("Part 10", "Part 2"));
    // Case is ignored: these are the same word.
    QVERIFY(!textBefore("apple", "Apple"));
    QVERIFY(!textBefore("Apple", "apple"));
    QVERIFY(textBefore("album", "Album 2"));
    QVERIFY(textBefore("Body Census", "Born Again"));
}

void KonosTests::themeFallsBack()
{
    QTemporaryDir dir;
    Theme t(dir.path());
    t.setMode(Theme::Omarchy);
    t.setAccentIndex(9);
    QCOMPARE(t.omarchyAccent(), QColor("#FFD60A"));
    QCOMPARE(t.accent(), QColor("#FFD60A"));
    QCOMPARE(t.onAccent(), QColor(0x16, 0x16, 0x16));
    QVERIFY(t.isDark());
    QVERIFY(!t.omarchyLight());
    QCOMPARE(t.radius(), 0);
    QCOMPARE(t.smallRadius(), 0);
    QCOMPARE(t.textSize(), 12);
}

void KonosTests::themeReadsThePaletteAndTextSize()
{
    QTemporaryDir dir;
    QVERIFY(QDir(dir.path()).mkpath("theme"));
    QVERIFY(writeBytes(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                          "theme_type = \"dark\"\n"
                                                          "accent = \"#112233\"\n"
                                                          "bg = #fafafa # paper\n"
                                                          "foreground = '#202020'\n"
                                                          "color1 = \"#aa0000\"\n"));
    QVERIFY(writeBytes(dir.path() + "/theme/shell.toml", "[font]\nbase-size = 14\n"));
    QVERIFY(writeBytes(dir.path() + "/user-shell.toml", "[font]\nbase-size = 15 # override\n"));

    Theme t(dir.path(), nullptr, {}, {}, dir.path() + "/user-shell.toml");
    t.setMode(Theme::Omarchy);
    t.setAccentIndex(9);
    QCOMPARE(t.omarchyAccent(), QColor("#112233"));
    QCOMPARE(t.onAccent(), QColor(0xf5, 0xf5, 0xf5));
    QCOMPARE(t.omarchyColor("background"), QColor("#fafafa"));
    QCOMPARE(t.omarchyColor("foreground"), QColor("#202020"));
    QCOMPARE(t.omarchyColor("red"), QColor("#aa0000"));
    QVERIFY(t.omarchyLight());
    QVERIFY(!t.isDark());
    QCOMPARE(t.textSize(), 15);
    QVERIFY(t.styleSheet().contains("font-size: 16px;"));
}

void KonosTests::themeAsksHyprlandAgainOnlyWhenItReloads()
{
    QTemporaryDir dir, hypr;
    const QString command = fakeHyprctl(hypr.path());
    QVERIFY(writeBytes(hypr.filePath("response.json"), "{\"int\":4}"));
    QLocalServer events;
    QVERIFY(events.listen(hypr.filePath("events.sock")));

    // Once on start, and once more when the event socket connects.
    Theme t(dir.path(), nullptr, command, events.fullServerName());
    QTRY_VERIFY(events.hasPendingConnections());
    QLocalSocket *hyprland = events.nextPendingConnection();
    QTRY_COMPARE(lineCount(hypr.filePath("calls")), 2);
    QTRY_COMPARE(t.radius(), 4);
    QCOMPARE(t.smallRadius(), 4);

    QVERIFY(writeBytes(hypr.filePath("response.json"), "{\"int\":10}"));
    QTest::qWait(300);
    QCOMPARE(lineCount(hypr.filePath("calls")), 2);
    // Events arrive in pieces; only a whole configreloaded line counts.
    hyprland->write("activewindow>>kitty,~\nconfigrel");
    hyprland->flush();
    QTest::qWait(100);
    QCOMPARE(lineCount(hypr.filePath("calls")), 2);
    hyprland->write("oaded>>\n");
    QTRY_COMPARE(t.radius(), 10);
    QCOMPARE(t.smallRadius(), 4);
    QCOMPARE(lineCount(hypr.filePath("calls")), 3);
}

void KonosTests::themeReachesHyprlandOnceItListens()
{
    QTemporaryDir dir, hypr;
    const QString command = fakeHyprctl(hypr.path());
    QVERIFY(writeBytes(hypr.filePath("response.json"), "{\"int\":4}"));
    Theme t(dir.path(), nullptr, command, hypr.filePath("events.sock"));
    QTRY_COMPARE(t.radius(), 4);

    QVERIFY(writeBytes(hypr.filePath("response.json"), "{\"int\":8}"));
    QLocalServer events;
    QVERIFY(events.listen(hypr.filePath("events.sock")));
    QTRY_VERIFY_WITH_TIMEOUT(events.hasPendingConnections(), 5000);
    QTRY_COMPARE(t.radius(), 8);
}

void KonosTests::translatorFallsBackToEnglish()
{
    QTemporaryDir dir;
    Translator translator(dir.path() + "/language", dir.path());
    QCOMPARE(translator.language(), QString("en"));
    QVERIFY(translator.translate("Main", "Save").isNull());
}

void KonosTests::translatorFollowsTheLanguageFile()
{
    QTemporaryDir dir;
    QVERIFY(writeBytes(dir.path() + "/language", "pt-BR\n"));
    QVERIFY(writeBytes(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
    QVERIFY(writeBytes(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

    Translator translator(dir.path() + "/language", dir.path());
    QCOMPARE(translator.language(), QString("pt-BR"));
    QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
    QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
    QVERIFY(translator.translate("Main", "Quit").isNull());
}

void KonosTests::translatorSeesAFirstPick()
{
    QTemporaryDir dir;
    QVERIFY(writeBytes(dir.path() + "/da.json", R"({"Save": "Gem"})"));
    Translator translator(dir.path() + "/omarchy/language", dir.path());
    QVERIFY(QDir(dir.path()).mkpath("omarchy"));
    QVERIFY(writeBytes(dir.path() + "/omarchy/language", "da\n"));
    QTRY_COMPARE(translator.translate("Main", "Save"), QString("Gem"));
}

void KonosTests::translatorPicksPluralForms()
{
    QTemporaryDir dir;
    QVERIFY(writeBytes(dir.path() + "/language", "ru\n"));
    QVERIFY(writeBytes(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                    "%n files": {"one": "%n file", "other": "%n files"}})"));
    QVERIFY(writeBytes(
        dir.path() + "/ru.json",
        R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

    Translator translator(dir.path() + "/language", dir.path());
    QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
    QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
    QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
    // An untranslated counted string falls back to English, with English rules.
    QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
}

void KonosTests::englishCatalogListsEveryString()
{
    const QString sources = QFileInfo(QFINDTESTDATA("../src/main.cpp")).absolutePath();
    QStringList problems;
    const QMap<QString, bool> used = translatables(sources, &problems);
    const QJsonObject english = readCatalog(sources + "/i18n/en.json");
    for (auto it = used.begin(); it != used.end(); ++it) {
        const QJsonValue value = english.value(it.key());
        if (value.isUndefined())
            problems << "missing from en.json: " + it.key();
        else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"} ||
                                value.toObject().value("other").toString() != it.key()))
            problems << "counted, so needs its one and other forms: " + it.key();
        else if (!it.value() && value.toString() != it.key())
            problems << "should be itself: " + it.key();
    }
    for (const QString &key : english.keys())
        if (!used.contains(key))
            problems << "in en.json but no source translates it: " + key;
    QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
}

void KonosTests::catalogsMatchTheEnglishOne()
{
    const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
    const QJsonObject english = readCatalog(folder + "/en.json");
    QStringList problems;
    for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
        const QString code = file.completeBaseName();
        const QJsonObject catalog = readCatalog(file.filePath());
        if (catalog.isEmpty())
            problems << code + ": not a JSON object, or empty";
        QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
        for (long long n = 0; n <= 1000; ++n)
            categories << Translator::pluralCategory(code, n);
        for (auto it = catalog.begin(); it != catalog.end(); ++it) {
            const QString where = code + ": " + it.key() + ": ";
            const QJsonValue source = english.value(it.key());
            if (source.isUndefined()) {
                problems << where + "not in en.json";
            } else if (source.isString()) {
                if (!it.value().isString() || it.value().toString().isEmpty())
                    problems << where + "needs a translation";
                else if (placeholders(it.value().toString()) != placeholders(it.key()))
                    problems << where + "has other placeholders than the English";
            } else {
                const QJsonObject forms = it.value().toObject();
                const QStringList wanted = placeholders(source.toObject().value("other").toString());
                for (const QString &category : categories)
                    if (forms.value(category).toString().isEmpty())
                        problems << where + "needs its " + category + " form";
                for (auto form = forms.begin(); form != forms.end(); ++form) {
                    const QStringList has = placeholders(form.value().toString());
                    QStringList needed = wanted;
                    if (form.key() != "other")
                        needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                    if (has != needed)
                        problems << where + form.key() + " has other placeholders than the English";
                }
            }
        }
    }
    QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
}

void KonosTests::portalFiltersParseQtFormat()
{
    const auto filters = PortalFilePicker::parseQtFilters("Media files (*.mp4 *.mkv);;All files (*)");
    QCOMPARE(filters.size(), 2);
    QCOMPARE(filters[0].name, QString("Media files"));
    QCOMPARE(filters[0].patterns, (QStringList{"*.mp4", "*.mkv"}));
    QCOMPARE(filters[1].name, QString("All files"));
    QCOMPARE(filters[1].patterns, (QStringList{"*"}));
}

void KonosTests::fileDialogsDelegateToInjectedPicker()
{
    FakeFilePicker fake;
    FileDialogs::setPicker(&fake);
    auto reset = qScopeGuard([] { FileDialogs::setPicker(nullptr); });

    fake.reply = {"/tmp/a.mp4", "/tmp/b.mkv"};
    const QStringList files = FileDialogs::openFiles(nullptr, "Open media", "/tmp", "Videos (*.mp4 *.mkv)");
    QCOMPARE(files, (QStringList{"/tmp/a.mp4", "/tmp/b.mkv"}));
    QVERIFY(fake.lastRequest.multiple);
    QVERIFY(!fake.lastRequest.directory);
    QVERIFY(!fake.lastRequest.save);
    QCOMPARE(fake.lastRequest.title, QString("Open media"));
    QCOMPARE(fake.lastRequest.currentFolder, QString("/tmp"));
    QCOMPARE(fake.lastRequest.filters.size(), 1);

    fake.reply = {"/tmp/folder"};
    QCOMPARE(FileDialogs::existingDirectory(nullptr, "Pick folder", "/tmp"), QString("/tmp/folder"));
    QVERIFY(fake.lastRequest.directory);
    QVERIFY(!fake.lastRequest.multiple);

    fake.reply = {"/tmp/out.m3u8"};
    QCOMPARE(FileDialogs::saveFile(nullptr, "Save list", "/tmp/out.m3u8", "M3U (*.m3u8)"), QString("/tmp/out.m3u8"));
    QVERIFY(fake.lastRequest.save);
    QCOMPARE(fake.lastRequest.currentFolder, QString("/tmp"));
    QCOMPARE(fake.lastRequest.currentName, QString("out.m3u8"));
}

void KonosTests::playerOpenPausedDoesNotStartPlayback()
{
    QTemporaryDir dir;
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
    prefs().reload();
    prefs().set("audio/output", "dummy");

    const QString dummyTrack = dir.filePath("sample.mp3");
    QVERIFY(writeBytes(dummyTrack, QByteArray(128, '\0')));

    Player player;
    QVERIFY(player.isValid());
    QSignalSpy states(&player, &Player::stateChanged);

    player.open(dummyTrack, 42000, true);
    QTest::qWait(150);

    QCOMPARE(player.state(), Player::Paused);
    QCOMPARE(player.time(), 42000);
    for (const QList<QVariant> &args : states) {
        const auto s = args.first().value<Player::State>();
        QVERIFY(s != Player::Playing && s != Player::Opening);
    }

    player.seek(60000);
    QCOMPARE(player.state(), Player::Paused);
    QCOMPARE(player.time(), 60000);

    player.stop();
    QCOMPARE(player.state(), Player::Stopped);
}

void KonosTests::mountedDriveFiltering()
{
    const QByteArray rootDev = "/dev/mapper/root";
    const QByteArray homeDev = "/dev/mapper/root";

    // OS and virtual mounts are excluded.
    QVERIFY(!Drives::isUserMountedDrive("/", rootDev, "btrfs", rootDev, homeDev));
    QVERIFY(!Drives::isUserMountedDrive("/boot", "/dev/nvme0n1p1", "vfat", rootDev, homeDev));
    QVERIFY(!Drives::isUserMountedDrive("/var/log", rootDev, "btrfs", rootDev, homeDev));
    QVERIFY(!Drives::isUserMountedDrive("/tmp", "tmpfs", "tmpfs", rootDev, homeDev));
    QVERIFY(!Drives::isUserMountedDrive("/run/user/1000", "tmpfs", "tmpfs", rootDev, homeDev));
    QVERIFY(!Drives::isUserMountedDrive("/home", homeDev, "btrfs", rootDev, homeDev));

    // External USBs, secondary drives, and user media mounts are included.
    QVERIFY(Drives::isUserMountedDrive("/run/media/vince/MoviesUSB", "/dev/sda1", "exfat", rootDev, homeDev));
    QVERIFY(Drives::isUserMountedDrive("/media/vince/Backup", "/dev/sdb1", "ext4", rootDev, homeDev));
    QVERIFY(Drives::isUserMountedDrive("/mnt/nas", "//server/videos", "cifs", rootDev, homeDev));
    QVERIFY(Drives::isUserMountedDrive("/data", "/dev/nvme1n1p1", "ext4", rootDev, homeDev));

    // Mounted video discs (DVD/Blu-ray/VCD) are shown under Disk only, not duplicated in Mounted Drives.
    Disc::Drive dvd;
    dvd.device = QStringLiteral("/dev/sr0");
    dvd.mountPoint = QStringLiteral("/run/media/vince/MY_DVD");
    dvd.type = Disc::Type::Dvd;
    const QList<Disc::Drive> videoDiscs = {dvd};
    QVERIFY(Drives::isVideoDiscMount("/run/media/vince/MY_DVD", "/dev/sr0", videoDiscs));
    QVERIFY(Drives::isVideoDiscMount("/run/media/vince/OTHER_PATH", "/dev/sr0", videoDiscs));
    QVERIFY(Drives::isVideoDiscMount("/run/media/vince/MY_DVD", "/dev/sr1", videoDiscs));
    QVERIFY(!Drives::isVideoDiscMount("/run/media/vince/MoviesUSB", "/dev/sda1", videoDiscs));
    // Data discs aren't in videoDiscs, so they stay visible in Mounted Drives.
    QVERIFY(!Drives::isVideoDiscMount("/run/media/vince/DataDisc", "/dev/sr0", {}));
}

void KonosTests::videosDropdownDefaultsAndViews()
{
    const Location plain(Section::Videos);
    QCOMPARE(normalized(plain).videos, QString("videos"));
    const Location drives(Section::Videos, {}, {}, {}, {}, {}, "drives");
    QCOMPARE(normalized(drives).videos, QString("drives"));

    const auto entries = LibraryView::videoMenuEntries();
    QCOMPARE(entries.size(), 2);
    QCOMPARE(entries[0].first, QString("videos"));
    QCOMPARE(entries[1].first, QString("drives"));

    QVERIFY(prefs().flag("music/spinningRecord"));
    QCOMPARE(prefs().string("audio/visualizerMode"), QString("spectrum"));
    QCOMPARE(prefs().string("video/deinterlace"), QString("auto"));
}

void KonosTests::deleteFilesFromDriveSafelyCleansEmptySubdirs()
{
    QTemporaryDir rootDir;
    QVERIFY(rootDir.isValid());
    const QString musicRoot = rootDir.path() + "/Music";
    QVERIFY(QDir().mkpath(musicRoot + "/ArtistA/Album1"));
    QVERIFY(QDir().mkpath(musicRoot + "/ArtistB/Album2"));

    auto touch = [](const QString &p) {
        QFile f(p);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("data");
    };
    const QString a1 = musicRoot + "/ArtistA/Album1/01.mp3";
    const QString a2 = musicRoot + "/ArtistA/Album1/02.mp3";
    const QString b1 = musicRoot + "/ArtistB/Album2/01.mp3";
    const QString keep = musicRoot + "/ArtistB/Album2/notes.txt";
    touch(a1);
    touch(a2);
    touch(b1);
    touch(keep);

    // Deleting an entire artist deletes all songs and prunes now-empty album
    // and artist directories, while leaving the configured music root intact.
    const auto r1 = MusicIndex::deleteFilesFromDrive({a1, a2, "https://example.com/stream.mp3"}, {musicRoot});
    QCOMPARE(r1.deleted.size(), 2);
    QVERIFY(r1.failed.isEmpty());
    QVERIFY(!QFile::exists(a1));
    QVERIFY(!QFile::exists(a2));
    QVERIFY(!QDir(musicRoot + "/ArtistA/Album1").exists());
    QVERIFY(!QDir(musicRoot + "/ArtistA").exists());
    QVERIFY(QDir(musicRoot).exists());

    // Deleting a song in a directory with unrelated files leaves those files
    // and their directories untouched.
    const auto r2 = MusicIndex::deleteFilesFromDrive({b1}, {musicRoot});
    QCOMPARE(r2.deleted, QStringList{b1});
    QVERIFY(r2.failed.isEmpty());
    QVERIFY(!QFile::exists(b1));
    QVERIFY(QFile::exists(keep));
    QVERIFY(QDir(musicRoot + "/ArtistB/Album2").exists());
}

void KonosTests::musicExclusionAndLibraryForget()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString dataDir = dir.path() + "/data";
    const QString musicDir = dir.path() + "/music";
    QVERIFY(QDir().mkpath(dataDir));
    QVERIFY(QDir().mkpath(musicDir));
    const QByteArray oldConfig = qgetenv("XDG_CONFIG_HOME");
    const QByteArray oldData = qgetenv("XDG_DATA_HOME");
    qputenv("XDG_CONFIG_HOME", dataDir.toUtf8());
    qputenv("XDG_DATA_HOME", dataDir.toUtf8());
    auto restoreEnv = qScopeGuard([&] {
        library().flush();
        Durations::instance().flush();
        database().close();
        if (oldConfig.isNull())
            qunsetenv("XDG_CONFIG_HOME");
        else
            qputenv("XDG_CONFIG_HOME", oldConfig);
        if (oldData.isNull())
            qunsetenv("XDG_DATA_HOME");
        else
            qputenv("XDG_DATA_HOME", oldData);
    });

    const QString song1 = musicDir + "/01.mp3";
    const QString song2 = musicDir + "/02.mp3";
    for (const QString &p : {song1, song2}) {
        QFile f(p);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("mp3");
    }

    const int before = musicIndex().excludedCount();
    musicIndex().excludeTracks({song1});
    auto cleanup = qScopeGuard([&] {
        musicIndex().removeTracks({song1});
    });

    QVERIFY(musicIndex().isExcluded(song1));
    QVERIFY(!musicIndex().isExcluded(song2));
    QCOMPARE(musicIndex().excludedCount(), before + 1);

    // Music folder listing hides excluded tracks while keeping other files visible.
    const auto listed = library().listFolder(musicDir, 1);
    QCOMPARE(listed.size(), 1);
    QCOMPARE(listed.first().path, song2);

    // Library::forgetLocations prunes recents, playlists, and pins cleanly.
    prefs().set("privacy/history", true);
    library().addRecent(song1);
    const QString pl = library().createPlaylist("TestCleanup");
    library().addToPlaylist(pl, {song1, song2});
    library().pin({"file", song1, "01", int(Section::Music)});
    QVERIFY(library().recent().contains(song1));
    QVERIFY(library().isPinned("file", song1));

    library().forgetLocations({song1});
    QVERIFY(!library().recent().contains(song1));
    QCOMPARE(library().playlist(pl), QStringList{song2});
    QVERIFY(!library().isPinned("file", song1));
    library().deletePlaylist(pl);

    // Destructive actions always render with a red danger colour.
    const QColor danger = theme().dangerColor();
    QVERIFY(danger.isValid());
    QVERIFY(danger.red() > danger.green());
}

void KonosTests::nativeSpectrumFftSeparatesFrequencies()
{
    constexpr int N = AudioSpectrum::kFftSize;
    constexpr int sr = AudioSpectrum::kSampleRate;
    constexpr int bands = AudioSpectrum::kBandCount;

    // Silence yields all zeros.
    QVector<float> silence(N, 0.0f);
    const QVector<float> silentBands = AudioSpectrum::computeBands(silence.constData(), N, sr, bands);
    QCOMPARE(silentBands.size(), bands);
    for (float v : silentBands)
        QCOMPARE(v, 0.0f);

    // Pure 220 Hz tone peaks in a lower band than a pure 4000 Hz tone.
    auto sine = [](float freq) {
        QVector<float> buf(N);
        for (int i = 0; i < N; ++i)
            buf[i] = 0.5f * std::sin(2.0f * 3.14159265f * freq * float(i) / float(sr));
        return buf;
    };
    const auto lowBuf = sine(220.0f);
    const auto highBuf = sine(4000.0f);
    const auto lowBands = AudioSpectrum::computeBands(lowBuf.constData(), N, sr, bands);
    const auto highBands = AudioSpectrum::computeBands(highBuf.constData(), N, sr, bands);

    auto peakIndex = [](const QVector<float> &v) {
        int best = 0;
        for (int i = 1; i < v.size(); ++i)
            if (v[i] > v[best])
                best = i;
        return best;
    };
    const int lowIdx = peakIndex(lowBands);
    const int highIdx = peakIndex(highBands);
    QVERIFY(lowBands[lowIdx] > 0.5f);
    QVERIFY(highBands[highIdx] > 0.5f);
    QVERIFY(lowIdx < highIdx);
    // 220 Hz sits in the lower half; 4000 Hz sits in the upper half of 32..15500 Hz log bands.
    QVERIFY(lowIdx > 5 && lowIdx < bands / 2);
    QVERIFY(highIdx > bands / 2 && highIdx < bands - 2);

    // Inactive spectrum stays at zero and step() reports no animation needed.
    AudioSpectrum spec;
    QVERIFY(!spec.step(1.0f / 60.0f));
    QCOMPARE(spec.waveform().size(), AudioSpectrum::kWavePoints);

    // Legacy VLC visualizer names normalize cleanly onto native 60 FPS modes.
    QCOMPARE(AudioSpectrum::normalizeMode(""), QString());
    QCOMPARE(AudioSpectrum::normalizeMode("spectrum"), QString("spectrum"));
    QCOMPARE(AudioSpectrum::normalizeMode("mirror"), QString("mirror"));
    QCOMPARE(AudioSpectrum::normalizeMode("wave"), QString("wave"));
    QCOMPARE(AudioSpectrum::normalizeMode("scope"), QString("wave"));
    QCOMPARE(AudioSpectrum::normalizeMode("goom"), QString("spectrum"));
    QCOMPARE(AudioSpectrum::normalizeMode("spectrometer"), QString("spectrum"));
}

void KonosTests::tagLibReadsAudioTagsAndDuration()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString wavPath = dir.filePath("melissa.wav");
    // Write a valid 1-second 44.1 kHz 16-bit mono WAV file.
    {
        QFile f(wavPath);
        QVERIFY(f.open(QIODevice::WriteOnly));
        const quint32 sampleRate = 44100;
        const quint16 channels = 1;
        const quint16 bitsPerSample = 16;
        const quint32 dataBytes = sampleRate * channels * (bitsPerSample / 8);
        const quint32 riffSize = 36 + dataBytes;
        const quint32 byteRate = sampleRate * channels * (bitsPerSample / 8);
        const quint16 blockAlign = channels * (bitsPerSample / 8);
        QByteArray hdr;
        auto put32 = [&](quint32 v) { hdr.append(reinterpret_cast<const char *>(&v), 4); };
        auto put16 = [&](quint16 v) { hdr.append(reinterpret_cast<const char *>(&v), 2); };
        hdr.append("RIFF", 4); put32(riffSize); hdr.append("WAVE", 4);
        hdr.append("fmt ", 4); put32(16); put16(1); put16(channels); put32(sampleRate);
        put32(byteRate); put16(blockAlign); put16(bitsPerSample);
        hdr.append("data", 4); put32(dataBytes);
        f.write(hdr);
        f.write(QByteArray(int(dataBytes), '\0'));
    }

    // Write tags using TagLib, then verify MusicIndex::readTrackTags reads them cleanly.
    {
        TagLib::FileRef ref = openTagLibFile(wavPath, false);
        QVERIFY(!ref.isNull() && ref.tag() != nullptr);
        ref.tag()->setTitle("Satan's Fall");
        ref.tag()->setArtist("Mercyful Fate");
        ref.tag()->setAlbum("Melissa");
        ref.tag()->setGenre("Heavy Metal");
        ref.tag()->setTrack(6);
        ref.tag()->setYear(1983);
        TagLib::PropertyMap props = ref.properties();
        props.replace("ALBUMARTIST", TagLib::StringList("Mercyful Fate"));
        ref.setProperties(props);
        QVERIFY(ref.save());
    }

    const MusicIndex::Track t = MusicIndex::readTrackTags(wavPath, 12345);
    QCOMPARE(t.path, wavPath);
    QCOMPARE(t.mtime, qint64(12345));
    QCOMPARE(t.title, QStringLiteral("Satan's Fall"));
    QCOMPARE(t.artist, QStringLiteral("Mercyful Fate"));
    QCOMPARE(t.albumArtist, QStringLiteral("Mercyful Fate"));
    QCOMPARE(t.album, QStringLiteral("Melissa"));
    QCOMPARE(t.genre, QStringLiteral("Heavy Metal"));
    QCOMPARE(t.number, 6);
    QCOMPARE(t.year, 1983);
    QVERIFY(t.duration >= 950 && t.duration <= 1050);
}

void KonosTests::nativeSubtitleCueLookupHandlesOverlapAndDelay()
{
    const QList<SubtitleCue> cues = {
        {1000, 3000, "First line"},
        {2000, 4000, "Overlapping line"},
        {6000, 8000, "Later line"},
    };
    QCOMPARE(Player::subtitleTextAt(cues, 500), QString());
    QCOMPARE(Player::subtitleTextAt(cues, 1500), QString("First line"));
    QCOMPARE(Player::subtitleTextAt(cues, 2500), QString("First line\nOverlapping line"));
    QCOMPARE(Player::subtitleTextAt(cues, 3500), QString("Overlapping line"));
    QCOMPARE(Player::subtitleTextAt(cues, 5000), QString());

    // +500 ms delay shifts cue 6000..8000 to 6500..8500.
    QCOMPARE(Player::subtitleTextAt(cues, 6200, 500), QString());
    QCOMPARE(Player::subtitleTextAt(cues, 6600, 500), QString("Later line"));
    QCOMPARE(Player::subtitleTextAt(cues, 8400, 500), QString("Later line"));

    // Duration factor 1.5 extends 6000..8000 to 6000..9000.
    QCOMPARE(Player::subtitleTextAt(cues, 8500, 0, 1.5f), QString("Later line"));
    QCOMPARE(Player::subtitleTextAt(cues, 9100, 0, 1.5f), QString());
}

void KonosTests::libavWaveformAndDurationProbe()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString wavPath = dir.filePath("tone.wav");
    {
        QFile f(wavPath);
        QVERIFY(f.open(QIODevice::WriteOnly));
        const quint32 sampleRate = 44100;
        const quint16 channels = 1;
        const quint16 bitsPerSample = 16;
        const quint32 numSamples = sampleRate; // 1.0 s
        const quint32 dataBytes = numSamples * channels * (bitsPerSample / 8);
        const quint32 riffSize = 36 + dataBytes;
        const quint32 byteRate = sampleRate * channels * (bitsPerSample / 8);
        const quint16 blockAlign = channels * (bitsPerSample / 8);
        QByteArray hdr;
        auto put32 = [&](quint32 v) { hdr.append(reinterpret_cast<const char *>(&v), 4); };
        auto put16 = [&](quint16 v) { hdr.append(reinterpret_cast<const char *>(&v), 2); };
        hdr.append("RIFF", 4); put32(riffSize); hdr.append("WAVE", 4);
        hdr.append("fmt ", 4); put32(16); put16(1); put16(channels); put32(sampleRate);
        put32(byteRate); put16(blockAlign); put16(bitsPerSample);
        hdr.append("data", 4); put32(dataBytes);
        f.write(hdr);
        QByteArray pcm(int(dataBytes), 0);
        auto *samples = reinterpret_cast<qint16 *>(pcm.data());
        for (quint32 i = 0; i < numSamples; ++i)
            samples[i] = qint16(16384.0 * std::sin(2.0 * 3.14159265 * 440.0 * double(i) / double(sampleRate)));
        f.write(pcm);
    }

    const qint64 ms = Durations::probeDurationMs(wavPath);
    QVERIFY(ms >= 950 && ms <= 1050);

    const QVector<float> buckets = Waveform::decodeBuckets(wavPath);
    // 1.0 s at 10 ms per bucket = ~100 buckets, each around ~0.5 amplitude.
    QVERIFY(buckets.size() >= 90 && buckets.size() <= 110);
    QVERIFY(buckets.at(50) > 0.4f && buckets.at(50) < 0.6f);
}

void KonosTests::libavThumbnailAndEmbeddedSubtitleExtract()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    // Invalid paths must return safely without crashing.
    QVERIFY(Thumbnailer::extractVideoFrame(dir.filePath("missing.mkv")).isNull());
    QVERIFY(SubtitleCues::extractEmbeddedCues(dir.filePath("missing.mkv"), 0).isEmpty());

    const QString ffmpeg = QStandardPaths::findExecutable("ffmpeg");
    if (ffmpeg.isEmpty())
        QSKIP("ffmpeg CLI not available to synthesize test MKV");

    const QString srtPath = dir.filePath("sub.srt");
    {
        QFile f(srtPath);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("1\n00:00:00,500 --> 00:00:01,500\n<i>Hello from libav</i>\n");
    }
    const QString mkvPath = dir.filePath("sample.mkv");
    QProcess p;
    p.start(ffmpeg, {"-y", "-v", "error", "-f", "lavfi", "-i", "color=c=blue:s=320x240:d=2:r=10",
                     "-i", srtPath, "-c:v", "mpeg4", "-c:s", "srt", mkvPath});
    QVERIFY(p.waitForFinished(10000));
    QCOMPARE(p.exitCode(), 0);

    const QImage thumb = Thumbnailer::extractVideoFrame(mkvPath, 240);
    QVERIFY(!thumb.isNull());
    QCOMPARE(thumb.width(), 240);
    QCOMPARE(thumb.height(), 180);

    const QList<SubtitleCue> cues = SubtitleCues::extractEmbeddedCues(mkvPath, 0);
    QCOMPARE(cues.size(), 1);
    QCOMPARE(cues.first().start, 500);
    QCOMPARE(cues.first().end, 1500);
    QCOMPARE(cues.first().text, QString("Hello from libav"));
    QVERIFY(SubtitleCues::extractEmbeddedCues(mkvPath, 5).isEmpty());
}

void KonosTests::convertProfilesBuildVaapiAndCpuArgs()
{
    const auto list = ConvertOverlay::profiles();
    QVERIFY(list.size() >= 7);
    const auto &h264 = list.first();
    QCOMPARE(h264.ext, QString("mp4"));
    QCOMPARE(h264.vaapiCodec, QString("h264_vaapi"));

    const QStringList vaapiArgs = ConvertOverlay::ffmpegArgs(h264, "/tmp/in.mkv", "/tmp/out.mp4", 1080, true);
    QVERIFY(vaapiArgs.contains("-vaapi_device"));
    QVERIFY(vaapiArgs.contains("h264_vaapi"));
    QVERIFY(vaapiArgs.contains("scale=-2:'min(1080,ih)',format=nv12,hwupload"));
    QCOMPARE(vaapiArgs.last(), QString("/tmp/out.mp4"));

    const QStringList cpuArgs = ConvertOverlay::ffmpegArgs(h264, "/tmp/in.mkv", "/tmp/out.mp4", 720, false);
    QVERIFY(!cpuArgs.contains("-vaapi_device"));
    QVERIFY(cpuArgs.contains("libx264"));
    QVERIFY(cpuArgs.contains("scale=-2:'min(720,ih)'"));

    // Audio-only Opus profile drops video and uses libopus.
    const auto &opus = list.at(3);
    QCOMPARE(opus.ext, QString("opus"));
    const QStringList audioArgs = ConvertOverlay::ffmpegArgs(opus, "/tmp/song.flac", "/tmp/song.opus", 1080, true);
    QVERIFY(!audioArgs.contains("-vaapi_device"));
    QVERIFY(audioArgs.contains("-vn"));
    QVERIFY(audioArgs.contains("libopus"));
}

void KonosTests::sqliteMigrationAndPersistence()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QByteArray oldData = qgetenv("XDG_DATA_HOME");
    qputenv("XDG_DATA_HOME", dir.path().toUtf8());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
    prefs().reload();
    auto cleanup = qScopeGuard([&] {
        database().close();
        if (oldData.isNull())
            qunsetenv("XDG_DATA_HOME");
        else
            qputenv("XDG_DATA_HOME", oldData);
    });

    const QString appDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    QVERIFY(QDir().mkpath(appDir));

    // Seed legacy JSON stores to verify automatic one-time SQLite migration.
    const QString musicJson = appDir + QStringLiteral("/music.json");
    const QString libraryJson = appDir + QStringLiteral("/library.json");
    const QString durationsJson = appDir + QStringLiteral("/durations.json");

    const QByteArray musicPayload = R"({
        "version": 2,
        "tracks": [
            {"p":"/music/a.flac","t":"Opening","a":"Band A","aa":"Band A","al":"First","g":"Rock","art":"","n":1,"y":2020,"d":185000,"m":1700000001},
            {"p":"/music/b.flac","t":"Finale","a":"Band B","aa":"Band B","al":"Second","g":"Jazz","art":"/music/cover.jpg","n":2,"y":2022,"d":240000,"m":1700000002}
        ],
        "excluded": ["/music/hidden.mp3"]
    })";
    const QByteArray libraryPayload = R"({
        "recent": ["/videos/ep1.mkv", "/videos/ep2.mkv", "/videos/ep1.mkv"],
        "positions": {"/videos/ep1.mkv": [30000, 120000]},
        "playlists": [{"name": "Favorites Mix", "items": ["/music/a.flac", "/music/b.flac"]}],
        "streams": ["https://radio.example/stream.mp3"],
        "channelLists": ["https://tv.example/list.m3u"],
        "podcasts": ["https://pod.example/feed.xml"],
        "names": {"https://radio.example/stream.mp3": ["Example FM", "https://radio.example/logo.png"]},
        "pins": [{"kind": "playlist", "target": "Favorites Mix", "name": "Favorites Mix", "section": 0}],
        "favorites": [{"kind": "video", "target": "/videos/ep1.mkv", "name": "ep1.mkv", "detail": "/videos", "art": ""}],
        "meta": {"/videos/ep1.mkv": {"title": "Episode 1", "artist": "Show", "art": ""}},
        "folderVisits": {}
    })";
    const QByteArray durationsPayload = R"({
        "/videos/ep1.mkv\n100": 90000,
        "/videos/ep1.mkv\n200": 120000,
        "/videos/ep2.mkv\n150": 150000
    })";

    QVERIFY(writeBytes(musicJson, musicPayload));
    QVERIFY(writeBytes(libraryJson, libraryPayload));
    QVERIFY(writeBytes(durationsJson, durationsPayload));

    database().close();
    musicIndex().reloadFromStorage();
    library().reloadFromStorage();
    Durations::instance().reloadFromStorage();

    // Database created and migration flags recorded; legacy JSON backups untouched.
    QVERIFY(QFile::exists(appDir + QStringLiteral("/konos.db")));
    QVERIFY(QFile::exists(musicJson));
    QVERIFY(QFile::exists(libraryJson));
    QVERIFY(QFile::exists(durationsJson));
    QCOMPARE(database().flag(QStringLiteral("migrated_music")), QStringLiteral("1"));
    QCOMPARE(database().flag(QStringLiteral("migrated_library")), QStringLiteral("1"));
    QCOMPARE(database().flag(QStringLiteral("migrated_durations")), QStringLiteral("1"));

    // Verify migrated MusicIndex data.
    QCOMPARE(musicIndex().tracks().size(), 2);
    const MusicIndex::Track *tA = musicIndex().track(QStringLiteral("/music/a.flac"));
    QVERIFY(tA != nullptr);
    QCOMPARE(tA->title, QStringLiteral("Opening"));
    QCOMPARE(tA->artist, QStringLiteral("Band A"));
    QCOMPARE(tA->duration, qint64(185000));
    QVERIFY(musicIndex().isExcluded(QStringLiteral("/music/hidden.mp3")));

    // Verify migrated Library data.
    QCOMPARE(library().recent(), (QStringList{"/videos/ep1.mkv", "/videos/ep2.mkv"}));
    QCOMPARE(library().resumeTime(QStringLiteral("/videos/ep1.mkv")), qint64(30000));
    QCOMPARE(library().playlistNames(), (QStringList{"Favorites Mix"}));
    QCOMPARE(library().playlist(QStringLiteral("Favorites Mix")), (QStringList{"/music/a.flac", "/music/b.flac"}));
    QCOMPARE(library().streams(), (QStringList{"https://radio.example/stream.mp3"}));
    QCOMPARE(library().streamName(QStringLiteral("https://radio.example/stream.mp3")), QStringLiteral("Example FM"));
    QCOMPARE(library().streamImage(QStringLiteral("https://radio.example/stream.mp3")),
             QStringLiteral("https://radio.example/logo.png"));
    QCOMPARE(library().channelLists(), (QStringList{"https://tv.example/list.m3u"}));
    QCOMPARE(library().podcasts(), (QStringList{"https://pod.example/feed.xml"}));
    QVERIFY(library().isPinned(QStringLiteral("playlist"), QStringLiteral("Favorites Mix")));
    QVERIFY(library().isFavorite(QStringLiteral("video"), QStringLiteral("/videos/ep1.mkv")));
    QCOMPARE(library().meta(QStringLiteral("/videos/ep1.mkv")).title, QStringLiteral("Episode 1"));

    // Verify migrated Durations (keeping newest mtime entry per path).
    QCOMPARE(Durations::instance().duration(QStringLiteral("/videos/ep1.mkv")), qint64(120000));
    QCOMPARE(Durations::instance().duration(QStringLiteral("/videos/ep2.mkv")), qint64(150000));

    // Mutate via incremental SQLite APIs and verify persistence across close + reopen.
    library().setPosition(QStringLiteral("/videos/ep2.mkv"), 45000, 150000);
    const QString pl = library().createPlaylist(QStringLiteral("Roadtrip"));
    library().addToPlaylist(pl, {QStringLiteral("/music/b.flac")});
    library().visitFolder(dir.path());
    library().flush();

    musicIndex().excludeTracks({QStringLiteral("/music/a.flac")});

    database().close();
    musicIndex().reloadFromStorage();
    library().reloadFromStorage();
    Durations::instance().reloadFromStorage();

    QCOMPARE(musicIndex().tracks().size(), 1);
    QVERIFY(musicIndex().track(QStringLiteral("/music/a.flac")) == nullptr);
    QVERIFY(musicIndex().isExcluded(QStringLiteral("/music/a.flac")));
    QCOMPARE(library().resumeTime(QStringLiteral("/videos/ep2.mkv")), qint64(45000));
    QCOMPARE(library().playlist(QStringLiteral("Roadtrip")), (QStringList{"/music/b.flac"}));
    QVERIFY(library().frequentFolders(5).contains(QDir::cleanPath(dir.path())));
    QCOMPARE(Durations::instance().duration(QStringLiteral("/videos/ep2.mkv")), qint64(150000));

    // Uncommitted transactions must roll back cleanly without poisoning subsequent transactions.
    {
        Database::Transaction tx(database());
        QVERIFY(tx.active());
        QVERIFY(database().setFlag(QStringLiteral("rollback_test"), QStringLiteral("temp")));
    }
    QVERIFY(database().flag(QStringLiteral("rollback_test")).isEmpty());
    {
        Database::Transaction tx(database());
        QVERIFY(tx.active());
        QVERIFY(database().setFlag(QStringLiteral("rollback_test"), QStringLiteral("committed")));
        QVERIFY(tx.commit());
    }
    QCOMPARE(database().flag(QStringLiteral("rollback_test")), QStringLiteral("committed"));
}

void KonosTests::windowLoadsAndAnswersTheKeyboard()
{
    QTemporaryDir dir;
    const QByteArray oldConfig = qgetenv("XDG_CONFIG_HOME");
    const QByteArray oldData = qgetenv("XDG_DATA_HOME");
    qputenv("XDG_CONFIG_HOME", dir.path().toUtf8());
    qputenv("XDG_DATA_HOME", dir.path().toUtf8());
    auto restoreEnv = qScopeGuard([&] {
        library().flush();
        Durations::instance().flush();
        database().close();
        if (oldConfig.isNull())
            qunsetenv("XDG_CONFIG_HOME");
        else
            qputenv("XDG_CONFIG_HOME", oldConfig);
        if (oldData.isNull())
            qunsetenv("XDG_DATA_HOME");
        else
            qputenv("XDG_DATA_HOME", oldData);
    });

    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
    prefs().reload();
    prefs().set("audio/output", "dummy");
    qApp->setProperty("konosFirstRun", false);

    Translator translator(dir.path() + "/language");
    QCoreApplication::installTranslator(&translator);
    auto removeTr = qScopeGuard([&] { QCoreApplication::removeTranslator(&translator); });

    MainWindow window;
    window.resize(1100, 720);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));

    // `?` opens the Keyboard Shortcuts overlay and Escape dismisses it.
    QAction *shortcutsAction = nullptr;
    for (QAction *a : window.findChildren<QAction *>()) {
        if (a->shortcuts().contains(QKeySequence("?"))) {
            shortcutsAction = a;
            break;
        }
    }
    QVERIFY(shortcutsAction != nullptr);
    shortcutsAction->trigger();
    QPointer<KeyboardShortcutsOverlay> overlay = window.findChild<KeyboardShortcutsOverlay *>();
    QTRY_VERIFY(overlay != nullptr && overlay->isVisible());
    QTest::keyClick(&window, Qt::Key_Escape);
    QTRY_VERIFY(!overlay || !overlay->isVisible());
}

QTEST_MAIN(KonosTests)

#include "konos_tests.moc"
