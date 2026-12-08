#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QSettings>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "collation.h"
#include "datafile.h"
#include "librarylocation.h"
#include "locations.h"
#include "prefs.h"
#include "subtitleparse.h"
#include "updatemanifest.h"
#include "versioncmp.h"

// Unit tests for the parts of Konos that are plain logic: version ordering
// (which decides whether an update is offered), subtitle parsing (SRT, WebVTT
// and SSA/ASS), which files count as what, and where a library request lands.
// None of it needs a window, libVLC or a network.
class KonosTests : public QObject
{
    Q_OBJECT
private slots:
    void versionOrder_data();
    void versionOrder();
    void srtParsesCues();
    void srtWithBracketedEventsText();
    void vttParsesCues();
    void assParsesCues();
    void assReorderedColumnsAndCommasInText();
    void windows1252FallsBack();
    void cuesAreSortedAndInvalidOnesDropped();
    void simultaneousCuesPreserveOrder();
    void nonSubtitleDataGivesNothing();
    void updateManifest();
    void updateManifestRejectsBadData_data();
    void updateManifestRejectsBadData();
    void dataFileRoundTripAndRecovery();
    void prefsCacheAndReload();
    void fileKinds_data();
    void fileKinds();
    void urlsAreToldApartFromPaths();
    void sectionsHaveANameAndAnIcon();
    void musicMeansArtists();
    void textSortsTheWayTheLibraryDoes();
};

void KonosTests::versionOrder_data()
{
    QTest::addColumn<QString>("a");
    QTest::addColumn<QString>("b");
    QTest::addColumn<int>("sign");

    QTest::newRow("same") << "0.7.13" << "0.7.13" << 0;
    QTest::newRow("v prefix") << "v0.7.13" << "0.7.13" << 0;
    QTest::newRow("missing part") << "1.0" << "1.0.0" << 0;
    QTest::newRow("numbers not text") << "0.7.9" << "0.7.10" << -1;
    QTest::newRow("beta before release") << "0.7.13-beta" << "0.7.13" << -1;
    QTest::newRow("rc before release") << "0.7.13-rc" << "0.7.13" << -1;
    QTest::newRow("beta before rc") << "0.7.13-beta" << "0.7.13-rc" << -1;
    QTest::newRow("beta numbers") << "0.7.13-beta.2" << "0.7.13-beta.10" << -1;
    QTest::newRow("next beta") << "0.7.14-beta" << "0.7.13" << 1;
    QTest::newRow("major") << "1.0.0" << "0.9.9" << 1;
}

void KonosTests::versionOrder()
{
    QFETCH(QString, a);
    QFETCH(QString, b);
    QFETCH(int, sign);

    const int got = compareVersions(a, b);
    QCOMPARE(got < 0 ? -1 : got > 0 ? 1 : 0, sign);
}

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

void KonosTests::updateManifest()
{
    const QByteArray json = R"({
        "version": "0.7.14-beta",
        "page": "https://gitlab.com/thedoodabides87/konos/-/releases",
        "appimage": {
            "url": "https://thedoodabides87.gitlab.io/konos/Konos-0.7.14-beta-x86_64.AppImage",
            "size": 123456,
            "sha256": "ABCDEF"
        }
    })";

    UpdateManifest m;
    QVERIFY(parseUpdateManifest(json, m));
    QCOMPARE(m.version, QStringLiteral("0.7.14-beta"));
    QCOMPARE(m.page, QStringLiteral("https://gitlab.com/thedoodabides87/konos/-/releases"));
    QCOMPARE(m.appImageUrl,
             QStringLiteral("https://thedoodabides87.gitlab.io/konos/Konos-0.7.14-beta-x86_64.AppImage"));
    QCOMPARE(m.appImageSize, qint64(123456));
    QCOMPARE(m.appImageSha256, QStringLiteral("abcdef"));

    // A release without an AppImage is still a valid manifest.
    UpdateManifest noImage;
    QVERIFY(parseUpdateManifest(R"({"version": "0.7.14"})", noImage));
    QVERIFY(noImage.appImageUrl.isEmpty());
    QCOMPARE(noImage.appImageSize, qint64(-1));
}

void KonosTests::updateManifestRejectsBadData_data()
{
    QTest::addColumn<QByteArray>("json");
    QTest::newRow("not JSON") << QByteArray("not json");
    QTest::newRow("not an object") << QByteArray("[1, 2]");
    QTest::newRow("no version") << QByteArray(R"({"page": "x"})");
    QTest::newRow("blank version") << QByteArray(R"({"version": "  "})");
    QTest::newRow("image without url") << QByteArray(R"({"version": "1.0", "appimage": {"size": 1}})");
    QTest::newRow("http appimage url")
        << QByteArray(R"({"version": "1.0", "appimage": {"url": "http://example.com/a.AppImage", "size": 10, "sha256": "abcd"}})");
    QTest::newRow("file page url") << QByteArray(R"({"version": "1.0", "page": "file:///etc/passwd"})");
    QTest::newRow("javascript page url") << QByteArray(R"json({"version": "1.0", "page": "javascript:alert(1)"})json");
    QTest::newRow("zero appimage size")
        << QByteArray(R"({"version": "1.0", "appimage": {"url": "https://example.com/a.AppImage", "size": 0, "sha256": "abcd"}})");
    QTest::newRow("missing sha256")
        << QByteArray(R"({"version": "1.0", "appimage": {"url": "https://example.com/a.AppImage", "size": 10}})");
    QTest::newRow("non-hex sha256")
        << QByteArray(R"({"version": "1.0", "appimage": {"url": "https://example.com/a.AppImage", "size": 10, "sha256": "zzzz"}})");
}

void KonosTests::updateManifestRejectsBadData()
{
    QFETCH(QByteArray, json);

    UpdateManifest m;
    QVERIFY(!parseUpdateManifest(json, m));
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

QTEST_GUILESS_MAIN(KonosTests)

#include "tst_konos.moc"
