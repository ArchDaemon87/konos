#include <QAction>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QListView>
#include <QLocalServer>
#include <QLocalSocket>
#include <QPushButton>
#include <QRegularExpression>
#include <QSettings>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QtTest>

#include "artsources.h"
#include "audiospectrum.h"
#include "collation.h"
#include "database.h"
#include "datafile.h"
#include "disc.h"
#include "drives.h"
#include "durations.h"
#include "effects.h"
#include "filedialogs.h"
#include "filepicker.h"
#include "homepage.h"
#include "library.h"
#include "librarylocation.h"
#include "libraryview.h"
#include "locations.h"
#include "mainwindow.h"
#include "mediadialogs.h"
#include "musicindex.h"
#include "nativeaudio.h"
#include "nativeaudiodsp.h"
#include "nativedisc.h"
#include "nativesubtitles.h"
#include "netfeeds.h"
#include "opensubtitles.h"
#include "pipewireout.h"
#include "player.h"
#include "portalfilepicker.h"
#include "prefs.h"
#include "shortcuts.h"
#include "showpresets.h"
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

// Every text the sources hand to tr(), and whether a call passes it
// a count. Walks code a token at a time, skipping comments and raw string literals.
QMap<QString, bool> translatables(const QString &folder, QStringList *problems)
{
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.cpp", "*.h"}, QDir::Files)) {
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
// None of it needs a window or a network.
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
    void subtitleParseAssDrawingsEntitiesAndMalformedSrt();
    void subtitleCuesInvalidatesOnFileChange();
    void netFeedsParseM3uAndRss();
    void libraryParseMusicPinTarget();
    void databaseStatementOkAndFlagStatus();
    void musicIndexSortOrderAndStrictWeakOrdering();
    void discUrlEncodingAndCopyProtection();
    void audioSpectrumFftTablesAndModes();
    void openSubtitlesGuessAndMovieHash();
    void showPresetsAttachedFileAndRules();
    void effectsResetFlushAndPersistence();
    void shortcutsKeyTextAndPersistence();
    void queueTabUsesCompactMusicListView();
    void effectsBuiltInEqPresetsWithoutVlc();
    void pipeWireOutRingBufferClockAndPcmTap();
    void nativeAudioEnginePlaysAndFeedsSpectrum();
    void nativeVideoEnginePlaysVideoAudioSeeksAndChapters();
    void nativeVideoEngineHandlesAudioLessVideo();
    void nativeSubtitlesLibassRendersStyledAss();
    void nativeSubtitlesBitmapPgsAndVobSubOverlay();
    void nativeVideoEngineRendersEmbeddedAssWithoutVlcFallback();
    void nativeAudioDspBuildsAndProcessesFullFilterChain();
    void nativePlayerKeepsNativeEngineWithAudioEffectsAndRecording();
    void nativeVideoRoutesNetworkAndAdaptiveStreams();
    void nativeDiscCapabilitiesRoutingAndUrlParsing();
    void nativeDiscDvdClutAndMenuHighlightOverlay();
    void nativeEngineModulesAndStreamArgs();
    void homeFavoritesOrderArtistsAlbumsVideos();
    void videosMenuExclusionAndPersistence();
    void videoFolderBoxArtAndQueryCleanup();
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
    QTest::newRow("dsd audio") << "track.dsf" << "audio";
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
    const int kinds = int(locations::isVideo(path)) + int(locations::isAudio(path)) +
                      int(locations::isPlaylist(path)) + int(locations::isSubtitle(path));
    QVERIFY(kinds <= 1);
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

    // Once on start (initial event socket connect does not duplicate the query).
    Theme t(dir.path(), nullptr, command, events.fullServerName());
    QTRY_VERIFY(events.hasPendingConnections());
    QLocalSocket *hyprland = events.nextPendingConnection();
    QTRY_COMPARE(lineCount(hypr.filePath("calls")), 1);
    QTRY_COMPARE(t.radius(), 4);
    QCOMPARE(t.smallRadius(), 4);

    QVERIFY(writeBytes(hypr.filePath("response.json"), "{\"int\":10}"));
    QTest::qWait(300);
    QCOMPARE(lineCount(hypr.filePath("calls")), 1);
    // Events arrive in pieces; only a whole configreloaded line counts.
    hyprland->write("activewindow>>kitty,~\nconfigrel");
    hyprland->flush();
    QTest::qWait(100);
    QCOMPARE(lineCount(hypr.filePath("calls")), 1);
    hyprland->write("oaded>>\n");
    QTRY_COMPARE(t.radius(), 10);
    QCOMPARE(t.smallRadius(), 4);
    QCOMPARE(lineCount(hypr.filePath("calls")), 2);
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
    QCOMPARE(LibraryView::videoLabel("videos"), QString("Local Library"));
    QCOMPARE(LibraryView::videoLabel("drives"), QString("Mounted Drives"));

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
    const auto opusIt = std::find_if(list.cbegin(), list.cend(), [](const auto &p) { return p.ext == "opus"; });
    QVERIFY(opusIt != list.cend());
    const QStringList audioArgs = ConvertOverlay::ffmpegArgs(*opusIt, "/tmp/song.flac", "/tmp/song.opus", 1080, true);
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

void KonosTests::subtitleParseAssDrawingsEntitiesAndMalformedSrt()
{
    // ASS: bare {\p1}...{\p0}, compound {\an7\p1}...{\p0}Visible, unclosed {\p1}, and regular {\pos}.
    const QByteArray ass =
        "[Events]\r\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\r\n"
        "Dialogue: 0,0:00:01.00,0:00:02.00,Default,,0,0,0,,{\\p1}m 0 0 l 100 0 100 100{\\p0}\r\n"
        "Dialogue: 0,0:00:02.00,0:00:03.00,Default,,0,0,0,,{\\an7\\p1}m 0 0 l 50 50{\\p0}Visible text\r\n"
        "Dialogue: 0,0:00:03.00,0:00:04.00,Default,,0,0,0,,{\\p1}m 10 10 l 20 20\r\n"
        "Dialogue: 0,0:00:04.00,0:00:05.00,Default,,0,0,0,,{\\pos(10,20)}Keep &amp;lt; &lt;me&gt; &quot;now&quot; &#39;ok&#39;&nbsp;&apos;yes&apos;\r\n";
    const auto assCues = parseSubtitleCues(ass);
    QCOMPARE(assCues.size(), 2);
    QCOMPARE(assCues[0].text, QString("Visible text"));
    QCOMPARE(assCues[1].text, QString("Keep &lt; <me> \"now\" 'ok' 'yes'"));

    // SRT with missing blank lines, bare CR line endings, and a numeric dialogue line that is NOT a cue index.
    const QByteArray srt =
        "1\r00:00:01,000 --> 00:00:02,000\rLine A\r42\r"
        "2\r00:00:03,000 --> 00:00:04,000\rLine B\r";
    const auto srtCues = parseSubtitleCues(srt);
    QCOMPARE(srtCues.size(), 2);
    QCOMPARE(srtCues[0].text, QString("Line A 42"));
    QCOMPARE(srtCues[1].text, QString("Line B"));
}

void KonosTests::subtitleCuesInvalidatesOnFileChange()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath("ep.srt");
    auto cleanup = qScopeGuard([&] { SubtitleCues::instance().invalidate(path); });

    QVERIFY(writeBytes(path, "1\n00:00:01,000 --> 00:00:02,000\nFirst\n"));
    QCOMPARE(SubtitleCues::instance().state(path), SubtitleCues::Ready);
    QCOMPARE(SubtitleCues::instance().cues(path).size(), 1);
    QCOMPARE(SubtitleCues::instance().cues(path).first().text, QString("First"));

    QVERIFY(writeBytes(path, "1\n00:00:01,000 --> 00:00:02,000\nUpdated subtitle line\n"));
    QCOMPARE(SubtitleCues::instance().state(path), SubtitleCues::Ready);
    QCOMPARE(SubtitleCues::instance().cues(path).first().text, QString("Updated subtitle line"));
}

