#include <QtTest>

#include "subtitleparse.h"
#include "versioncmp.h"

// Unit tests for the parts of Konos that are plain logic: version ordering
// (which decides whether an update is offered) and subtitle parsing (SRT,
// WebVTT and SSA/ASS). Neither needs a window, libVLC or a network.
class KonosTests : public QObject
{
    Q_OBJECT
private slots:
    void versionOrder_data();
    void versionOrder();
    void srtParsesCues();
    void vttParsesCues();
    void assParsesCues();
    void windows1252FallsBack();
    void cuesAreSortedAndInvalidOnesDropped();
    void nonSubtitleDataGivesNothing();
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

void KonosTests::nonSubtitleDataGivesNothing()
{
    QVERIFY(parseSubtitleCues("just some text\nwith no timings\n").isEmpty());
}

QTEST_APPLESS_MAIN(KonosTests)

#include "tst_konos.moc"
