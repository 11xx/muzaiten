#include "NativeSignalSpy.h"
#include "scrobble/ListenTracker.h"

#include <QSignalSpy>
#include <QTest>

#include <limits>

using namespace Qt::StringLiterals;

namespace {

Track makeTrack(const QString &path, qint64 durationMs, const QString &occ = {})
{
    Track t;
    t.path = path.toStdString();
    t.title = "Track " + path.toStdString();
    t.artistName = "Artist";
    t.albumTitle = "Album";
    t.durationMs = durationMs;
    t.queueOccurrenceId = occ.toStdString();
    return t;
}

} // namespace

class ListenTrackerTest final : public QObject {
    Q_OBJECT

private slots:
    void defaultRuleAndBoundaryMath()
    {
        ListenTracker tracker;
        QCOMPARE(tracker.policy(), (ListenTracker::Policy{50, 240}));
        QCOMPARE(tracker.activePolicy(), (ListenTracker::Policy{50, 240}));

        // Default rule: min(50%, 240s), unknown duration falls back to seconds.
        const ListenTracker::Policy def{};
        QCOMPARE(ListenTracker::requiredListenMs(240'000, def), qint64{120'000});
        QCOMPARE(ListenTracker::requiredListenMs(600'000, def), qint64{240'000});
        QCOMPARE(ListenTracker::requiredListenMs(0, def), qint64{240'000});
        QCOMPARE(ListenTracker::requiredListenMs(-5'000, def), qint64{240'000});
        // Odd millisecond durations match integer durationMs / 2 exactly.
        QCOMPARE(ListenTracker::requiredListenMs(200'001, def), qint64{100'000});
        QCOMPARE(ListenTracker::requiredListenMs(200'003, def), qint64{100'001});

        // Custom boundary policies and overflow safety.
        QCOMPARE(ListenTracker::requiredListenMs(100'000, {1, 3600}), qint64{1'000});
        QCOMPARE(ListenTracker::requiredListenMs(100'000, {100, 1}), qint64{1'000});
        QCOMPARE(ListenTracker::requiredListenMs(100'000, {100, 3600}), qint64{100'000});
        QCOMPARE(ListenTracker::requiredListenMs(0, {25, 17}), qint64{17'000});
        QCOMPARE(ListenTracker::requiredListenMs(std::numeric_limits<qint64>::max(), {100, 3600}),
                 qint64{3'600'000});
    }

    void invalidPolicyAndJsonRejected()
    {
        ListenTracker tracker;
        QVERIFY(tracker.setThreshold(75, 120));
        QCOMPARE(tracker.policy(), (ListenTracker::Policy{75, 120}));

        // Out-of-range values are rejected without mutating policy.
        QVERIFY(!tracker.setThreshold(0, 120));
        QVERIFY(!tracker.setThreshold(-10, 120));
        QVERIFY(!tracker.setThreshold(101, 120));
        QVERIFY(!tracker.setThreshold(50, 0));
        QVERIFY(!tracker.setThreshold(50, -1));
        QVERIFY(!tracker.setThreshold(50, 3601));
        QCOMPARE(tracker.policy(), (ListenTracker::Policy{75, 120}));

        // Boundaries are accepted.
        QVERIFY(tracker.setThreshold(1, 1));
        QCOMPARE(tracker.policy(), (ListenTracker::Policy{1, 1}));
        QVERIFY(tracker.setThreshold(100, 3600));
        QCOMPARE(tracker.policy(), (ListenTracker::Policy{100, 3600}));

        // JSON serialization round-trips valid pairs.
        const std::string json = ListenTracker::policyToJson({65, 180});
        const auto parsed = ListenTracker::policyFromJson(json);
        QVERIFY(parsed.has_value());
        QCOMPARE(*parsed, (ListenTracker::Policy{65, 180}));

        // Malformed, partial, non-integral, or out-of-range JSON falls back to defaults.
        const QStringList badDocs = {
            u""_s,
            u"not json"_s,
            u"{}"_s,
            uR"({"scrobble_percent":50})"_s,
            uR"({"scrobble_min_secs":240})"_s,
            uR"({"scrobble_percent":50.5,"scrobble_min_secs":240})"_s,
            uR"({"scrobble_percent":50,"scrobble_min_secs":240.25})"_s,
            uR"({"scrobble_percent":"50","scrobble_min_secs":240})"_s,
            uR"({"scrobble_percent":true,"scrobble_min_secs":240})"_s,
            uR"({"scrobble_percent":0,"scrobble_min_secs":240})"_s,
            uR"({"scrobble_percent":101,"scrobble_min_secs":240})"_s,
            uR"({"scrobble_percent":50,"scrobble_min_secs":0})"_s,
            uR"({"scrobble_percent":50,"scrobble_min_secs":3601})"_s,
        };
        for (const QString &doc : badDocs) {
            const std::string docStd = doc.toStdString();
            QVERIFY2(!ListenTracker::policyFromJson(docStd).has_value(), qPrintable(doc));
            QCOMPARE(ListenTracker::loadPolicy(docStd), (ListenTracker::Policy{50, 240}));
        }
    }

    void actualTimingFiresAtConfiguredThreshold()
    {
        ListenTracker tracker;
        muzaiten::test::NativeSignalSpy reached(tracker.listenReached);

        // Seconds-capped threshold: 10s track with 50% / 1s -> 1000ms.
        QVERIFY(tracker.setThreshold(50, 1));
        tracker.trackStarted(makeTrack(u"/music/sec-cap.flac"_s, 10'000, u"occ-1"_s));
        QCOMPARE(tracker.currentRequiredListenMs(), qint64{1'000});
        QTRY_COMPARE_WITH_TIMEOUT(reached.count(), 1, 3000);
        QVERIFY(tracker.isListenReached());

        // Percentage-bound threshold: 10s track with 10% / 30s -> 1000ms.
        reached.clear();
        QVERIFY(tracker.setThreshold(10, 30));
        tracker.trackStarted(makeTrack(u"/music/pct-cap.flac"_s, 10'000, u"occ-2"_s));
        QCOMPARE(tracker.currentRequiredListenMs(), qint64{1'000});
        QTRY_COMPARE_WITH_TIMEOUT(reached.count(), 1, 3000);

        // Unknown duration falls back to seconds: duration 0 with 50% / 1s -> 1000ms.
        reached.clear();
        QVERIFY(tracker.setThreshold(50, 1));
        tracker.trackStarted(makeTrack(u"/music/unknown-dur.flac"_s, 0, u"occ-3"_s));
        QCOMPARE(tracker.currentRequiredListenMs(), qint64{1'000});
        QTRY_COMPARE_WITH_TIMEOUT(reached.count(), 1, 3000);
    }

    void freezePolicyPerPlayAcrossDurationCorrections()
    {
        ListenTracker tracker;
        muzaiten::test::NativeSignalSpy reached(tracker.listenReached);

        // Track starts under default (50%, 240s) with unknown duration.
        tracker.trackStarted(makeTrack(u"/music/track-a.flac"_s, 0, u"occ-a"_s));
        QCOMPARE(tracker.activePolicy(), (ListenTracker::Policy{50, 240}));
        QCOMPARE(tracker.currentRequiredListenMs(), qint64{240'000});

        // Edit policy while track A is playing: must not alter track A.
        QVERIFY(tracker.setThreshold(10, 2));
        QCOMPARE(tracker.policy(), (ListenTracker::Policy{10, 2}));
        QCOMPARE(tracker.activePolicy(), (ListenTracker::Policy{50, 240}));
        QCOMPARE(tracker.currentRequiredListenMs(), qint64{240'000});

        // Late duration correction for track A must use frozen (50%, 240s) -> 60s, not 2s.
        tracker.updateDuration(120'000);
        QCOMPARE(tracker.activePolicy(), (ListenTracker::Policy{50, 240}));
        QCOMPARE(tracker.currentRequiredListenMs(), qint64{60'000});
        QCOMPARE(reached.count(), 0);

        // Next track adopts the new policy (10%, 2s) -> min(12s, 2s) = 2s.
        tracker.trackStarted(makeTrack(u"/music/track-b.flac"_s, 120'000, u"occ-b"_s));
        QCOMPARE(tracker.activePolicy(), (ListenTracker::Policy{10, 2}));
        QCOMPARE(tracker.currentRequiredListenMs(), qint64{2'000});
    }

    void samePlayResumeCannotDuplicateAfterPolicyRaise()
    {
        ListenTracker tracker;
        muzaiten::test::NativeSignalSpy reached(tracker.listenReached);

        // Record listen under a 1s threshold.
        QVERIFY(tracker.setThreshold(10, 1));
        const Track track = makeTrack(u"/music/output-switch.flac"_s, 10'000, u"occ-sw"_s);
        tracker.trackStarted(track);
        QTRY_COMPARE_WITH_TIMEOUT(reached.count(), 1, 3000);
        QVERIFY(tracker.isListenReached());

        // Raise policy so 2s elapsed would be below the new 9s threshold.
        QVERIFY(tracker.setThreshold(90, 240));

        // Same-play resume (e.g. output device switch) preserves reached state and frozen policy.
        tracker.resumeTrack(track, 2'000, true);
        QVERIFY(tracker.isListenReached());
        QCOMPARE(tracker.activePolicy(), (ListenTracker::Policy{10, 1}));
        tracker.checkListenProgress();
        QTest::qWait(1200);
        QCOMPARE(reached.count(), 1);

        // Same-play resume before listen is reached preserves frozen policy across policy change.
        reached.clear();
        QVERIFY(tracker.setThreshold(20, 240));
        const Track track2 = makeTrack(u"/music/output-switch-2.flac"_s, 100'000, u"occ-sw2"_s);
        tracker.trackStarted(track2);
        QVERIFY(tracker.setThreshold(90, 240));
        tracker.resumeTrack(track2, 15'000, true);
        QCOMPARE(tracker.activePolicy(), (ListenTracker::Policy{20, 240}));
        QCOMPARE(tracker.currentRequiredListenMs(), qint64{20'000});
        QVERIFY(!tracker.isListenReached());
    }

    void restoredResumeStatePreventsDuplicateAcrossRestart()
    {
        // Restart with raised policy after prior session already recorded the listen.
        {
            ListenTracker tracker;
            muzaiten::test::NativeSignalSpy reached(tracker.listenReached);
            QVERIFY(tracker.setThreshold(90, 240));
            const Track track = makeTrack(u"/music/restarted.flac"_s, 10'000, u"occ-r1"_s);
            tracker.resumeTrack(track, 2'000, true,
                                ListenTracker::ResumeState{true, ListenTracker::Policy{10, 1}});
            QVERIFY(tracker.isListenReached());
            QCOMPARE(tracker.activePolicy(), (ListenTracker::Policy{10, 1}));
            tracker.checkListenProgress();
            QTest::qWait(1200);
            QCOMPARE(reached.count(), 0);
        }

        // Restart with lowered policy before prior session reached its frozen threshold.
        {
            ListenTracker tracker;
            QVERIFY(tracker.setThreshold(10, 1));
            const Track track = makeTrack(u"/music/restarted-unreached.flac"_s, 100'000, u"occ-r2"_s);
            tracker.resumeTrack(track, 15'000, true,
                                ListenTracker::ResumeState{false, ListenTracker::Policy{50, 240}});
            QVERIFY(!tracker.isListenReached());
            QCOMPARE(tracker.activePolicy(), (ListenTracker::Policy{50, 240}));
            QCOMPARE(tracker.currentRequiredListenMs(), qint64{50'000});
        }
    }

    void pausedPlaybackStopsProgressTimer()
    {
        ListenTracker tracker;
        QVERIFY(!tracker.isProgressTimerActive());

        const Track track = makeTrack(u"/music/pause-timer.flac"_s, 120'000, u"occ-pause"_s);
        tracker.trackStarted(track);
        QVERIFY(tracker.isProgressTimerActive());

        tracker.playbackStateChanged(false);
        QVERIFY(!tracker.isProgressTimerActive());

        tracker.playbackStateChanged(true);
        QVERIFY(tracker.isProgressTimerActive());

        tracker.playbackStateChanged(false);
        QVERIFY(!tracker.isProgressTimerActive());
    }
};

QTEST_GUILESS_MAIN(ListenTrackerTest)
#include "test_listen_tracker.moc"
