#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "scrobble/ListenTracker.h"

#include <chrono>
#include <cstdint>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

Track makeTrack(const std::string &path, std::int64_t durationMs, const std::string &occ = {})
{
    Track t;
    t.path = path;
    t.title = "Track " + path;
    t.artistName = "Artist";
    t.albumTitle = "Album";
    t.durationMs = durationMs;
    t.queueOccurrenceId = occ;
    return t;
}

} // namespace

class ListenTrackerTest final {
public:
    NT_SUITE(ListenTrackerTest)
        NT_CASE(defaultRuleAndBoundaryMath)
        NT_CASE(invalidPolicyAndJsonRejected)
        NT_CASE(actualTimingFiresAtConfiguredThreshold)
        NT_CASE(freezePolicyPerPlayAcrossDurationCorrections)
        NT_CASE(samePlayResumeCannotDuplicateAfterPolicyRaise)
        NT_CASE(restoredResumeStatePreventsDuplicateAcrossRestart)
        NT_CASE(restoredPositionPastTheThresholdStillRecords)
        NT_CASE(samePlayResumeKeepsTheTimeHeard)
        NT_CASE(pausedPlaybackStopsProgressTimer)
        NT_CASE(aSongLeftRightAfterTheThresholdCounts)
        NT_CASE(aPauseRightAfterTheThresholdCounts)
    NT_END_SUITE()