void KonosTests::netFeedsParseM3uAndRss()
{
    const QByteArray m3u =
        "#EXTM3U\n"
        "#EXTINF:-1 tvg-logo=\"https://ex.invalid/a.png\" group-title=\"News, World\",Channel \"HD\" 1\n"
        "live/ch1.ts\n"
        "https://stream.invalid/direct.aac\n"
        "#EXTINF:-1,Bad Local\n"
        "file:///etc/passwd\n"
        "#EXTINF:-1,Bad JS\n"
        "javascript:alert(1)\n";
    QVERIFY(NetFeeds::isChannelList(m3u));
    QVERIFY(!NetFeeds::isChannelList("#EXTM3U\n#EXT-X-TARGETDURATION:10\n#EXTINF:10,\nseg.ts\n"));

    const auto items = NetFeeds::parseM3u(m3u, QUrl("https://tv.invalid/list/index.m3u"));
    QCOMPARE(items.size(), 2);
    QCOMPARE(items[0].title, QString("Channel \"HD\" 1"));
    QCOMPARE(items[0].detail, QString("News, World"));
    QCOMPARE(items[0].image, QString("https://ex.invalid/a.png"));
    QCOMPARE(items[0].url, QString("https://tv.invalid/list/live/ch1.ts"));
    QCOMPARE(items[1].title, QString("direct.aac"));
    QCOMPARE(items[1].url, QString("https://stream.invalid/direct.aac"));

    const QByteArray rss = R"xml(<?xml version="1.0"?>
        <rss version="2.0" xmlns:itunes="http://www.itunes.com/dtds/podcast-1.0.dtd">
          <channel>
            <title>Test Show</title>
            <itunes:image href="https://pod.invalid/cover.jpg"/>
            <item>
              <title>Episode 1</title>
              <enclosure url="https://pod.invalid/ep1.mp3" type="audio/mpeg"/>
              <itunes:duration>1:02:03</itunes:duration>
            </item>
            <item>
              <title>Unsafe Episode</title>
              <enclosure url="file:///tmp/evil.mp3" type="audio/mpeg"/>
            </item>
          </channel>
        </rss>)xml";
    QVERIFY(NetFeeds::isFeed(rss));
    const NetFeeds::Feed feed = NetFeeds::parseRss(rss);
    QCOMPARE(feed.title, QString("Test Show"));
    QCOMPARE(feed.image, QString("https://pod.invalid/cover.jpg"));
    QCOMPARE(feed.items.size(), 1);
    QCOMPARE(feed.items[0].title, QString("Episode 1"));
    QCOMPARE(feed.items[0].url, QString("https://pod.invalid/ep1.mp3"));
    QCOMPARE(feed.items[0].image, QString("https://pod.invalid/cover.jpg"));
    QVERIFY(feed.items[0].detail.contains("1h 2m"));
}

void KonosTests::libraryParseMusicPinTarget()
{
    QString view, group, album;
    // Current \x1f-delimited format (preserves embedded '\n' inside album keys).
    Library::parseMusicPinTarget(QStringLiteral("albums\x1f" "g:Melissa\nMercyful Fate\x1f"), &view, &group, &album);
    QCOMPARE(view, QString("albums"));
    QCOMPARE(group, QString("g:Melissa\nMercyful Fate"));
    QCOMPARE(album, QString());

    Library::parseMusicPinTarget(QStringLiteral("artists\x1f" "g:Band\x1f" "a:Album\nBand"), &view, &group, &album);
    QCOMPARE(view, QString("artists"));
    QCOMPARE(group, QString("g:Band"));
    QCOMPARE(album, QString("a:Album\nBand"));

    // Legacy '\n'-delimited formats.
    Library::parseMusicPinTarget(QStringLiteral("albums\ng:Album\nArtist"), &view, &group, &album);
    QCOMPARE(view, QString("albums"));
    QCOMPARE(group, QString("g:Album\nArtist"));
    QCOMPARE(album, QString());

    Library::parseMusicPinTarget(QStringLiteral("artists\ng:Band\na:Album\nBand"), &view, &group, &album);
    QCOMPARE(view, QString("artists"));
    QCOMPARE(group, QString("g:Band"));
    QCOMPARE(album, QString("a:Album\nBand"));

    Library::parseMusicPinTarget(QStringLiteral("genres\ng:Metal"), &view, &group, &album);
    QCOMPARE(view, QString("genres"));
    QCOMPARE(group, QString("g:Metal"));
    QCOMPARE(album, QString());

    // Null output pointers are safe.
    Library::parseMusicPinTarget(QStringLiteral("songs\x1f\x1f"), &view, nullptr, nullptr);
    QCOMPARE(view, QString("songs"));
}

void KonosTests::databaseStatementOkAndFlagStatus()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    auto cleanup = qScopeGuard([] { database().close(); });

    QVERIFY(database().openPath(dir.filePath("stmt.db")));
    bool ok = false;
    QCOMPARE(database().flag(QStringLiteral("absent"), &ok), QString());
    QVERIFY(ok);

    QVERIFY(database().setFlag(QStringLiteral("k"), QStringLiteral("v")));
    QCOMPARE(database().flag(QStringLiteral("k"), &ok), QString("v"));
    QVERIFY(ok);

    // Invalid SQL marks Statement not ok.
    {
        Database::Statement bad(database(), "SELECT * FROM no_such_table;");
        QVERIFY(!bad.ok());
        QVERIFY(!bad.stepRow());
        QVERIFY(!bad.stepDone());
    }
    // Constraint violation marks Statement not ok; reset() restores ok.
    {
        Database::Statement ins(database(), "INSERT INTO meta_flags(key, value) VALUES (?1, ?2);");
        QVERIFY(ins.ok());
        ins.bindText(1, QStringLiteral("k"));
        ins.bindText(2, QStringLiteral("dup"));
        QVERIFY(!ins.stepDone());
        QVERIFY(!ins.ok());
        ins.reset();
        QVERIFY(ins.ok());
        ins.bindText(1, QStringLiteral("k2"));
        ins.bindText(2, QStringLiteral("ok"));
        QVERIFY(ins.stepDone());
        QVERIFY(ins.ok());
    }
    // Reopen hits user_version >= 1 fast path and preserves data.
    database().close();
    QVERIFY(database().openPath(dir.filePath("stmt.db")));
    {
        Database::Statement ver(database(), "PRAGMA user_version;");
        QVERIFY(ver.stepRow());
        QVERIFY(ver.integer(0) >= 1);
    }
    QCOMPARE(database().flag(QStringLiteral("k2"), &ok), QString("ok"));
    QVERIFY(ok);

    // Closed DB reports ok == false.
    database().close();
    QCOMPARE(database().flag(QStringLiteral("k2"), &ok), QString());
    QVERIFY(!ok);
    Database::Statement closed(database(), "SELECT 1;");
    QVERIFY(!closed.ok());
}

void KonosTests::musicIndexSortOrderAndStrictWeakOrdering()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QByteArray oldData = qgetenv("XDG_DATA_HOME");
    qputenv("XDG_DATA_HOME", dir.path().toUtf8());
    auto cleanup = qScopeGuard([&] {
        database().close();
        if (oldData.isNull())
            qunsetenv("XDG_DATA_HOME");
        else
            qputenv("XDG_DATA_HOME", oldData);
    });

    QVERIFY(database().ensureOpen());
    QVERIFY(database().setFlag(QStringLiteral("migrated_music"), QStringLiteral("1")));
    {
        Database::Transaction tx(database());
        QVERIFY(tx.active());
        Database::Statement ins(
            database(),
            "INSERT INTO music_tracks (path, title, artist, album_artist, album, genre, art, track_number, year, duration, mtime) "
            "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11);");
        auto add = [&](const char *p, const char *t, const char *a, const char *aa, const char *al, const char *g,
                       const char *art, int num, int yr) {
            ins.reset();
            ins.bindText(1, QString::fromUtf8(p));
            ins.bindText(2, QString::fromUtf8(t));
            ins.bindText(3, QString::fromUtf8(a));
            ins.bindText(4, QString::fromUtf8(aa));
            ins.bindText(5, QString::fromUtf8(al));
            ins.bindText(6, QString::fromUtf8(g));
            ins.bindText(7, QString::fromUtf8(art));
            ins.bindInt(8, num);
            ins.bindInt(9, yr);
            ins.bindInt64(10, 180000);
            ins.bindInt64(11, 1700000000);
            QVERIFY(ins.stepDone());
        };
        add("/m/a1/t2.flac", "Second", "Main Artist", "", "Later Album", "Rock", "", 2, 2020);
        add("/m/a1/t1b.flac", "Part 10", "Main Artist feat. Guest", "", "Later Album", "Rock", "/art/later.jpg", 1, 2020);
        add("/m/a1/t1a.flac", "Part 2", "Main Artist", "", "Later Album", "Rock", "", 1, 2020);
        add("/m/a1/t0.flac", "Bonus", "Main Artist", "", "Later Album", "Rock", "", 0, 2020);
        add("/m/a2/old.flac", "Classic", "Main Artist", "", "Early Album", "Rock", "", 1, 1995);
        add("/m/a3/noyr.flac", "Mystery", "Main Artist", "", "Undated Album", "Rock", "", 1, 0);
        add("/m/u/raw.flac", "Untagged", "", "", "", "", "", 0, 0);
        QVERIFY(tx.commit());
    }

    musicIndex().reloadFromStorage();

    // Album view: track number 1 (Part 2 before Part 10), then 2, then 0 (unknown) last.
    const QString laterKey = MusicIndex::albumKey(QStringLiteral("Later Album"), QString());
    const QList<MusicIndex::Track> albumTracks = musicIndex().tracksIn(MusicIndex::Album, laterKey);
    QCOMPARE(albumTracks.size(), 4);
    QCOMPARE(albumTracks[0].title, QString("Part 2"));
    QCOMPARE(albumTracks[1].title, QString("Part 10"));
    QCOMPARE(albumTracks[2].title, QString("Second"));
    QCOMPARE(albumTracks[3].title, QString("Bonus"));

    // Artist view: orders by album year ascending (1995 -> 2020 -> 0 unknown).
    const QList<MusicIndex::Track> artistTracks = musicIndex().tracksIn(MusicIndex::AlbumArtist, QStringLiteral("Main Artist"));
    QCOMPARE(artistTracks.size(), 6);
    QCOMPARE(artistTracks[0].album, QString("Early Album"));
    QCOMPARE(artistTracks[1].album, QString("Later Album"));
    QCOMPARE(artistTracks[5].album, QString("Undated Album"));

    // Album groups: Unknown Album sorted last, cover picked from track with non-empty art.
    const auto albums = musicIndex().groups(MusicIndex::Album);
    QVERIFY(albums.size() >= 4);
    QCOMPARE(albums.last().key, MusicIndex::albumKey(QString(), QString()));
    auto laterGroup = std::find_if(albums.cbegin(), albums.cend(), [&](const auto &g) { return g.key == laterKey; });
    QVERIFY(laterGroup != albums.cend());
    QCOMPARE(laterGroup->cover, QString("/m/a1/t1b.flac"));
    QCOMPARE(laterGroup->year, 2020);

    // AlbumArtist merges "Main Artist feat. Guest" into "Main Artist".
    const auto albumArtists = musicIndex().groups(MusicIndex::AlbumArtist);
    auto mainGroup = std::find_if(albumArtists.cbegin(), albumArtists.cend(),
                                  [](const auto &g) { return g.key == QLatin1String("Main Artist"); });
    QVERIFY(mainGroup != albumArtists.cend());
    QCOMPARE(mainGroup->count, 6);
}

