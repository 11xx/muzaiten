#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "core/MediaRef.h"
#include "core/TimingHistory.h"
#include "native/Json.h"
#include "player/PlaybackSessionTracker.h"

#include <cstdint>
#include <string>
#include <string_view>

class RuntimeValuesTest final {
public:
    NT_SUITE(RuntimeValuesTest)
        NT_CASE(timingKeepsHelperRunsAndAttemptsSeparate)
        NT_CASE(mediaIdentityPreservesOpaqueItem)
        NT_CASE(malformedMediaIdentityIsRefused)
        NT_CASE(seekingNeverCountsAsRenderedProgress)
        NT_CASE(realPlaybackAccumulatesRenderedProgress)
        NT_CASE(gaplessPairsNaturalEndWithNextSession)
        NT_CASE(latePositionReportsKeepListeningTime)
        NT_CASE(stalledPositionLeavesLittleRoomForAJump)
        NT_CASE(trailingReportOfShortGaplessTrackIsIgnored)
        NT_CASE(pausedPrerollIsNotAStartedPlay)
    NT_END_SUITE()

    void timingKeepsHelperRunsAndAttemptsSeparate();
    void mediaIdentityPreservesOpaqueItem();
    void malformedMediaIdentityIsRefused();
    void seekingNeverCountsAsRenderedProgress();
    void realPlaybackAccumulatesRenderedProgress();
    void gaplessPairsNaturalEndWithNextSession();
    void latePositionReportsKeepListeningTime();
    void stalledPositionLeavesLittleRoomForAJump();
    void trailingReportOfShortGaplessTrackIsIgnored();
    void pausedPrerollIsNotAStartedPlay();
};

void RuntimeValuesTest::timingKeepsHelperRunsAndAttemptsSeparate()
{
    using muzaiten::native::Json;
    namespace nj = muzaiten::native;

    TimingHistory history;
    const Json first{{"correlation", "1"}, {"stage", "resolve.first"}};
    const Json second{{"correlation", "1"}, {"stage", "resolve.second"}};
    const std::string lease = "lease-1234567890abcdef";
    const Json gateway{{"correlation", lease}, {"stage", "gateway.open"}};
    history.host(1, 1000, "attempt-1", "play-request", true);
    history.bind(1, 10, "1");
    history.host(2, 2000, "attempt-2", "play-request", true);
    history.bind(2, 20, "1");
    history.helper(10, first);
    history.helper(20, second);
    history.helper(10, gateway);
    history.bind(1, 10, lease);

    const auto plays = nj::getArrayOrEmpty(history.playback({}, false), "plays");
    NT_COMPARE(plays.size(), std::size_t{2});
    const auto rows = nj::getArrayOrEmpty(plays[0], "rows");
    NT_COMPARE(rows.size(), std::size_t{3});
    NT_COMPARE(rows[1], first);
    NT_COMPARE(rows[2], gateway);
    const auto rows1 = nj::getArrayOrEmpty(plays[1], "rows");
    NT_COMPARE(rows1.back(), second);

    for (std::uint64_t id = 3; id <= 17; ++id) {
        history.host(id, 3000, "attempt-" + std::to_string(id), "play-request", true);
    }
    NT_VERIFY(nj::getArrayOrEmpty(history.playback("attempt-1", false), "plays").empty());
    NT_COMPARE(nj::getArrayOrEmpty(history.playback({}, false), "plays").size(), std::size_t{16});
    NT_COMPARE(nj::getString(nj::getArrayOrEmpty(history.playback({}, true), "plays").front(), "correlation"),
        std::string("attempt-17"));
}

void RuntimeValuesTest::mediaIdentityPreservesOpaqueItem()
{
    const MediaRef original{"example.provider", "disc/夜 ?#%"};
    const auto uri = original.toUri();
    NT_VERIFY(uri.starts_with("muzaiten-ext:example.provider/"));
    const auto parsed = MediaRef::fromUri(uri);
    NT_VERIFY(parsed.has_value());
    NT_COMPARE(parsed->extensionId, original.extensionId);
    NT_COMPARE(parsed->item, original.item);
    NT_COMPARE(parsed->toUri(), uri);
}

