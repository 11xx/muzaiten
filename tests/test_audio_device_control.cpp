#include "AudioDeviceFixtures.h"
#include "NativeSignalSpy.h"
#include "native/Json.h"

#include <QElapsedTimer>
#include <QFile>
#include <QProcess>
#include <QRegularExpression>
#include <QFileSystemWatcher>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest/QtTest>

#define private public
#include "playback/DirectDeviceResolver.h"
#undef private

using Status = AudioDeviceControl::DirectTarget::Status;

class AudioDeviceControlTest final : public QObject {
    Q_OBJECT

private slots:
    // Card A is gone and card B now has A's old number: A's identity must
    // resolve to nothing, never to B.
    void absentIdentityNeverResolvesToTheReusedNumber()
    {
        FakeAudioGraph graph;
        graph.cards = {{41, 2, QStringLiteral("alsa_card.b"), QStringLiteral("Card B")}};
        const auto target = AudioDeviceControl::resolveDirect("alsa_card.a", "hw:2");
        QCOMPARE(target.status, Status::Unavailable);
        QVERIFY(!AudioDeviceControl::findSelected("alsa_card.a", "hw:2"));
        QVERIFY(AudioDeviceControl::findByHwPath("hw:2").has_value());
    }

    void identityFollowsTheCardToItsNewNumber()
    {
        FakeAudioGraph graph;
        graph.cards = {{41, 2, QStringLiteral("alsa_card.b"), QStringLiteral("Card B")},
                       {42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A")}};
        const auto target = AudioDeviceControl::resolveDirect("alsa_card.a", "hw:2");
        QCOMPARE(target.status, Status::Resolved);
        QCOMPARE(QString::fromStdString(target.hwPath), QStringLiteral("hw:3"));
        QCOMPARE(QString::fromStdString(target.description), QStringLiteral("Card A"));
        QCOMPARE(AudioDeviceControl::findSelected("alsa_card.a", "hw:2")->pwId, 42);
    }

    // An entry without a stable id (typed by hand, or saved before ids were
    // recorded) opens its device string as given.
    void manualEntryKeepsItsDeviceString()
    {
        FakeAudioGraph graph;
        const auto target = AudioDeviceControl::resolveDirect("", "hw:CARD=Example,DEV=0");
        QCOMPARE(target.status, Status::Manual);
        QCOMPARE(QString::fromStdString(target.hwPath), QStringLiteral("hw:CARD=Example,DEV=0"));
        QCOMPARE(AudioDeviceControl::resolveDirect("", "").status, Status::Unavailable);
        QCOMPARE(graph.dumps, 0);
    }

    // One snapshot answers several questions, and a read that has not
    // answered never holds up its caller.
    void snapshotReadsAnswerLater()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A")}};
        graph.readDelayMs = 100;
        muzaiten::native::AliveGuard context;
        std::optional<AudioDeviceControl::Snapshot> answer;
        AudioDeviceControl::readSnapshot(context.token(), [&answer](const AudioDeviceControl::Snapshot &graph) {
            answer = graph;
        });
        QVERIFY(!answer);
        QTRY_VERIFY(answer.has_value());
        QCOMPARE(graph.dumps, 1);
        const auto card = AudioDeviceControl::findSelected(*answer, "alsa_card.a", "");
        QVERIFY(card.has_value());
        QCOMPARE(QString::fromStdString(card->hwPath), QStringLiteral("hw:3"));
        QCOMPARE(AudioDeviceControl::sinkNodeId(*answer, "hw:3"), 1042);
        QVERIFY(AudioDeviceControl::sinkNodeReady(*answer, "hw:3"));
        QCOMPARE(graph.dumps, 1);

        // No answer reaches a caller that is gone.
        auto gone = std::make_unique<muzaiten::native::AliveGuard>();
        bool answered = false;
        AudioDeviceControl::readSnapshot(gone->token(), [&answered](const AudioDeviceControl::Snapshot &) { answered = true; });
        gone.reset();
        QTest::qWait(250);
        QVERIFY(!answered);
    }

    // The installed reader runs pw-dump without waiting for it, and a pw-dump
    // that hangs answers with an empty graph once its time is up.
    void systemReadDoesNotWaitForPwDump()
    {
        QTest::failOnWarning(QRegularExpression(QStringLiteral("Destroyed while process")));
        QTemporaryDir bin;
        QVERIFY(bin.isValid());
        const auto writeTool = [&bin](const QByteArray &script) {
            QFile tool(bin.filePath(QStringLiteral("pw-dump")));
            QVERIFY(tool.open(QIODevice::WriteOnly | QIODevice::Truncate));
            tool.write(script);
            tool.close();
            tool.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        };
        const QByteArray path = qgetenv("PATH");
        qputenv("PATH", QFile::encodeName(bin.path()) + ':' + path);
        const auto restorePath = qScopeGuard([&path]() { qputenv("PATH", path); });

        FakeAudioGraph fixture;
        fixture.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A")}};
        const QByteArray graphJson = QJsonDocument(fixture.snapshot()).toJson(QJsonDocument::Compact);
        QVERIFY(fixture.replaced().dumpAsync);

        writeTool("#!/bin/sh\nsleep 0.3\ncat <<'JSON'\n" + graphJson + "\nJSON\n");
        muzaiten::native::AliveGuard context;
        std::optional<AudioDeviceControl::Snapshot> answer;
        QElapsedTimer clock;
        clock.start();
        fixture.replaced().dumpAsync(context.token(), [&answer](std::optional<std::string> out) {
            const auto parsed = out ? muzaiten::native::parseJson(*out)
                                    : std::expected<muzaiten::native::Json, std::string>(std::unexpected("empty"));
            answer = AudioDeviceControl::Snapshot{(parsed && parsed->is_array()) ? *parsed : muzaiten::native::Json::array()};
        });
        QVERIFY(clock.elapsed() < 200);
        QVERIFY(!answer);
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 5000);
        QVERIFY(AudioDeviceControl::findSelected(*answer, "alsa_card.a", "").has_value());

        writeTool("#!/bin/sh\nexec sleep 30\n");
        answer.reset();
        clock.restart();
        fixture.replaced().dumpAsync(context.token(), [&answer](std::optional<std::string> out) {
            const auto parsed = out ? muzaiten::native::parseJson(*out)
                                    : std::expected<muzaiten::native::Json, std::string>(std::unexpected("empty"));
            answer = AudioDeviceControl::Snapshot{(parsed && parsed->is_array()) ? *parsed : muzaiten::native::Json::array()};
        });
        QVERIFY(clock.elapsed() < 200);
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 6000);
        QVERIFY(answer->empty());