void KonosTests::discUrlEncodingAndCopyProtection()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString bdAacs = dir.filePath("My Disc #1?100%");
    const QString bdBoth = dir.filePath("Dual Prot");
    const QString bdClean = dir.filePath("Clean Disc");
    QVERIFY(QDir().mkpath(bdAacs + "/AACS"));
    QVERIFY(QDir().mkpath(bdBoth + "/aacs"));
    QVERIFY(QDir().mkpath(bdBoth + "/bdsvm"));
    QVERIFY(QDir().mkpath(bdClean));

    Disc::Drive d;
    d.type = Disc::Type::BluRay;
    d.device = "/dev/sr0";
    d.mountPoint = bdAacs;
    const QStringList items = d.items();
    QCOMPARE(items.size(), 1);
    const QString mrl = items.first();
    QVERIFY2(mrl.startsWith(QLatin1String("bluray:///")), qPrintable(mrl));
    QVERIFY(mrl.contains("%20"));
    QVERIFY(mrl.contains("%23"));
    QVERIFY(mrl.contains("%3F"));
    QVERIFY(mrl.contains("%25"));
    QVERIFY(Disc::isDiscLocation(mrl));
    QVERIFY(locations::isUrl(mrl));
    QCOMPARE(Disc::displayName(mrl), QString("Blu-ray"));
    QCOMPARE(Disc::copyProtection(mrl), QString("AACS"));

    d.mountPoint = bdBoth;
    QCOMPARE(Disc::copyProtection(d.items().first()), QString("AACS and BD+"));
    d.mountPoint = bdClean;
    QCOMPARE(Disc::copyProtection(d.items().first()), QString());
    QCOMPARE(Disc::copyProtection(QStringLiteral("dvd:///dev/sr0")), QString());

    Disc::Drive cd;
    cd.type = Disc::Type::AudioCd;
    cd.device = "/dev/sr0";
    cd.audioTracks = 3;
    QCOMPARE(cd.items(), QStringList({"cdda:///dev/sr0#1", "cdda:///dev/sr0#2", "cdda:///dev/sr0#3"}));
    QCOMPARE(Disc::displayName(QStringLiteral("cdda:///dev/sr0#3")), QString("Audio CD — Track 3"));
}

void KonosTests::audioSpectrumFftTablesAndModes()
{
    auto sine = [](int n, double hz) {
        QVector<float> buf(n);
        for (int i = 0; i < n; ++i)
            buf[i] = float(std::sin(2.0 * M_PI * hz * i / AudioSpectrum::kSampleRate));
        return buf;
    };
    auto argmax = [](const QVector<float> &v) {
        int best = 0;
        for (int i = 1; i < v.size(); ++i)
            if (v[i] > v[best])
                best = i;
        return best;
    };

    // Fast path (N = 2048 precomputed twiddles) and generic fallback (N = 1024) agree on frequency order.
    for (int n : {2048, 1024}) {
        const auto low = AudioSpectrum::computeBands(sine(n, 220.0).constData(), n);
        const auto high = AudioSpectrum::computeBands(sine(n, 4000.0).constData(), n);
        QCOMPARE(low.size(), AudioSpectrum::kBandCount);
        QCOMPARE(high.size(), AudioSpectrum::kBandCount);
        QVERIFY(argmax(low) < argmax(high));
        for (float v : low)
            QVERIFY(std::isfinite(v) && v >= 0.0f);
    }

    // Edge cases: null/empty and constant DC produce finite non-negative outputs.
    QCOMPARE(AudioSpectrum::computeBands(nullptr, 0).size(), AudioSpectrum::kBandCount);
    QVector<float> dc(AudioSpectrum::kFftSize, 0.5f);
    for (float v : AudioSpectrum::computeBands(dc.constData(), dc.size()))
        QVERIFY(std::isfinite(v) && v >= 0.0f);

    // Mode-aware step() and pushSamples() without opening PulseAudio.
    AudioSpectrum spec;
    QVERIFY(!spec.step(1.0f / 60.0f, QStringLiteral("wave")));
    QVERIFY(!spec.step(1.0f / 60.0f, QStringLiteral("spectrum")));
    spec.m_active = true;
    spec.m_playing = true;
    const auto tone = sine(AudioSpectrum::kFftSize, 1000.0);
    spec.pushSamples(tone.constData(), tone.size());

    // Wave mode populates waveform without computing FFT bars.
    QVERIFY(spec.step(1.0f / 60.0f, QStringLiteral("wave")));
    float waveEnergy = 0.0f;
    for (float v : spec.waveform())
        waveEnergy = qMax(waveEnergy, std::abs(v));
    QVERIFY(waveEnergy > 0.05f);
    QCOMPARE(spec.m_lastBandSeq, quint64(0));

    // Switching to spectrum populates bars and caches ringSeq.
    QVERIFY(spec.step(1.0f / 60.0f, QStringLiteral("spectrum")));
    float barPeak = 0.0f;
    for (float v : spec.bars())
        barPeak = qMax(barPeak, v);
    QVERIFY(barPeak > 0.05f);
    QVERIFY(spec.m_lastBandSeq > 0);
}

void KonosTests::openSubtitlesGuessAndMovieHash()
{
    const auto tv = OpenSubtitles::guess(QStringLiteral("/v/The.Wire.S02E05.1080p.WEB-DL.mkv"));
    QCOMPARE(tv.text, QString("The Wire"));
    QCOMPARE(tv.season, 2);
    QCOMPARE(tv.episode, 5);

    const auto xEp = OpenSubtitles::guess(QStringLiteral("/v/Firefly.1x09.720p.mkv"));
    QCOMPARE(xEp.text, QString("Firefly"));
    QCOMPARE(xEp.season, 1);
    QCOMPARE(xEp.episode, 9);

    const auto movie = OpenSubtitles::guess(QStringLiteral("/v/Blade.Runner.2049.(2017).2160p.UHD.BluRay.[Grp].mkv"));
    QCOMPARE(movie.text, QString("Blade Runner 2049"));
    QCOMPARE(movie.year, 2017);
    QCOMPARE(movie.season, -1);
    QCOMPARE(movie.episode, -1);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QCOMPARE(OpenSubtitles::movieHash(dir.filePath("missing.mkv")), QString());
    const QString tiny = dir.filePath("tiny.mkv");
    QVERIFY(writeBytes(tiny, QByteArray(1024, '\0')));
    QCOMPARE(OpenSubtitles::movieHash(tiny), QString());

    // 128 KiB all-zeros: hash == file size (0x20000).
    const QString zeros = dir.filePath("zeros.mkv");
    QVERIFY(writeBytes(zeros, QByteArray(131072, '\0')));
    QCOMPARE(OpenSubtitles::movieHash(zeros), QString("0000000000020000"));

    // signOut clears token + baseUrl and emits accountChanged().
    const QString settingsDir = dir.filePath("cfg");
    QVERIFY(QDir().mkpath(settingsDir));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDir);
    prefs().reload();
    prefs().set("opensubtitles/token", QStringLiteral("tok"));
    prefs().set("opensubtitles/baseUrl", QStringLiteral("vip-api.opensubtitles.com"));
    QSignalSpy spy(&OpenSubtitles::instance(), &OpenSubtitles::accountChanged);
    OpenSubtitles::instance().signOut();
    QVERIFY(prefs().string("opensubtitles/token").isEmpty());
    QVERIFY(prefs().string("opensubtitles/baseUrl").isEmpty());
    QCOMPARE(int(spy.count()), 1);
}