    void defaultRuleAndBoundaryMath()
    {
        ListenTracker tracker;
        NT_COMPARE(tracker.policy(), (ListenTracker::Policy{50, 240}));
        NT_COMPARE(tracker.activePolicy(), (ListenTracker::Policy{50, 240}));

        // Default rule: min(50%, 240s), unknown duration falls back to seconds.
        const ListenTracker::Policy def{};
        NT_COMPARE(ListenTracker::requiredListenMs(240'000, def), std::int64_t{120'000});
        NT_COMPARE(ListenTracker::requiredListenMs(600'000, def), std::int64_t{240'000});
        NT_COMPARE(ListenTracker::requiredListenMs(0, def), std::int64_t{240'000});
        NT_COMPARE(ListenTracker::requiredListenMs(-5'000, def), std::int64_t{240'000});
        // Odd millisecond durations match integer durationMs / 2 exactly.
        NT_COMPARE(ListenTracker::requiredListenMs(200'001, def), std::int64_t{100'000});
        NT_COMPARE(ListenTracker::requiredListenMs(200'003, def), std::int64_t{100'001});

        // Custom boundary policies and overflow safety.
        NT_COMPARE(ListenTracker::requiredListenMs(100'000, {1, 3600}), std::int64_t{1'000});
        NT_COMPARE(ListenTracker::requiredListenMs(100'000, {100, 1}), std::int64_t{1'000});
        NT_COMPARE(ListenTracker::requiredListenMs(100'000, {100, 3600}), std::int64_t{100'000});
        NT_COMPARE(ListenTracker::requiredListenMs(0, {25, 17}), std::int64_t{17'000});
        NT_COMPARE(ListenTracker::requiredListenMs(std::numeric_limits<std::int64_t>::max(), {100, 3600}),
            std::int64_t{3'600'000});
    }

    void invalidPolicyAndJsonRejected()
    {
        ListenTracker tracker;
        NT_VERIFY(tracker.setThreshold(75, 120));
        NT_COMPARE(tracker.policy(), (ListenTracker::Policy{75, 120}));

        // Out-of-range values are rejected without mutating policy.
        NT_VERIFY(!tracker.setThreshold(0, 120));
        NT_VERIFY(!tracker.setThreshold(-10, 120));
        NT_VERIFY(!tracker.setThreshold(101, 120));
        NT_VERIFY(!tracker.setThreshold(50, 0));
        NT_VERIFY(!tracker.setThreshold(50, -1));
        NT_VERIFY(!tracker.setThreshold(50, 3601));
        NT_COMPARE(tracker.policy(), (ListenTracker::Policy{75, 120}));

        // Boundaries are accepted.
        NT_VERIFY(tracker.setThreshold(1, 1));
        NT_COMPARE(tracker.policy(), (ListenTracker::Policy{1, 1}));
        NT_VERIFY(tracker.setThreshold(100, 3600));
        NT_COMPARE(tracker.policy(), (ListenTracker::Policy{100, 3600}));

        // JSON serialization round-trips valid pairs.
        const std::string json = ListenTracker::policyToJson({65, 180});
        const auto parsed = ListenTracker::policyFromJson(json);
        NT_VERIFY(parsed.has_value());
        NT_COMPARE(*parsed, (ListenTracker::Policy{65, 180}));

        // Malformed, partial, non-integral, or out-of-range JSON falls back to defaults.
        const std::vector<std::string> badDocs = {
            "",
            "not json",
            "{}",
            R"({"scrobble_percent":50})",
            R"({"scrobble_min_secs":240})",
            R"({"scrobble_percent":50.5,"scrobble_min_secs":240})",
            R"({"scrobble_percent":50,"scrobble_min_secs":240.25})",
            R"({"scrobble_percent":"50","scrobble_min_secs":240})",
            R"({"scrobble_percent":true,"scrobble_min_secs":240})",
            R"({"scrobble_percent":0,"scrobble_min_secs":240})",
            R"({"scrobble_percent":101,"scrobble_min_secs":240})",
            R"({"scrobble_percent":50,"scrobble_min_secs":0})",
            R"({"scrobble_percent":50,"scrobble_min_secs":3601})",
        };
        for (const std::string &doc : badDocs) {
            NT_VERIFY2(!ListenTracker::policyFromJson(doc).has_value(), doc);
            NT_COMPARE(ListenTracker::loadPolicy(doc), (ListenTracker::Policy{50, 240}));
        }
    }

    void actualTimingFiresAtConfiguredThreshold()
    {
        ListenTracker tracker;
        nt::SignalSpy reached(tracker.listenReached);

        // Seconds-capped threshold: 10s track with 50% / 1s -> 1000ms.
        NT_VERIFY(tracker.setThreshold(50, 1));
        tracker.trackStarted(makeTrack("/music/sec-cap.flac", 10'000, "occ-1"));
        NT_COMPARE(tracker.currentRequiredListenMs(), std::int64_t{1'000});
        NT_TRY_COMPARE_WITH_TIMEOUT(reached.count(), std::size_t{1}, 3000);
        NT_VERIFY(tracker.isListenReached());

        // Percentage-bound threshold: 10s track with 10% / 30s -> 1000ms.
        reached.clear();
        NT_VERIFY(tracker.setThreshold(10, 30));
        tracker.trackStarted(makeTrack("/music/pct-cap.flac", 10'000, "occ-2"));
        NT_COMPARE(tracker.currentRequiredListenMs(), std::int64_t{1'000});
        NT_TRY_COMPARE_WITH_TIMEOUT(reached.count(), std::size_t{1}, 3000);

        // Unknown duration falls back to seconds: duration 0 with 50% / 1s -> 1000ms.
        reached.clear();
        NT_VERIFY(tracker.setThreshold(50, 1));
        tracker.trackStarted(makeTrack("/music/unknown-dur.flac", 0, "occ-3"));
        NT_COMPARE(tracker.currentRequiredListenMs(), std::int64_t{1'000});
        NT_TRY_COMPARE_WITH_TIMEOUT(reached.count(), std::size_t{1}, 3000);
    }

    void freezePolicyPerPlayAcrossDurationCorrections()
    {
        ListenTracker tracker;
        nt::SignalSpy reached(tracker.listenReached);

        // Track starts under default (50%, 240s) with unknown duration.
        tracker.trackStarted(makeTrack("/music/track-a.flac", 0, "occ-a"));
        NT_COMPARE(tracker.activePolicy(), (ListenTracker::Policy{50, 240}));
        NT_COMPARE(tracker.currentRequiredListenMs(), std::int64_t{240'000});

        // Edit policy while track A is playing: must not alter track A.
        NT_VERIFY(tracker.setThreshold(10, 2));
        NT_COMPARE(tracker.policy(), (ListenTracker::Policy{10, 2}));
        NT_COMPARE(tracker.activePolicy(), (ListenTracker::Policy{50, 240}));
        NT_COMPARE(tracker.currentRequiredListenMs(), std::int64_t{240'000});

        // Late duration correction for track A must use frozen (50%, 240s) -> 60s, not 2s.
        tracker.updateDuration(120'000);
        NT_COMPARE(tracker.activePolicy(), (ListenTracker::Policy{50, 240}));
        NT_COMPARE(tracker.currentRequiredListenMs(), std::int64_t{60'000});
        NT_COMPARE(reached.count(), std::size_t{0});

        // Next track adopts the new policy (10%, 2s) -> min(12s, 2s) = 2s.
        tracker.trackStarted(makeTrack("/music/track-b.flac", 120'000, "occ-b"));
        NT_COMPARE(tracker.activePolicy(), (ListenTracker::Policy{10, 2}));
        NT_COMPARE(tracker.currentRequiredListenMs(), std::int64_t{2'000});
    }

    void samePlayResumeCannotDuplicateAfterPolicyRaise()
    {
        ListenTracker tracker;
        nt::SignalSpy reached(tracker.listenReached);

        // Record listen under a 1s threshold.
        NT_VERIFY(tracker.setThreshold(10, 1));
        const Track track = makeTrack("/music/output-switch.flac", 10'000, "occ-sw");
        tracker.trackStarted(track);
        NT_TRY_COMPARE_WITH_TIMEOUT(reached.count(), std::size_t{1}, 3000);
        NT_VERIFY(tracker.isListenReached());

        // Raise policy so 2s elapsed would be below the new 9s threshold.
        NT_VERIFY(tracker.setThreshold(90, 240));

        // Same-play resume (e.g. output device switch) preserves reached state and frozen policy.
        tracker.resumeTrack(track, 2'000, true);
        NT_VERIFY(tracker.isListenReached());
        NT_COMPARE(tracker.activePolicy(), (ListenTracker::Policy{10, 1}));
        tracker.checkListenProgress();
        NT_WAIT(1200);
        NT_COMPARE(reached.count(), std::size_t{1});

        // Same-play resume before listen is reached preserves frozen policy across policy change.
        reached.clear();
        NT_VERIFY(tracker.setThreshold(20, 240));
        const Track track2 = makeTrack("/music/output-switch-2.flac", 100'000, "occ-sw2");
        tracker.trackStarted(track2);
        NT_VERIFY(tracker.setThreshold(90, 240));
        tracker.resumeTrack(track2, 15'000, true);
        NT_COMPARE(tracker.activePolicy(), (ListenTracker::Policy{20, 240}));
        NT_COMPARE(tracker.currentRequiredListenMs(), std::int64_t{20'000});
        NT_VERIFY(!tracker.isListenReached());
    }

    void restoredResumeStatePreventsDuplicateAcrossRestart()
    {
        // Restart with raised policy after prior session already recorded the listen.
        {
            ListenTracker tracker;
            nt::SignalSpy reached(tracker.listenReached);
            NT_VERIFY(tracker.setThreshold(90, 240));
            const Track track = makeTrack("/music/restarted.flac", 10'000, "occ-r1");
            tracker.resumeTrack(track, 2'000, true,
                ListenTracker::ResumeState{true, ListenTracker::Policy{10, 1}});
            NT_VERIFY(tracker.isListenReached());
            NT_COMPARE(tracker.activePolicy(), (ListenTracker::Policy{10, 1}));
            tracker.checkListenProgress();
            NT_WAIT(1200);
            NT_COMPARE(reached.count(), std::size_t{0});
        }

        // Restart with lowered policy before prior session reached its frozen threshold.
        {
            ListenTracker tracker;
            NT_VERIFY(tracker.setThreshold(10, 1));
            const Track track = makeTrack("/music/restarted-unreached.flac", 100'000, "occ-r2");
            tracker.resumeTrack(track, 15'000, true,
                ListenTracker::ResumeState{false, ListenTracker::Policy{50, 240}});
            NT_VERIFY(!tracker.isListenReached());
            NT_COMPARE(tracker.activePolicy(), (ListenTracker::Policy{50, 240}));
            NT_COMPARE(tracker.currentRequiredListenMs(), std::int64_t{50'000});
        }
    }

    void restoredPositionPastTheThresholdStillRecords()
    {
        const Track track = makeTrack("/music/jumped.flac", 1'200'000, "occ-j");
        {
            ListenTracker tracker;
            nt::SignalSpy reached(tracker.listenReached);
            // The saved state says that nothing was recorded, although the
            // listener had jumped far past the threshold.
            tracker.resumeTrack(track, 600'000, true,
                ListenTracker::ResumeState{false, ListenTracker::Policy{50, 1}});
            NT_VERIFY(!tracker.isListenReached());
            NT_COMPARE(reached.count(), std::size_t{0});
            NT_TRY_COMPARE_WITH_TIMEOUT(reached.count(), std::size_t{1}, 3000);
        }
        {
            // A saved time heard counts, wherever in the song it was heard.
            ListenTracker tracker;
            nt::SignalSpy reached(tracker.listenReached);
            tracker.resumeTrack(track, 600'000, false,
                ListenTracker::ResumeState{false, ListenTracker::Policy{50, 60}, 5'000});
            NT_COMPARE(tracker.heardMs(), std::int64_t{5'000});
            // A song that was heard long enough and not recorded still is.
            tracker.resumeTrack(makeTrack("/music/due.flac", 1'200'000, "occ-due"), 0, true,
                ListenTracker::ResumeState{false, ListenTracker::Policy{50, 60}, 60'000});
            NT_TRY_COMPARE(reached.count(), std::size_t{1});
        }
        {
            // Without a saved state the position still counts as recorded.
            ListenTracker tracker;
            NT_VERIFY(tracker.setThreshold(50, 1));
            tracker.resumeTrack(track, 600'000, true);
            NT_VERIFY(tracker.isListenReached());
        }
    }

    void samePlayResumeKeepsTheTimeHeard()
    {
        ListenTracker tracker;
        nt::SignalSpy reached(tracker.listenReached);
        NT_VERIFY(tracker.setThreshold(50, 2));
        const Track track = makeTrack("/music/jumped-output.flac", 1'200'000, "occ-jo");
        tracker.trackStarted(track);
        NT_WAIT(300);

        // An output switch after a jump: the position is far past the threshold,
        // the time heard is not.
        tracker.resumeTrack(track, 600'000, true);
        NT_VERIFY(!tracker.isListenReached());
        tracker.checkListenProgress();
        NT_COMPARE(reached.count(), std::size_t{0});
        NT_TRY_COMPARE_WITH_TIMEOUT(reached.count(), std::size_t{1}, 4000);
    }

    void pausedPlaybackStopsProgressTimer()
    {
        ListenTracker tracker;
        NT_VERIFY(!tracker.isProgressTimerActive());

        const Track track = makeTrack("/music/pause-timer.flac", 120'000, "occ-pause");
        tracker.trackStarted(track);
        NT_VERIFY(tracker.isProgressTimerActive());

        tracker.playbackStateChanged(false);
        NT_VERIFY(!tracker.isProgressTimerActive());

        tracker.playbackStateChanged(true);
        NT_VERIFY(tracker.isProgressTimerActive());

        tracker.playbackStateChanged(false);
        NT_VERIFY(!tracker.isProgressTimerActive());
    }

    void aSongLeftRightAfterTheThresholdCounts()
    {
        ListenTracker tracker;
        nt::SignalSpy reached(tracker.listenReached);
        NT_VERIFY(tracker.setThreshold(50, 3600));
        tracker.trackStarted(makeTrack("/music/left.flac", 2'200, "occ-l1"));
        NT_COMPARE(tracker.currentRequiredListenMs(), std::int64_t{1'100});
        NT_WAIT(1'500);
        tracker.trackStarted(makeTrack("/music/after.flac", 600'000, "occ-l2"));
        NT_COMPARE(reached.count(), std::size_t{1});
        NT_COMPARE(reached.arg<0>(0).path, std::string("/music/left.flac"));
    }

    // The loop is busy until the pause, so that no timer has run.
    void aPauseRightAfterTheThresholdCounts()
    {
        ListenTracker tracker;
        nt::SignalSpy reached(tracker.listenReached);
        NT_VERIFY(tracker.setThreshold(50, 3600));
        tracker.trackStarted(makeTrack("/music/paused.flac", 200, "occ-p1"));
        std::this_thread::sleep_for(std::chrono::milliseconds(130));
        tracker.playbackStateChanged(false);
        NT_COMPARE(reached.count(), std::size_t{1});
        NT_VERIFY(tracker.isListenReached());

        tracker.playbackStateChanged(true);
        NT_WAIT(200);
        NT_COMPARE(reached.count(), std::size_t{1});
    }
};

NT_MAIN(ListenTrackerTest)