        // A caller that goes away mid-read is not held up by the process and
        // gets no answer; the process is killed and released after it exits.
        writeTool("#!/bin/sh\nsleep 1\necho '[]'\n");
        bool answered = false;
        auto leaving = std::make_unique<muzaiten::native::AliveGuard>();
        fixture.replaced().dumpAsync(leaving->token(), [&answered](std::optional<std::string>) { answered = true; });
        clock.restart();
        leaving.reset();
        QVERIFY(clock.elapsed() < 200);
        QTest::qWait(1500);
        QVERIFY(!answered);

        // A timed-out read whose answer ends its caller: the caller's
        // destruction does not wait for the killed process either.
        writeTool("#!/bin/sh\nexec sleep 30\n");
        auto ending = std::make_unique<muzaiten::native::AliveGuard>();
        qint64 deleteMs = -1;
        fixture.replaced().dumpAsync(ending->token(), [&ending, &deleteMs](std::optional<std::string>) {
            QElapsedTimer deleting;
            deleting.start();
            ending.reset();
            deleteMs = deleting.elapsed();
        });
        QTRY_VERIFY_WITH_TIMEOUT(ending == nullptr, 6000);
        QVERIFY(deleteMs >= 0 && deleteMs < 200);
        QTest::qWait(500);
    }

    void takeoverAndReleaseSwitchOnlyTheGivenCard()
    {
        FakeAudioGraph graph;
        graph.cards = {{41, 2, QStringLiteral("alsa_card.b"), QStringLiteral("Card B")}};
        const auto card = AudioDeviceControl::findSelected("alsa_card.b", "");
        QVERIFY(card.has_value());
        QVERIFY(AudioDeviceControl::takeOver(*card));
        QVERIFY(AudioDeviceControl::release(*card));
        const QVector<QPair<int, int>> expected{{41, 0}, {41, 1}};
        QCOMPARE(graph.profileSwitches, expected);
    }

    // A found card is reused until a sound card appears or goes away; an
    // absent one is looked for again at every use.
    void resolverReusesOnlyFoundCards()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A")}};
        DirectDeviceResolver resolver;
        QCOMPARE(QString::fromStdString(resolver.resolve("alsa_card.a", "").hwPath), QStringLiteral("hw:3"));
        const int afterFirst = graph.dumps;
        resolver.resolve("alsa_card.a", "");
        QCOMPARE(graph.dumps, resolver.m_watching ? afterFirst : afterFirst + 1);

        graph.cards.clear();
        resolver.invalidate();
        QCOMPARE(resolver.resolve("alsa_card.a", "hw:3").status, Status::Unavailable);
        const int afterAbsent = graph.dumps;
        resolver.resolve("alsa_card.a", "hw:3");
        QCOMPARE(graph.dumps, afterAbsent + 1);

        // A device-node change forgets the reused answer at once and
        // announces the change once PipeWire had time to catch up.
        graph.cards = {{42, 5, QStringLiteral("alsa_card.a"), QStringLiteral("Card A")}};
        muzaiten::test::NativeSignalSpy changed(resolver.cardsChanged);
        resolver.handleDeviceNodesChanged();
        QCOMPARE(QString::fromStdString(resolver.resolve("alsa_card.a", "").hwPath), QStringLiteral("hw:5"));
        QTRY_COMPARE_WITH_TIMEOUT(changed.count(), 1, 3000);
    }

    // A card may register after the device-node event; an absent answer is not
    // reused, so the next use finds it.
    void resolverLooksAgainForACardRegisteredAfterAMiss()
    {
        FakeAudioGraph graph;
        DirectDeviceResolver resolver;
        QCOMPARE(resolver.resolve("alsa_card.a", "hw:3").status, Status::Unavailable);
        graph.cards = {{42, 7, QStringLiteral("alsa_card.a"), QStringLiteral("Card A")}};
        QCOMPARE(QString::fromStdString(resolver.resolve("alsa_card.a", "hw:3").hwPath), QStringLiteral("hw:7"));
        QVERIFY(graph.profileSwitches.isEmpty());
    }

    void readSnapshotSupportsNullContext()
    {
        FakeAudioGraph graph;
        graph.cards = {{42, 3, QStringLiteral("alsa_card.a"), QStringLiteral("Card A")}};
        graph.readDelayMs = 20;
        std::optional<AudioDeviceControl::Snapshot> answer;
        AudioDeviceControl::readSnapshot({}, [&answer](const AudioDeviceControl::Snapshot &snap) {
            answer = snap;
        });
        QTRY_VERIFY_WITH_TIMEOUT(answer.has_value(), 2000);
        QVERIFY(AudioDeviceControl::findSelected(*answer, "alsa_card.a", "").has_value());

        // Cached snapshot path with null context must also deliver.
        std::optional<AudioDeviceControl::Snapshot> cachedAnswer;
        AudioDeviceControl::readSnapshot({}, [&cachedAnswer](const AudioDeviceControl::Snapshot &snap) {
            cachedAnswer = snap;
        });
        QTRY_VERIFY_WITH_TIMEOUT(cachedAnswer.has_value(), 2000);
        QVERIFY(AudioDeviceControl::findSelected(*cachedAnswer, "alsa_card.a", "").has_value());
    }

    void takeOverAndReleaseUseLiveProfileIndicesAndRejectMissingOffProfile()
    {
        QVector<QPair<int, int>> switches;
        bool includeOff = true;
        int liveOffIdx = 7;
        int liveAudioIdx = 9;
        const auto prev = AudioDeviceControl::setTooling({
            [] { return true; },
            [&]() -> std::optional<std::string> {
                QJsonArray profiles;
                if (includeOff) {
                    profiles.append(QJsonObject{{QStringLiteral("index"), liveOffIdx},
                                                {QStringLiteral("name"), QStringLiteral("off")},
                                                {QStringLiteral("available"), QStringLiteral("yes")},
                                                {QStringLiteral("priority"), 0}});
                }
                profiles.append(QJsonObject{{QStringLiteral("index"), liveAudioIdx},
                                            {QStringLiteral("name"), QStringLiteral("output:analog-stereo")},
                                            {QStringLiteral("available"), QStringLiteral("yes")},
                                            {QStringLiteral("priority"), 100}});
                const QJsonObject props{
                    {QStringLiteral("device.api"), QStringLiteral("alsa")},
                    {QStringLiteral("api.alsa.path"), QStringLiteral("hw:4")},
                    {QStringLiteral("api.alsa.card"), QStringLiteral("4")},
                    {QStringLiteral("device.name"), QStringLiteral("alsa_card.live")},
                    {QStringLiteral("device.description"), QStringLiteral("Live DAC")},
                };
                const QJsonObject params{
                    {QStringLiteral("Profile"),
                     QJsonArray{QJsonObject{{QStringLiteral("index"), liveAudioIdx},
                                            {QStringLiteral("name"), QStringLiteral("output:analog-stereo")}}}},
                    {QStringLiteral("EnumProfile"), profiles},
                };
                const QJsonArray arr{QJsonObject{
                    {QStringLiteral("id"), 55},
                    {QStringLiteral("type"), QStringLiteral("PipeWire:Interface:Device")},
                    {QStringLiteral("info"), QJsonObject{{QStringLiteral("props"), props}, {QStringLiteral("params"), params}}},
                }};
                return QJsonDocument(arr).toJson(QJsonDocument::Compact).toStdString();
            },
            [&](int pwId, int profileIndex, std::string *) {
                switches.append({pwId, profileIndex});
                return true;
            },
            {},
        });
        const auto restore = qScopeGuard([&prev] { AudioDeviceControl::setTooling(prev); });

        // Caller holds stale profile indices (0 and 1); takeOver and release must use live indices (7 and 9).
        AudioDeviceControl::DeviceState stale;
        stale.pwId = 55;
        stale.cardIndex = 4;
        stale.hwPath = "hw:4";
        stale.stableId = "alsa_card.live";
        stale.description = "Live DAC";
        stale.offProfileIndex = 0;
        stale.bestAudioProfileIndex = 1;

        std::string err;
        QVERIFY(AudioDeviceControl::takeOver(stale, &err));
        QVERIFY(AudioDeviceControl::release(stale, -1, &err));
        const QVector<QPair<int, int>> expected{{55, 7}, {55, 9}};
        QCOMPARE(switches, expected);

        // When the live device has no "off" profile, takeOver must fail instead of falling back to profile 0.
        includeOff = false;
        switches.clear();
        QVERIFY(!AudioDeviceControl::takeOver(stale, &err));
        QVERIFY(!err.empty());
        QVERIFY(switches.isEmpty());
    }
};

QTEST_GUILESS_MAIN(AudioDeviceControlTest)

#include "test_audio_device_control.moc"