void KonosTests::showPresetsAttachedFileAndRules()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QByteArray oldData = qgetenv("XDG_DATA_HOME");
    qputenv("XDG_DATA_HOME", dir.path().toUtf8());
    const QString video = dir.filePath("Ep 1 #2.mkv");
    const QString sub = dir.filePath("Ep 1 #2.srt");
    const QString audio = dir.filePath("Ep 1 #2.mka");
    QVERIFY(writeBytes(video, "v"));
    QVERIFY(writeBytes(sub, "1\n00:00:01,000 --> 00:00:02,000\nhi\n"));
    QVERIFY(writeBytes(audio, "a"));

    ShowPresets::FolderTracks ft;
    ft.subFiles.insert("Ep 1 #2.mkv", sub);
    ft.audioFiles.insert("Ep 1 #2.mkv", audio);
    ShowPresets::instance().setFolderTracks(dir.path(), ft);
    auto cleanup = qScopeGuard([&] {
        ShowPresets::instance().setFolderTracks(dir.path(), {});
        if (oldData.isNull())
            qunsetenv("XDG_DATA_HOME");
        else
            qputenv("XDG_DATA_HOME", oldData);
    });

    QCOMPARE(ShowPresets::instance().attachedFile(video, true), sub);
    const QString fileUrl = QUrl::fromLocalFile(video).toString();
    QCOMPARE(ShowPresets::instance().attachedFile(fileUrl, true), sub);
    QCOMPARE(ShowPresets::instance().attachedFile(fileUrl, false), audio);

    QVERIFY(QFile::remove(sub));
    QCOMPARE(ShowPresets::instance().attachedFile(fileUrl, true), QString());

    QVERIFY(!ShowPresets::describeRule(QString()).isEmpty());
    QVERIFY(!ShowPresets::describeRule(QStringLiteral("off")).isEmpty());
    QVERIFY(!ShowPresets::describeRule(QStringLiteral("track:2")).isEmpty());
    QVERIFY(!ShowPresets::describeRule(QStringLiteral("lang:en")).isEmpty());
}

void KonosTests::effectsResetFlushAndPersistence()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());

    EffectsData def;
    QVERIFY(def.videoAdjustDefault());
    def.brightness = 1.25f;
    QVERIFY(!def.videoAdjustDefault());

    fx().d() = EffectsData{};
    fx().d().brightness = 1.4f;
    fx().d().cropTop = 12;
    QSignalSpy spy(&fx(), &Effects::changed);
    fx().commit(Effects::VideoAdjust, true);
    QCOMPARE(int(spy.count()), 1);
    fx().flush();

    // Mutate in memory without saving, then load() must restore flushed values.
    fx().d().brightness = 0.5f;
    fx().load();
    QCOMPARE(fx().data().brightness, 1.4f);
    QCOMPARE(fx().data().cropTop, 12);

    // resetGroup(VideoAdjust) restores video defaults without touching crop.
    fx().resetGroup(Effects::VideoAdjust);
    QVERIFY(fx().data().videoAdjustDefault());
    QCOMPARE(fx().data().cropTop, 12);
    fx().flush();
}

void KonosTests::shortcutsKeyTextAndPersistence()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());

    QCOMPARE(Shortcuts::keyText(QKeySequence()), QString());
    QCOMPARE(Shortcuts::keyText(QKeySequence(Qt::Key_Left)), QString("←"));
    QCOMPARE(Shortcuts::keyText(QKeySequence(Qt::Key_Escape)), QString("Esc"));
    QCOMPARE(Shortcuts::keyText(QKeySequence(QStringLiteral("Ctrl+Shift+O"))), QString("Ctrl + Shift + O"));

    Shortcuts &sc = Shortcuts::instance();
    sc.reload();
    QAction act;
    sc.bind(&act, QStringLiteral("play"));

    auto custom = sc.defaults();
    custom.insert(QStringLiteral("play"), {QKeySequence(QStringLiteral("Ctrl+P"))});
    custom.insert(QStringLiteral("mute"), {}); // explicitly cleared
    sc.setAll(custom);
    QCOMPARE(act.shortcut(), QKeySequence(QStringLiteral("Ctrl+P")));

    sc.reload();
    QCOMPARE(sc.keys(QStringLiteral("play")), QList<QKeySequence>({QKeySequence(QStringLiteral("Ctrl+P"))}));
    QVERIFY(sc.keys(QStringLiteral("mute")).isEmpty());

    // Resetting back to defaults restores original keys.
    sc.setAll(sc.defaults());
    sc.reload();
    QCOMPARE(sc.keys(QStringLiteral("play")), sc.defaults().value(QStringLiteral("play")));
}

void KonosTests::queueTabUsesCompactMusicListView()
{
    LibraryView queueView(LibraryView::QueueTab);
    auto *list = queueView.findChild<QListView *>();
    QVERIFY(list != nullptr);
    QCOMPARE(list->viewMode(), QListView::ListMode);

    queueView.setQueue({QStringLiteral("/music/01.flac"), QStringLiteral("/music/02.flac")}, 0);
    queueView.refresh();
    QCOMPARE(list->viewMode(), QListView::ListMode);
    QVERIFY(list->model() != nullptr);
    QCOMPARE(list->model()->rowCount(), 2);
}

void KonosTests::effectsBuiltInEqPresetsWithoutVlc()
{
    const QStringList names = Effects::eqPresetNames();
    QCOMPARE(names.size(), 18);
    QCOMPARE(names.first(), QString("Flat"));
    QVERIFY(names.contains("Rock"));
    QVERIFY(names.contains("Techno"));

    const QVector<float> rock = Effects::eqPresetBands(names.indexOf("Rock"));
    QCOMPARE(rock.size(), Effects::kEqBandCount);
    QVERIFY(rock.first() > 0.0f);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
    fx().applyEqPreset(names.indexOf("Club"));
    QCOMPARE(fx().data().eqPreset, names.indexOf("Club"));
    QCOMPARE(fx().data().eqPreamp, 6.0f);
    QCOMPARE(fx().data().eqBands, Effects::eqPresetBands(names.indexOf("Club")));
    fx().resetGroup(Effects::Equalizer);
    fx().flush();
}

void KonosTests::pipeWireOutRingBufferClockAndPcmTap()
{
    QCOMPARE(PipeWireOut::volumePercentToGain(0), 0.0f);
    QCOMPARE(PipeWireOut::volumePercentToGain(100), 1.0f);
    QVERIFY(PipeWireOut::volumePercentToGain(50) < 0.25f);
    QVERIFY(PipeWireOut::volumePercentToGain(125) > 1.5f);

    PipeWireOut out;
    QVERIFY(out.open({48000, 2}, {}, /*dummyMode=*/true));
    QVERIFY(out.isOpen());
    QVERIFY(out.isDummy());

    std::atomic<int> tappedFrames{0};
    float tappedPeak = 0.0f;
    out.setPcmTap([&](const float *mono, int frames, int sampleRate) {
        QCOMPARE(sampleRate, 48000);
        tappedFrames.fetch_add(frames);
        for (int i = 0; i < frames; ++i)
            tappedPeak = qMax(tappedPeak, std::abs(mono[i]));
    });

    // Write 1024 stereo frames (left = 0.5, right = 0.5 -> mono = 0.5).
    std::vector<float> buf(1024 * 2, 0.5f);
    QCOMPARE(out.writeFrames(buf.data(), 1024), 1024);
    QCOMPARE(out.bufferedFrames(), 1024);

    // Drain 512 frames -> verify PCM tap and sample clock.
    QCOMPARE(out.drainDummy(512), 512);
    QCOMPARE(out.bufferedFrames(), 512);
    QCOMPARE(out.playedFrames(), qint64(512));
    QCOMPARE(tappedFrames.load(), 512);
    QVERIFY(std::abs(tappedPeak - 0.5f) < 0.01f);

    // Flush resets buffered frames and sets new clock base.
    out.flush(48000);
    QCOMPARE(out.bufferedFrames(), 0);
    QCOMPARE(out.playedFrames(), qint64(48000));
    QCOMPARE(out.playedTimeMs(), qint64(1000));

    // EOF drain detection.
    QCOMPARE(out.writeFrames(buf.data(), 256), 256);
    out.setFinished(true);
    QVERIFY(!out.isDrained());
    out.drainDummy(512);
    QVERIFY(out.isDrained());
    out.close();
    QVERIFY(!out.isOpen());
}

void KonosTests::nativeAudioEnginePlaysAndFeedsSpectrum()
{
    const QString ffmpeg = QStandardPaths::findExecutable("ffmpeg");
    if (ffmpeg.isEmpty())
        QSKIP("ffmpeg not installed");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString flacPath = dir.filePath("tone.flac");
    QProcess p;
    p.start(ffmpeg, {"-y", "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=0.4",
                     "-ac", "2", "-metadata", "title=Phase 1 Tone", "-metadata", "artist=Konos Engine",
                     "-metadata", "album=Engine Suite", flacPath});
    QVERIFY(p.waitForFinished(15000));
    QCOMPARE(p.exitCode(), 0);

    const QString cfgDir = dir.filePath("cfg");
    QVERIFY(QDir().mkpath(cfgDir));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, cfgDir);
    prefs().reload();
    prefs().set("audio/output", QStringLiteral("dummy"));
    fx().resetGroup(Effects::AudioFilters);

    Player player;
    QVERIFY(player.isValid());

    AudioSpectrum spec;
    spec.setDirectFeed(true);
    spec.setActive(true);
    spec.setPlaying(true);
    std::atomic<int> directSamples{0};
    player.setPcmTap([&](const float *mono, int frames, int rate) {
        directSamples.fetch_add(frames);
        spec.pushDirectSamples(mono, frames, rate);
    });

    QSignalSpy endSpy(&player, &Player::endReached);
    player.open(flacPath, 0, false);
    QVERIFY(player.isUsingNativeAudio());
    QTRY_VERIFY_WITH_TIMEOUT(endSpy.count() >= 1, 5000);
    QCOMPARE(player.state(), Player::Ended);
    QCOMPARE(player.title(), QString("Phase 1 Tone"));
    QCOMPARE(player.artist(), QString("Konos Engine"));
    QCOMPARE(player.album(), QString("Engine Suite"));
    QVERIFY(player.length() >= 300 && player.length() <= 600);
    QVERIFY(directSamples.load() > 4000);

    // Direct PCM feed should have populated AudioSpectrum bars without PulseAudio!
    QVERIFY(spec.step(1.0f / 60.0f, QStringLiteral("spectrum")));
    float peak = 0.0f;
    for (float b : spec.bars())
        peak = qMax(peak, b);
    QVERIFY(peak > 0.05f);
    player.setPcmTap({});
}