void RuntimeValuesTest::malformedMediaIdentityIsRefused()
{
    // Reject noncanonical escapes rather than assigning another opaque item.
    NT_VERIFY(!MediaRef::fromUri("muzaiten-ext:example.provider/%QQ"));
    NT_VERIFY(!MediaRef::fromUri("muzaiten-ext:example.provider/"));
    NT_VERIFY(!MediaRef::fromUri("muzaiten-ext:EXAMPLE/item"));
    NT_VERIFY(!MediaRef::fromUri("https://example.invalid/item"));
}

void RuntimeValuesTest::seekingNeverCountsAsRenderedProgress()
{
    PlaybackSessionTracker tracker;
    nt::SignalSpy events(tracker.eventReady);
    Track track;
    track.path = MediaRef{"example.provider", "track"}.toUri();
    tracker.stage(track, muzaiten::native::Json{{"correlation", "one"}}, true);
    tracker.stateChanged(PlaybackBackend::State::Playing);
    tracker.sample(0);
    tracker.sample(10);
    tracker.seek(10, 100000);
    tracker.sample(100000);
    tracker.sample(100010);
    tracker.sample(200000);
    tracker.end(PlaybackSessionEvent::EndReason::Stopped);
    NT_VERIFY(!events.empty());
    const auto &end = std::get<0>(events.last());
    NT_COMPARE(end.kind, PlaybackSessionEvent::Kind::Ended);
    NT_VERIFY(end.audibleMs >= 0);
    NT_VERIFY2(end.audibleMs <= 100, "Position jumps must not become listening duration");
    NT_COMPARE(end.accountingMethod, std::string("estimated-rendered-progress"));
    const auto count = events.count();
    tracker.end(PlaybackSessionEvent::EndReason::Shutdown);
    NT_COMPARE(events.count(), count);
}

void RuntimeValuesTest::realPlaybackAccumulatesRenderedProgress()
{
    PlaybackSessionTracker tracker;
    nt::SignalSpy events(tracker.eventReady);
    Track track;
    track.path = "playing.flac";
    tracker.stage(track, muzaiten::native::Json::object(), true);
    tracker.stateChanged(PlaybackBackend::State::Playing);
    tracker.sample(0);
    NT_WAIT(200);
    tracker.sample(200);
    tracker.end(PlaybackSessionEvent::EndReason::Stopped);
    NT_VERIFY(!events.empty());
    const auto &end = std::get<0>(events.last());
    NT_COMPARE(end.kind, PlaybackSessionEvent::Kind::Ended);
    NT_VERIFY2(end.audibleMs >= 150, "elapsed playing time must accumulate as rendered progress");
    NT_VERIFY(end.audibleMs <= 250);
}

void RuntimeValuesTest::gaplessPairsNaturalEndWithNextSession()
{
    PlaybackSessionTracker tracker;
    nt::SignalSpy events(tracker.eventReady);
    Track first;
    first.path = "first.flac";
    tracker.stage(first, muzaiten::native::Json::object(), false);
    tracker.stateChanged(PlaybackBackend::State::Playing);
    tracker.sample(0);
    tracker.sample(10);
    NT_COMPARE(events.count(), std::size_t{1});
    const auto outgoing = std::get<0>(events.first());
    Track second;
    second.path = "second.flac";
    tracker.gapless(second, muzaiten::native::Json::object());
    NT_COMPARE(events.count(), std::size_t{3});
    const auto &ended = events.arg<0>(1);
    const auto &started = events.arg<0>(2);
    NT_COMPARE(ended.endReason, PlaybackSessionEvent::EndReason::Natural);
    NT_COMPARE(ended.sessionId, outgoing.sessionId);
    NT_COMPARE(started.kind, PlaybackSessionEvent::Kind::Started);
    NT_COMPARE(started.gaplessFrom, outgoing.sessionId);
    NT_VERIFY(started.sessionId != outgoing.sessionId);
    NT_COMPARE(started.eventSeq, std::uint32_t{1});
}

