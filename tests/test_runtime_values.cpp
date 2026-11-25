#include "core/MediaRef.h"
#include "player/PlaybackSessionTracker.h"

#include <QJsonObject>
#include <QSignalSpy>
#include <QtTest>

class RuntimeValuesTest final : public QObject {
    Q_OBJECT
private slots:
    void mediaIdentityPreservesOpaqueItem();
    void malformedMediaIdentityIsRefused();
    void seekingNeverCountsAsRenderedProgress();
    void realPlaybackAccumulatesRenderedProgress();
    void gaplessPairsNaturalEndWithNextSession();
    void pausedPrerollIsNotAStartedPlay();
};

void RuntimeValuesTest::mediaIdentityPreservesOpaqueItem()
{
    const MediaRef original{QStringLiteral("example.provider"), QString::fromUtf8("disc/夜 ?#%")};
    const auto uri = original.toUri();
    QVERIFY(uri.startsWith(QStringLiteral("muzaiten-ext:example.provider/")));
    const auto parsed = MediaRef::fromUri(uri);
    QVERIFY(parsed);
    QCOMPARE(parsed->extensionId, original.extensionId);
    QCOMPARE(parsed->item, original.item);
    QCOMPARE(parsed->toUri(), uri);
}

void RuntimeValuesTest::malformedMediaIdentityIsRefused()
{
    // Reject noncanonical escapes rather than assigning another opaque item.
    QVERIFY(!MediaRef::fromUri(QStringLiteral("muzaiten-ext:example.provider/%QQ")));
    QVERIFY(!MediaRef::fromUri(QStringLiteral("muzaiten-ext:example.provider/")));
    QVERIFY(!MediaRef::fromUri(QStringLiteral("muzaiten-ext:EXAMPLE/item")));
    QVERIFY(!MediaRef::fromUri(QStringLiteral("https://example.invalid/item")));
}

void RuntimeValuesTest::seekingNeverCountsAsRenderedProgress()
{
    PlaybackSessionTracker tracker;
    QSignalSpy events(&tracker, &PlaybackSessionTracker::eventReady);
    Track track;
    track.path = MediaRef{QStringLiteral("example.provider"), QStringLiteral("track")}.toUri();
    tracker.stage(track, {{QStringLiteral("correlation"), QStringLiteral("one")}}, true);
    tracker.stateChanged(PlaybackBackend::State::Playing);
    tracker.sample(0);
    tracker.sample(10);
    tracker.seek(10, 100000);
    tracker.sample(100000);
    tracker.sample(100010);
    tracker.sample(200000);
    tracker.end(PlaybackSessionEvent::EndReason::Stopped);
    QVERIFY(!events.isEmpty());
    const auto end = qvariant_cast<PlaybackSessionEvent>(events.last().at(0));
    QCOMPARE(end.kind, PlaybackSessionEvent::Kind::Ended);
    QVERIFY(end.audibleMs >= 0);
    QVERIFY2(end.audibleMs <= 100, "Position jumps must not become listening duration");
    QCOMPARE(end.accountingMethod, QStringLiteral("estimated-rendered-progress"));
    const auto count = events.count();
    tracker.end(PlaybackSessionEvent::EndReason::Shutdown);
    QCOMPARE(events.count(), count);
}

void RuntimeValuesTest::realPlaybackAccumulatesRenderedProgress()
{
    PlaybackSessionTracker tracker;
    QSignalSpy events(&tracker, &PlaybackSessionTracker::eventReady);
    Track track;
    track.path = QStringLiteral("playing.flac");
    tracker.stage(track, QJsonObject{}, true);
    tracker.stateChanged(PlaybackBackend::State::Playing);
    tracker.sample(0);
    QTest::qWait(200);
    tracker.sample(200);
    tracker.end(PlaybackSessionEvent::EndReason::Stopped);
    QVERIFY(!events.isEmpty());
    const auto end = qvariant_cast<PlaybackSessionEvent>(events.last().at(0));
    QCOMPARE(end.kind, PlaybackSessionEvent::Kind::Ended);
    QVERIFY2(end.audibleMs >= 150, "elapsed playing time must accumulate as rendered progress");
    QVERIFY(end.audibleMs <= 250);
}

void RuntimeValuesTest::gaplessPairsNaturalEndWithNextSession()
{
    PlaybackSessionTracker tracker;
    QSignalSpy events(&tracker, &PlaybackSessionTracker::eventReady);
    Track first;
    first.path = QStringLiteral("first.flac");
    tracker.stage(first, QJsonObject{}, false);
    tracker.stateChanged(PlaybackBackend::State::Playing);
    tracker.sample(0);
    tracker.sample(10);
    QCOMPARE(events.count(), 1);
    const auto outgoing = qvariant_cast<PlaybackSessionEvent>(events.first().at(0));
    Track second;
    second.path = QStringLiteral("second.flac");
    tracker.gapless(second, QJsonObject{});
    QCOMPARE(events.count(), 3);
    const auto ended = qvariant_cast<PlaybackSessionEvent>(events.at(1).at(0));
    const auto started = qvariant_cast<PlaybackSessionEvent>(events.at(2).at(0));
    QCOMPARE(ended.endReason, PlaybackSessionEvent::EndReason::Natural);
    QCOMPARE(ended.sessionId, outgoing.sessionId);
    QCOMPARE(started.kind, PlaybackSessionEvent::Kind::Started);
    QCOMPARE(started.gaplessFrom, outgoing.sessionId);
    QVERIFY(started.sessionId != outgoing.sessionId);
    QCOMPARE(started.eventSeq, quint32(1));
}

void RuntimeValuesTest::pausedPrerollIsNotAStartedPlay()
{
    PlaybackSessionTracker tracker;
    QSignalSpy events(&tracker, &PlaybackSessionTracker::eventReady);
    Track track;
    track.path = QStringLiteral("paused.flac");
    tracker.stage(track, QJsonObject{}, false);
    tracker.stateChanged(PlaybackBackend::State::Paused);
    tracker.sample(0);
    tracker.end(PlaybackSessionEvent::EndReason::Stopped);
    QCOMPARE(events.count(), 0);
}

QTEST_GUILESS_MAIN(RuntimeValuesTest)
#include "test_runtime_values.moc"