void KonosTests::nativeVideoEnginePlaysVideoAudioSeeksAndChapters()
{
    const QString ffmpeg = QStandardPaths::findExecutable("ffmpeg");
    if (ffmpeg.isEmpty())
        QSKIP("ffmpeg not installed");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());

    const QString metaPath = dir.filePath("chapters.txt");
    QVERIFY(writeBytes(metaPath,
                       ";FFMETADATA1\n"
                       "title=Phase 2 Clip\n"
                       "[CHAPTER]\n"
                       "TIMEBASE=1/1000\n"
                       "START=0\n"
                       "END=700\n"
                       "title=Intro\n"
                       "[CHAPTER]\n"
                       "TIMEBASE=1/1000\n"
                       "START=700\n"
                       "END=1400\n"
                       "title=Main Part\n"));
    const QString srtPath = dir.filePath("embedded.srt");
    QVERIFY(writeBytes(srtPath, "1\n00:00:00,000 --> 00:00:01,400\nHello Native Video\n\n"));

    const QString mkvPath = dir.filePath("clip.mkv");
    QProcess p;
    p.start(ffmpeg, {"-y",
                     "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=25:duration=1.4",
                     "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=1.4",
                     "-i", srtPath,
                     "-i", metaPath,
                     "-map", "0:v", "-map", "1:a", "-map", "2:s", "-map_metadata", "3", "-map_chapters", "3",
                     "-c:v", "libx264", "-pix_fmt", "yuv420p", "-preset", "ultrafast", "-g", "10",
                     "-c:a", "aac", "-b:a", "96k",
                     "-c:s", "srt",
                     mkvPath});
    QVERIFY(p.waitForFinished(20000));
    if (p.exitCode() != 0)
        QSKIP("ffmpeg could not encode H.264/AAC test clip");

    // External sidecar subtitle next to clip.mkv.
    const QString extSrt = dir.filePath("clip.en.srt");
    QVERIFY(writeBytes(extSrt, "1\n00:00:00,000 --> 00:00:01,400\nExternal Sub Line\n\n"));

    const QString cfgDir = dir.filePath("cfg");
    QVERIFY(QDir().mkpath(cfgDir));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, cfgDir);
    prefs().reload();
    prefs().set("audio/output", QStringLiteral("dummy"));
    prefs().set("subs/fuzzy", 3);
    fx().resetGroup(Effects::AudioFilters);

    Player player;
    QVERIFY(player.isValid());

    QSignalSpy frameSpy(&player, &Player::frameReady);
    QSignalSpy seekSpy(&player, &Player::seeked);
    QSignalSpy endSpy(&player, &Player::endReached);

    player.open(mkvPath, 0, false);
    QVERIFY(player.isUsingNativeVideo());

    // Wait for first frame and track/chapter discovery.
    QTRY_VERIFY_WITH_TIMEOUT(player.hasVideo() && frameSpy.count() >= 1 && !player.chapterList().isEmpty(), 5000);
    player.pause();
    QCOMPARE(player.state(), Player::Paused);

    QCOMPARE(player.videoSize(), QSize(320, 240));
    const QImage snap = player.snapshot();
    QVERIFY(!snap.isNull());
    QCOMPARE(snap.size(), QSize(320, 240));

    // Tracks and chapters populated natively.
    QVERIFY(player.videoTracks().size() >= 2); // None + video stream
    QVERIFY(player.audioTracks().size() >= 2); // None + audio stream
    const auto subs = player.subtitleTrackList();
    QVERIFY(subs.size() >= 2); // embedded + sidecar clip.en.srt
    QVERIFY(!subs.first().external);
    QVERIFY(subs.last().external);
    QCOMPARE(subs.last().file, extSrt);

    const auto chapters = player.chapterList();
    QCOMPARE(chapters.size(), 2);
    QCOMPARE(chapters[0].name, QString("Intro"));
    QCOMPARE(chapters[1].name, QString("Main Part"));

    // Selecting external text subtitle keeps native video engine active and renders text cues.
    player.setSubtitleTrack(subs.last().id);
    QVERIFY(player.isUsingNativeVideo());
    QVERIFY(player.isNativeSubtitleActive());
    QTRY_VERIFY_WITH_TIMEOUT(!player.activeSubtitleText(500).isEmpty(), 3000);
    QCOMPARE(player.activeSubtitleText(500), QString("External Sub Line"));

    // Seeking while paused updates time and emits seeked.
    player.seek(700);
    QTRY_VERIFY_WITH_TIMEOUT(seekSpy.count() >= 1, 3000);
    QCOMPARE(player.currentChapter(), 1);

    // Resume and play cleanly to EOF.
    player.play();
    QTRY_VERIFY_WITH_TIMEOUT(endSpy.count() >= 1, 5000);
    QCOMPARE(player.state(), Player::Ended);
}

void KonosTests::nativeVideoEngineHandlesAudioLessVideo()
{
    const QString ffmpeg = QStandardPaths::findExecutable("ffmpeg");
    if (ffmpeg.isEmpty())
        QSKIP("ffmpeg not installed");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString mp4Path = dir.filePath("silent.mp4");
    QProcess p;
    p.start(ffmpeg, {"-y",
                     "-f", "lavfi", "-i", "color=c=blue:s=160x120:r=25:d=0.4",
                     "-an", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-preset", "ultrafast",
                     mp4Path});
    QVERIFY(p.waitForFinished(15000));
    if (p.exitCode() != 0)
        QSKIP("ffmpeg could not encode silent MP4 test clip");

    const QString cfgDir = dir.filePath("cfg");
    QVERIFY(QDir().mkpath(cfgDir));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, cfgDir);
    prefs().reload();
    prefs().set("audio/output", QStringLiteral("dummy"));
    fx().resetGroup(Effects::AudioFilters);

    Player player;
    QVERIFY(player.isValid());

    QSignalSpy endSpy(&player, &Player::endReached);
    player.open(mp4Path, 0, false);
    QVERIFY(player.isUsingNativeVideo());
    QTRY_VERIFY_WITH_TIMEOUT(endSpy.count() >= 1, 5000);
    QCOMPARE(player.state(), Player::Ended);
    QCOMPARE(player.videoSize(), QSize(160, 120));
    QVERIFY(player.audioTracks().isEmpty());
}

void KonosTests::nativeSubtitlesLibassRendersStyledAss()
{
    if (!NativeSubtitleRenderer::hasLibass())
        QSKIP("libass not enabled");

    const QByteArray assScript =
        "[Script Info]\n"
        "ScriptType: v4.00+\n"
        "PlayResX: 320\n"
        "PlayResY: 240\n"
        "\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Sans,28,&H0000FFFF,&H000000FF,&H00000000,&H80000000,1,0,0,0,100,100,0,0,1,2,0,5,10,10,10,1\n"
        "\n"
        "[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:00.10,0:00:02.00,Default,,0,0,0,,HELLO LIBASS\n";

    NativeSubtitleRenderer renderer;
    renderer.setVideoStorageSize(QSize(320, 240));
    QVERIFY(renderer.loadAssMemory(assScript));
    QCOMPARE(renderer.mode(), NativeSubtitleRenderer::Mode::Ass);

    const auto ov1 = renderer.render(500, QSize(320, 240));
    QVERIFY(!ov1.image.isNull());
    QVERIFY(ov1.normRect.width() > 0.05 && ov1.normRect.height() > 0.05);
    QVERIFY(ov1.normRect.left() >= 0.0 && ov1.normRect.right() <= 1.001);
    QVERIFY(ov1.normRect.top() >= 0.0 && ov1.normRect.bottom() <= 1.001);

    int visiblePixels = 0;
    for (int y = 0; y < ov1.image.height(); ++y) {
        const auto *row = reinterpret_cast<const QRgb *>(ov1.image.constScanLine(y));
        for (int x = 0; x < ov1.image.width(); ++x) {
            if (qAlpha(row[x]) > 64)
                ++visiblePixels;
        }
    }
    QVERIFY(visiblePixels > 30);

    // Same timestamp + size should hit the libass change-detection cache.
    const auto ovCached = renderer.render(500, QSize(320, 240));
    QCOMPARE(ovCached.serial, ov1.serial);

    // After the dialogue ends, overlay clears cleanly.
    const auto ovEmpty = renderer.render(5000, QSize(320, 240));
    QVERIFY(ovEmpty.image.isNull());

    // Clearing fonts and resetting must safely tear down ASS_Renderer before ass_clear_fonts().
    renderer.clearFonts();
    renderer.resetAll();
    QVERIFY(renderer.loadAssMemory(assScript));
    QVERIFY(!renderer.render(500, QSize(320, 240)).image.isNull());
}