void RuntimeValuesTest::latePositionReportsKeepListeningTime()
{
    std::int64_t now = 1000;
    PlaybackSessionTracker tracker;
    tracker.setClock([&now] { return now; });
    nt::SignalSpy events(tracker.eventReady);
    Track track;
    track.path = "busy.flac";
    tracker.stage(track, muzaiten::native::Json::object(), true);
    tracker.stateChanged(PlaybackBackend::State::Playing);
    tracker.sample(0);
    // Each report holds the position of its own second. The odd ones arrive 400 ms late.
    for (int second = 1; second <= 10; ++second) {
        now = 1000 + second * 1000 + (second % 2 == 1 ? 400 : 0);
        tracker.sample(second * 1000);
    }
    // An unannounced jump stays outside the listening time.
    now += 1000;
    tracker.sample(60000);
    tracker.end(PlaybackSessionEvent::EndReason::Stopped);
    int seeks = 0;
    for (std::size_t i = 0; i < events.count(); ++i) {
        if (events.arg<0>(i).kind == PlaybackSessionEvent::Kind::Seeked) ++seeks;
    }
    NT_COMPARE(seeks, 1);
    NT_COMPARE(std::get<0>(events.last()).audibleMs, std::int64_t{10000});
}

void RuntimeValuesTest::stalledPositionLeavesLittleRoomForAJump()
{
    std::int64_t now = 1000;
    PlaybackSessionTracker tracker;
    tracker.setClock([&now] { return now; });
    nt::SignalSpy events(tracker.eventReady);
    Track track;
    track.path = "stalled.flac";
    tracker.stage(track, muzaiten::native::Json::object(), true);
    tracker.stateChanged(PlaybackBackend::State::Playing);
    tracker.sample(0);
    now += 1000;
    tracker.sample(1000);
    now += 30000;
    tracker.sample(1000);
    now += 100;
    tracker.sample(20000);
    tracker.end(PlaybackSessionEvent::EndReason::Stopped);
    NT_COMPARE(std::get<0>(events.last()).audibleMs, std::int64_t{1000});
}

void RuntimeValuesTest::trailingReportOfShortGaplessTrackIsIgnored()
{
    std::int64_t now = 1000;
    PlaybackSessionTracker tracker;
    tracker.setClock([&now] { return now; });
    nt::SignalSpy events(tracker.eventReady);
    Track first;
    first.path = "short-one.flac";
    Track second;
    second.path = "short-two.flac";
    tracker.stage(first, muzaiten::native::Json::object(), false);
    tracker.stateChanged(PlaybackBackend::State::Playing);
    tracker.sample(0);
    now += 1800;
    tracker.sample(1800);
    tracker.gapless(second, muzaiten::native::Json::object());
    now += 10;
    tracker.sample(1790); // Left over from the first track.
    for (int step = 1; step <= 18; ++step) {
        now += step == 1 ? 90 : 100;
        tracker.sample(step * 100);
    }
    tracker.end(PlaybackSessionEvent::EndReason::Natural);
    for (std::size_t i = 0; i < events.count(); ++i) {
        NT_VERIFY(events.arg<0>(i).kind != PlaybackSessionEvent::Kind::Seeked);
    }
    NT_COMPARE(std::get<0>(events.last()).audibleMs, std::int64_t{1800});
}

void RuntimeValuesTest::pausedPrerollIsNotAStartedPlay()
{
    PlaybackSessionTracker tracker;
    nt::SignalSpy events(tracker.eventReady);
    Track track;
    track.path = "paused.flac";
    tracker.stage(track, muzaiten::native::Json::object(), false);
    tracker.stateChanged(PlaybackBackend::State::Paused);
    tracker.sample(0);
    tracker.end(PlaybackSessionEvent::EndReason::Stopped);
    NT_COMPARE(events.count(), std::size_t{0});
}

NT_MAIN(RuntimeValuesTest)