void KonosTests::nativeSubtitlesBitmapPgsAndVobSubOverlay()
{
    NativeSubtitleRenderer renderer;
    renderer.initBitmapMode(QSize(1920, 1080));
    QCOMPARE(renderer.mode(), NativeSubtitleRenderer::Mode::Bitmap);

    QImage bmp(100, 40, QImage::Format_ARGB32_Premultiplied);
    bmp.fill(qRgba(255, 255, 0, 255));
    renderer.pushBitmapCue(1000, 5000, {{bmp, 910, 960}}, QSize(1920, 1080));
    // PGS clear display-set packet at 2500ms caps the previous cue's end time.
    renderer.pushBitmapCue(2500, 2500, {}, QSize(1920, 1080));

    QVERIFY(renderer.render(500, QSize(1920, 1080)).image.isNull());
    const auto active = renderer.render(1500, QSize(1920, 1080));
    QVERIFY(!active.image.isNull());
    QCOMPARE(active.image.size(), QSize(100, 40));
    QVERIFY(std::abs(active.normRect.x() - (910.0 / 1920.0)) < 0.002);
    QVERIFY(std::abs(active.normRect.y() - (960.0 / 1080.0)) < 0.002);
    QVERIFY(renderer.render(2600, QSize(1920, 1080)).image.isNull());

    renderer.clearDynamicCues();
    QVERIFY(renderer.render(1500, QSize(1920, 1080)).image.isNull());
}

void KonosTests::nativeVideoEngineRendersEmbeddedAssWithoutVlcFallback()
{
    if (!NativeSubtitleRenderer::hasLibass())
        QSKIP("libass not enabled");
    const QString ffmpeg = QStandardPaths::findExecutable("ffmpeg");
    if (ffmpeg.isEmpty())
        QSKIP("ffmpeg not installed");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString assPath = dir.filePath("styled.ass");
    QVERIFY(writeBytes(
        assPath,
        "[Script Info]\n"
        "ScriptType: v4.00+\n"
        "PlayResX: 320\n"
        "PlayResY: 240\n"
        "\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n"
        "Style: Default,Sans,28,&H00FFFFFF,&H000000FF,&H00000000,&H80000000,1,0,0,0,100,100,0,0,1,2,0,2,10,10,10,1\n"
        "\n"
        "[Events]\n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n"
        "Dialogue: 0,0:00:00.00,0:00:01.40,Default,,0,0,0,,Embedded ASS Line\n"));

    const QString mkvPath = dir.filePath("ass_clip.mkv");
    QProcess p;
    p.start(ffmpeg, {"-y",
                     "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=25:duration=1.4",
                     "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=1.4",
                     "-i", assPath,
                     "-map", "0:v", "-map", "1:a", "-map", "2:s",
                     "-c:v", "libx264", "-pix_fmt", "yuv420p", "-preset", "ultrafast", "-g", "10",
                     "-c:a", "aac", "-b:a", "96k",
                     "-c:s", "ass",
                     mkvPath});
    QVERIFY(p.waitForFinished(20000));
    if (p.exitCode() != 0)
        QSKIP("ffmpeg could not encode MKV with embedded ASS track");

    const QString cfgDir = dir.filePath("cfg");
    QVERIFY(QDir().mkpath(cfgDir));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, cfgDir);
    prefs().reload();
    prefs().set("audio/output", QStringLiteral("dummy"));
    fx().resetGroup(Effects::AudioFilters);
    fx().d().subEmbeddedStyle = true;

    Player player;
    QVERIFY(player.isValid());
    player.open(mkvPath, 0, false);
    QVERIFY(player.isUsingNativeVideo());
    QTRY_VERIFY_WITH_TIMEOUT(player.hasVideo() && !player.subtitleTrackList().isEmpty(), 5000);
    player.pause();

    // Selecting embedded styled ASS stays on native video engine (NO libVLC fallback!).
    const int subId = player.subtitleTrackList().first().id;
    player.setSubtitleTrack(subId);
    QVERIFY(player.isUsingNativeVideo());
    QVERIFY(player.hasSubtitleOverlay());
    QCOMPARE(player.subtitleTrack(), subId);

    // Wait for demux micro-seek to feed the embedded ASS dialogue packet into libass.
    QTRY_VERIFY_WITH_TIMEOUT(!player.renderSubtitleOverlay(500, QSize(320, 240)).image.isNull(), 5000);
    const auto ov = player.renderSubtitleOverlay(500, QSize(320, 240));
    QVERIFY(!ov.image.isNull());
    QVERIFY(ov.image.width() > 10 && ov.image.height() > 6);

    // Disabling embedded style switches cleanly back to plain text cues without leaving native video.
    fx().d().subEmbeddedStyle = false;
    player.setSubtitleTrack(subId);
    QVERIFY(player.isUsingNativeVideo());
    QVERIFY(!player.hasSubtitleOverlay());
    QVERIFY(player.isNativeSubtitleActive());
    fx().d().subEmbeddedStyle = true;
}

void KonosTests::nativeAudioDspBuildsAndProcessesFullFilterChain()
{
    EffectsData ed;
    // Bypass when nothing is enabled at 1.0x.
    QVERIFY(NativeAudioDsp::buildFilterSpec(1.0f, ed, 48000).isEmpty());

    // Enable EQ + Compressor + Headphone Spatializer + Stereo Widen + Normalize + 1.25x tempo.
    ed.eqEnabled = true;
    ed.eqTwoPass = true;
    ed.eqPreamp = 14.0f;
    ed.eqBands = {3.0f, 2.0f, 0.0f, -1.0f, 0.0f, 1.5f, 2.5f, 3.0f, 2.0f, 1.0f};
    ed.compEnabled = true;
    ed.spatialEnabled = true;
    ed.spatialMode = 0; // headphone bs2b
    ed.widenEnabled = true;
    ed.normalize = true;

    const QString specHp = NativeAudioDsp::buildFilterSpec(1.25f, ed, 48000);
    QVERIFY(specHp.contains("atempo="));
    QVERIFY(specHp.contains("equalizer="));
    QVERIFY(specHp.contains("acompressor="));
    QVERIFY(specHp.contains("stereowiden="));
    QVERIFY(specHp.contains("dynaudnorm="));
    QVERIFY(specHp.contains("aformat=sample_fmts=flt:channel_layouts=stereo:sample_rates=48000"));

    // Generate 4096 stereo frames of 440 Hz sine wave.
    std::vector<float> sine(4096 * 2);
    for (int i = 0; i < 4096; ++i) {
        const float v = 0.25f * std::sin(2.0f * 3.14159265f * 440.0f * float(i) / 48000.0f);
        sine[size_t(i) * 2] = v;
        sine[size_t(i) * 2 + 1] = v;
    }

    auto verifyChain = [&](const QString &spec) {
        NativeAudioDsp dsp;
        QVERIFY2(dsp.init(48000, spec), qPrintable(spec));
        QVERIFY(dsp.isActive());
        // Re-initializing with dsp.spec() (as done on seek) must preserve the active chain!
        QVERIFY(dsp.init(48000, dsp.spec()));
        QVERIFY(dsp.isActive());
        QCOMPARE(dsp.spec(), spec);
        int totalOut = 0;
        float peak = 0.0f;
        bool allFinite = true;
        auto collect = [&](const float *pcm, int frames) {
            totalOut += frames;
            for (int i = 0; i < frames * 2; ++i) {
                if (!std::isfinite(pcm[i]))
                    allFinite = false;
                peak = qMax(peak, std::abs(pcm[i]));
            }
            return true;
        };
        QVERIFY(dsp.process(sine.data(), 4096, collect));
        dsp.flush(collect);
        QVERIFY(allFinite);
        QVERIFY(totalOut > 1000);
        QVERIFY(peak > 0.01f);
    };

    verifyChain(specHp);

    // Also test room reverb spatializer mode (spatialMode == 1).
    ed.spatialMode = 1;
    ed.reverbSize = 7.0f;
    ed.reverbWidth = 8.0f;
    ed.reverbWet = 4.0f;
    ed.reverbDry = 6.0f;
    ed.reverbDamp = 4.0f;
    const QString specRoom = NativeAudioDsp::buildFilterSpec(1.0f, ed, 48000);
    QVERIFY(specRoom.contains("aecho="));
    verifyChain(specRoom);
}

void KonosTests::nativePlayerKeepsNativeEngineWithAudioEffectsAndRecording()
{
    const QString ffmpeg = QStandardPaths::findExecutable("ffmpeg");
    if (ffmpeg.isEmpty())
        QSKIP("ffmpeg not installed");

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString mp4Path = dir.filePath("rec_src.mp4");
    QProcess p;
    p.start(ffmpeg, {"-y",
                     "-f", "lavfi", "-i", "testsrc2=size=160x120:rate=25:duration=0.8",
                     "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000:duration=0.8",
                     "-c:v", "libx264", "-pix_fmt", "yuv420p", "-preset", "ultrafast", "-g", "10",
                     "-c:a", "aac", "-b:a", "96k",
                     mp4Path});
    QVERIFY(p.waitForFinished(20000));
    if (p.exitCode() != 0)
        QSKIP("ffmpeg could not encode MP4 test clip");

    const QString cfgDir = dir.filePath("cfg");
    const QString recDir = dir.filePath("recordings");
    QVERIFY(QDir().mkpath(cfgDir));
    QVERIFY(QDir().mkpath(recDir));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, cfgDir);
    prefs().reload();
    prefs().set("audio/output", QStringLiteral("dummy"));
    prefs().set("record/dir", recDir);

    fx().resetGroup(Effects::Equalizer);
    fx().resetGroup(Effects::AudioFilters);
    fx().d().eqEnabled = true;
    fx().d().compEnabled = true;
    fx().d().widenEnabled = true;
    fx().d().normalize = true;
    auto resetFx = qScopeGuard([] {
        fx().resetGroup(Effects::Equalizer);
        fx().resetGroup(Effects::AudioFilters);
    });

    Player player;
    QVERIFY(player.isValid());
    player.setRecording(true);

    QSignalSpy endSpy(&player, &Player::endReached);
    player.open(mp4Path, 0, false);
    // Stays 100% native even with full audio DSP chain + live MPEG-TS recording!
    QVERIFY(player.isUsingNativeVideo());
    QVERIFY(!player.recordingPath().isEmpty());

    QTRY_VERIFY_WITH_TIMEOUT(endSpy.count() >= 1, 5000);
    player.setRecording(false);
    QCOMPARE(player.state(), Player::Ended);

    const QFileInfo recInfo(player.recordingPath());
    QVERIFY2(recInfo.exists() && recInfo.size() > 2048, qPrintable(player.recordingPath()));
}

void KonosTests::nativeVideoRoutesNetworkAndAdaptiveStreams()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
    prefs().reload();
    prefs().set("audio/output", QStringLiteral("dummy"));

    Player player;
    QVERIFY(player.isValid());

    // Deferred paused opens check engine routing cleanly without making network calls.
    player.open(QStringLiteral("https://stream.example.invalid/live/playlist.m3u8"), 0, true);
    QVERIFY(player.isUsingNativeVideo());

    player.open(QStringLiteral("https://radio.example.invalid/stream"), 0, true);
    QVERIFY(player.isUsingNativeVideo());

    player.open(QStringLiteral("rtsp://camera.example.invalid:554/main"), 0, true);
    QVERIFY(player.isUsingNativeVideo());

    player.open(QStringLiteral("https://cdn.example.invalid/track.flac"), 0, true);
    QVERIFY(player.isUsingNativeAudio());

    // Optical discs now route to Phase 5 NativeDiscPlayer (libcdio / libdvdnav / libbluray).
    player.open(QStringLiteral("dvd:///dev/sr0"), 0, true);
    QVERIFY(!player.isUsingNativeVideo());
    QVERIFY(!player.isUsingNativeAudio());
    QCOMPARE(player.isUsingNativeDisc(), NativeDiscPlayer::hasDvdNav());
}

void KonosTests::nativeDiscCapabilitiesRoutingAndUrlParsing()
{
    QVERIFY(NativeDiscPlayer::hasCdio());
    QVERIFY(NativeDiscPlayer::hasDvdNav());
    QVERIFY(NativeDiscPlayer::hasBluray());

    const auto cd = NativeDiscPlayer::parseLocation(QStringLiteral("cdda:///dev/sr0#5"));
    QCOMPARE(cd.kind, NativeDiscPlayer::Kind::AudioCd);
    QCOMPARE(cd.path, QStringLiteral("/dev/sr0"));
    QCOMPARE(cd.cdTrack, 5);

    const auto dvd = NativeDiscPlayer::parseLocation(QStringLiteral("dvd:///dev/sr0"));
    QCOMPARE(dvd.kind, NativeDiscPlayer::Kind::Dvd);
    QCOMPARE(dvd.path, QStringLiteral("/dev/sr0"));

    const auto bd = NativeDiscPlayer::parseLocation(QStringLiteral("bluray:///run/media/My%20Disc%20%231"));
    QCOMPARE(bd.kind, NativeDiscPlayer::Kind::BluRay);
    QCOMPARE(bd.path, QStringLiteral("/run/media/My Disc #1"));

    const auto dvdHash = NativeDiscPlayer::parseLocation(QStringLiteral("dvd:///media/Disc #1?v=2/VIDEO_TS"));
    QCOMPARE(dvdHash.kind, NativeDiscPlayer::Kind::Dvd);
    QCOMPARE(dvdHash.path, QStringLiteral("/media/Disc #1?v=2/VIDEO_TS"));

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, dir.path());
    prefs().reload();
    prefs().set("audio/output", QStringLiteral("dummy"));

    Player player;
    QVERIFY(player.isValid());

    player.open(QStringLiteral("cdda:///dev/sr0#2"), 0, true);
    QVERIFY(player.isUsingNativeDisc());
    player.open(QStringLiteral("dvd:///dev/sr0"), 0, true);
    QVERIFY(player.isUsingNativeDisc());
    player.open(QStringLiteral("bluray:///run/media/TestDisc"), 0, true);
    QVERIFY(player.isUsingNativeDisc());
}

void KonosTests::nativeDiscDvdClutAndMenuHighlightOverlay()
{
    // BT.601 limited-range YCrCb -> ARGB conversion.
    const uint32_t white = NativeDiscPlayer::dvdClutToArgb(0x00EB8080u, 0xFF);
    QVERIFY(qRed(white) >= 250 && qGreen(white) >= 250 && qBlue(white) >= 250 && qAlpha(white) == 255);

    const uint32_t black = NativeDiscPlayer::dvdClutToArgb(0x00108080u, 0xFF);
    QVERIFY(qRed(black) <= 5 && qGreen(black) <= 5 && qBlue(black) <= 5 && qAlpha(black) == 255);

    const uint32_t red = NativeDiscPlayer::dvdClutToArgb(0x0051F05Au, 0xFF);
    QVERIFY(qRed(red) >= 220 && qGreen(red) <= 20 && qBlue(red) <= 20);

    // Interactive DVD menu highlight renders both standalone and merged with a VobSub bitmap.
    NativeSubtitleRenderer renderer;
    QVERIFY(!renderer.hasMenuHighlight());
    renderer.setMenuHighlight(QRectF(0.25, 0.50, 0.30, 0.10), true);
    QVERIFY(renderer.hasMenuHighlight());

    const auto hiOnly = renderer.render(0, QSize(720, 480));
    QVERIFY(!hiOnly.image.isNull());
    QVERIFY(hiOnly.image.width() >= 200 && hiOnly.image.height() >= 40);
    QCOMPARE(hiOnly.normRect, QRectF(0.25, 0.50, 0.30, 0.10));

    renderer.initBitmapMode(QSize(720, 480));
    QImage spu(100, 30, QImage::Format_ARGB32_Premultiplied);
    spu.fill(qRgba(255, 255, 255, 255));
    renderer.pushBitmapCue(0, 5000, {{spu, 100, 100}}, QSize(720, 480));

    const auto merged = renderer.render(1000, QSize(720, 480));
    QVERIFY(!merged.image.isNull());
    QVERIFY(merged.normRect.contains(QRectF(0.25, 0.50, 0.30, 0.10)));

    renderer.setMenuHighlight({}, false);
    QVERIFY(!renderer.hasMenuHighlight());

    // Exiting a DVD menu clears both the persistent menu SPU bitmap cue and bitmap mode.
    renderer.pushBitmapCue(0, qint64(1) << 50, {{spu, 100, 100}}, QSize(720, 480));
    QVERIFY(!renderer.render(30000, QSize(720, 480)).image.isNull());
    renderer.clearTrack();
    QVERIFY(!renderer.isActive());
    QVERIFY(renderer.render(30000, QSize(720, 480)).image.isNull());
}

void KonosTests::nativeEngineModulesAndStreamArgs()
{
    const QString summary = Player::engineSummary();
    QVERIFY(summary.contains(QStringLiteral("FFmpeg")));
    QVERIFY(!summary.contains(QStringLiteral("VLC"), Qt::CaseInsensitive));

    const auto audioFilters = Player::filterModules(true);
    const auto videoFilters = Player::filterModules(false);
    auto hasFilter = [](const QList<QPair<QString, QString>> &list, const QString &name) {
        for (const auto &p : list) {
            if (p.first == name)
                return true;
        }
        return false;
    };
    QVERIFY(hasFilter(audioFilters, QStringLiteral("acompressor")));
    QVERIFY(hasFilter(audioFilters, QStringLiteral("equalizer")));
    QVERIFY(hasFilter(videoFilters, QStringLiteral("yadif")));

    const auto modules = Player::engineModules();
    QVERIFY(modules.size() > 50);

    const QStringList transcodeArgs = SoutJob::ffmpegStreamArgs(QStringLiteral("/tmp/movie.mkv"), 8080, true);
    QVERIFY(transcodeArgs.contains(QStringLiteral("-c:v")));
    QVERIFY(transcodeArgs.contains(QStringLiteral("libx264")));
    QVERIFY(transcodeArgs.contains(QStringLiteral("-listen")));
    QVERIFY(transcodeArgs.contains(QStringLiteral("1")));
    QVERIFY(transcodeArgs.contains(QStringLiteral("-f")));
    QVERIFY(transcodeArgs.contains(QStringLiteral("mpegts")));
    QVERIFY(transcodeArgs.contains(QStringLiteral("http://0.0.0.0:8080/stream")));

    const QStringList copyArgs = SoutJob::ffmpegStreamArgs(QStringLiteral("/tmp/movie.mkv"), 9090, false);
    QVERIFY(copyArgs.contains(QStringLiteral("-c")));
    QVERIFY(copyArgs.contains(QStringLiteral("copy")));
    QVERIFY(copyArgs.contains(QStringLiteral("http://0.0.0.0:9090/stream")));
}

void KonosTests::homeFavoritesOrderArtistsAlbumsVideos()
{
    QTemporaryDir dir;
    const QByteArray oldConfig = qgetenv("XDG_CONFIG_HOME");
    const QByteArray oldData = qgetenv("XDG_DATA_HOME");
    qputenv("XDG_CONFIG_HOME", dir.path().toUtf8());
    qputenv("XDG_DATA_HOME", dir.path().toUtf8());
    auto restoreEnv = qScopeGuard([&] {
        library().flush();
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
    database().close();
    library().reloadFromStorage();

    // Add one of each favorite kind in mixed order; HomePage must still order
    // them vertically as: Favorite Artists -> Favorite Albums -> Favorite Videos.
    library().addFavorite({QStringLiteral("video"), dir.path() + QStringLiteral("/clip.mkv"), QStringLiteral("clip.mkv"),
                           QStringLiteral("Videos"), {}});
    library().addFavorite({QStringLiteral("album"), QStringLiteral("Blood Fire Death\nBathory"),
                           QStringLiteral("Blood Fire Death"), QStringLiteral("Bathory"), {}});
    library().addFavorite({QStringLiteral("artist"), QStringLiteral("Bathory"), QStringLiteral("Bathory"), {}, {}});

    QVERIFY(library().isFavorite(QStringLiteral("artist"), QStringLiteral("Bathory")));
    QVERIFY(library().isFavorite(QStringLiteral("album"), QStringLiteral("Blood Fire Death\nBathory")));
    QVERIFY(library().isFavorite(QStringLiteral("video"), dir.path() + QStringLiteral("/clip.mkv")));

    // Persist and verify reload preserves artist favorites.
    library().flush();
    database().close();
    library().reloadFromStorage();
    QVERIFY(library().isFavorite(QStringLiteral("artist"), QStringLiteral("Bathory")));

    HomePage home;
    home.resize(1200, 800);
    home.show();
    home.reload();
    QApplication::processEvents();

    QPushButton *artistsHdr = nullptr;
    QPushButton *albumsHdr = nullptr;
    QPushButton *videosHdr = nullptr;
    for (QPushButton *b : home.findChildren<QPushButton *>()) {
        if (b->text() == QLatin1String("Favorite Artists"))
            artistsHdr = b;
        else if (b->text() == QLatin1String("Favorite Albums"))
            albumsHdr = b;
        else if (b->text() == QLatin1String("Favorite Videos"))
            videosHdr = b;
    }
    QVERIFY(artistsHdr != nullptr && artistsHdr->isVisible());
    QVERIFY(albumsHdr != nullptr && albumsHdr->isVisible());
    QVERIFY(videosHdr != nullptr && videosHdr->isVisible());

    const int yArtists = artistsHdr->mapTo(&home, QPoint(0, 0)).y();
    const int yAlbums = albumsHdr->mapTo(&home, QPoint(0, 0)).y();
    const int yVideos = videosHdr->mapTo(&home, QPoint(0, 0)).y();
    QVERIFY(yArtists < yAlbums);
    QVERIFY(yAlbums < yVideos);
}

void KonosTests::videosMenuExclusionAndPersistence()
{
    QTemporaryDir dir;
    const QByteArray oldConfig = qgetenv("XDG_CONFIG_HOME");
    const QByteArray oldData = qgetenv("XDG_DATA_HOME");
    qputenv("XDG_CONFIG_HOME", dir.path().toUtf8());
    qputenv("XDG_DATA_HOME", dir.path().toUtf8());
    auto restoreEnv = qScopeGuard([&] {
        library().flush();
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
    database().close();
    library().reloadFromStorage();

    const QString vidRoot = dir.path() + QStringLiteral("/Videos");
    const QString subDir = vidRoot + QStringLiteral("/Paranoid");
    QVERIFY(QDir().mkpath(subDir));
    const QString keepVid = vidRoot + QStringLiteral("/keep.mkv");
    const QString hideVid = vidRoot + QStringLiteral("/hide.mkv");
    const QString nestedVid = subDir + QStringLiteral("/ep01.mkv");
    QVERIFY(writeBytes(keepVid, "dummy"));
    QVERIFY(writeBytes(hideVid, "dummy"));
    QVERIFY(writeBytes(nestedVid, "dummy"));

    // Add music favorites and verify removing a video does NOT wipe them even when MusicIndex is empty.
    library().addFavorite({QStringLiteral("album"), QStringLiteral("Paranoid\nBlack Sabbath"),
                           QStringLiteral("Paranoid"), QStringLiteral("Black Sabbath"), {}});
    library().addFavorite({QStringLiteral("artist"), QStringLiteral("Black Sabbath"),
                           QStringLiteral("Black Sabbath"), {}, {}});
    library().forgetLocations({hideVid});
    QVERIFY(library().isFavorite(QStringLiteral("album"), QStringLiteral("Paranoid\nBlack Sabbath")));
    QVERIFY(library().isFavorite(QStringLiteral("artist"), QStringLiteral("Black Sabbath")));

    // Before exclusion: subfolder + both videos appear in Videos filter (0).
    QCOMPARE(library().listFolder(vidRoot, 0).size(), 3);

    // Exclude subfolder and one video file without deleting them from disk.
    library().excludeVideoPaths({subDir, hideVid});
    QCOMPARE(library().excludedVideoCount(), 2);
    QVERIFY(library().isVideoExcluded(subDir));
    QVERIFY(library().isVideoExcluded(hideVid));
    QVERIFY(library().isVideoExcluded(nestedVid)); // ancestor folder exclusion applies to children
    QCOMPARE(library().listFolder(subDir, 0).size(), 0);
    QVERIFY(QFileInfo::exists(subDir));
    QVERIFY(QFileInfo::exists(hideVid));

    const QList<LibraryEntry> filtered = library().listFolder(vidRoot, 0);
    QCOMPARE(filtered.size(), 1);
    QCOMPARE(filtered.first().path, keepVid);

    // Verify SQLite persistence across close + reload.
    library().flush();
    database().close();
    library().reloadFromStorage();
    QCOMPARE(library().excludedVideoCount(), 2);
    QCOMPARE(library().listFolder(vidRoot, 0).size(), 1);

    // Restoring excluded videos brings both back immediately.
    library().clearExcludedVideos();
    QCOMPARE(library().excludedVideoCount(), 0);
    QCOMPARE(library().listFolder(vidRoot, 0).size(), 3);
}

void KonosTests::videoFolderBoxArtAndQueryCleanup()
{
    QCOMPARE(ArtSources::cleanVideoQuery(QStringLiteral("Breaking.Bad.S01.1080p.BluRay")),
             QStringLiteral("Breaking Bad"));
    QCOMPARE(ArtSources::cleanVideoQuery(QStringLiteral("The Matrix (1999) [4K HDR]")),
             QStringLiteral("The Matrix"));
    QCOMPARE(ArtSources::cleanVideoQuery(QStringLiteral("Cowboy_Bebop_Complete")),
             QStringLiteral("Cowboy Bebop"));
    QCOMPARE(ArtSources::cleanVideoQuery(QStringLiteral("Blade Runner - 1080p BluRay")),
             QStringLiteral("Blade Runner"));
    QVERIFY(ArtSources::videoSources().contains(ArtSources::ITunes));
    QVERIFY(ArtSources::videoSources().contains(ArtSources::TvMaze));

    QTemporaryDir dir;
    const QByteArray oldCache = qgetenv("XDG_CACHE_HOME");
    qputenv("XDG_CACHE_HOME", dir.path().toUtf8());
    auto restoreEnv = qScopeGuard([&] {
        if (oldCache.isNull())
            qunsetenv("XDG_CACHE_HOME");
        else
            qputenv("XDG_CACHE_HOME", oldCache);
    });

    const QString folder = dir.path() + QStringLiteral("/The Matrix");
    QVERIFY(QDir().mkpath(folder));
    QVERIFY(!Thumbnailer::hasCustomFolderArt(folder));

    // Create a valid PNG image in memory.
    QImage sample(64, 96, QImage::Format_RGB32);
    sample.fill(QColor(0x20, 0x60, 0xa0));
    QByteArray pngBytes;
    QBuffer buf(&pngBytes);
    buf.open(QIODevice::WriteOnly);
    QVERIFY(sample.save(&buf, "PNG"));

    bool doneCalled = false;
    QString saveErr;
    Thumbnailer::instance().setFolderArt(folder, pngBytes, true, [&](const QString &err) {
        doneCalled = true;
        saveErr = err;
    });
    QTRY_VERIFY(doneCalled);
    QCOMPARE(saveErr, QString());
    QVERIFY(Thumbnailer::hasCustomFolderArt(folder));
    QVERIFY(QFile::exists(folder + QStringLiteral("/poster.jpg")));

    // Clearing removes the cached custom box art cleanly.
    Thumbnailer::instance().clearFolderArt(folder);
    QVERIFY(!Thumbnailer::hasCustomFolderArt(folder));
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
