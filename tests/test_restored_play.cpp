// A play that goes on after a restart keeps what the listener did and heard
// before it, and only time that sounded counts towards a listen.
#include "app/AppCore.h"
#include "core/MediaRef.h"
#include "db/SettingsStore.h"
#include "native/Json.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "player/MediaResolver.h"
#include "player/PlayerCore.h"
#include "runtime/PlaybackStateKeeper.h"
#include "scrobble/ListenTracker.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace nj = muzaiten::native;
using Kind = CoreCommand::Kind;

namespace {

// Reports a state only when it changes, as the real output does.
class Output final : public PlaybackBackend {
public:
    explicit Output(bool isMissing) : missing(isMissing) {}

    void setProfile(const PlaybackProfile &) override
    {
        if (reopens) noteTransportRequest();
    }
    void setStartPosition(std::int64_t value) override { startAt = value; }
    void play(const std::string &url) override { load(url); resume(); }
    void loadPaused(const std::string &url) override { load(url); pause(); }
    void prepareNext(const std::string &) override {}
    void pause() override { enter(State::Paused); }
    void resume() override { enter(missing ? State::Buffering : State::Playing); }
    void stop() override
    {
        noteTransportRequest();
        source.clear();
        enter(State::Stopped);
    }
    void seek(std::int64_t value) override
    {
        noteTransportRequest();
        ++seeks;
        at = value;
    }
    void setVolume(double) override {}
    State state() const override { return current; }
    bool hasSource() const override { return !source.empty(); }
    std::int64_t position() const override { return at; }
    std::int64_t duration() const override { return 600'000; }

    void comesBack()
    {
        missing = false;
        enter(State::Playing);
    }

    bool missing;
    bool reopens = false;
    std::size_t seeks = 0;

private:
    void load(const std::string &url)
    {
        noteTransportRequest();
        source = url;
        at = std::exchange(startAt, 0);
    }
    void enter(State next)
    {
        if (current == next) return;
        current = next;
        stateChanged(next);
    }

    std::string source;
    State current = State::Stopped;
    std::int64_t at = 0;
    std::int64_t startAt = 0;
};

// Answers when the test says so. While `loading`, the accounts are not known yet.
class SlowResolver final : public MediaResolver {
public:
    std::optional<ServiceRouteResult> trackRoute(
        const Track &track, ServiceRoutingTable::TrackUse) const override
    {
        if (!loading) return std::nullopt;
        return ServiceRouteResult{ServiceRouteResult::Status::ConnectionsLoading, "example.native", {}, {}, track.path, {}, {}};
    }
    std::string playbackWaitReason(const Track &, const ServiceRouteResult &) const override
    {
        return "Waiting for accounts to load";
    }
    Async::RequestId resolve(const Track &, ResolvePurpose, Done done) override
    {
        waiting.push_back(std::move(done));
        return waiting.size();
    }
    void cancel(Async::RequestId) override {}
    void answer()
    {
        Async::Result<PlayableSource> result;
        result.status = Async::Status::Ok;
        result.value = PlayableSource{"https://example.invalid/stream", 0, {}, false};
        std::exchange(waiting.front(), {})(std::move(result));
    }
    std::vector<Done> waiting;
    bool loading = false;
};

std::int64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace

class RestoredPlayTest final {
public:
    NT_SUITE(RestoredPlayTest)
        NT_CASE(aSeekDuringTheRestoreKeepsTheListen)
        NT_CASE(aSongThatWaitsForTheOutputIsNotHeard)
        NT_CASE(aJumpBeforeTheRestartIsNotTimeHeard)
        NT_CASE(aJumpBackBeforeTheRestartKeepsTheTimeHeard)
        NT_CASE(aPauseDuringTheRestoreIsKept)
        NT_CASE(playDuringARestoreThatIsPausedIsHeard)
        NT_CASE(quittingRightAfterTheThresholdCounts)
        NT_CASE(theNextSongTakesNoDueListen)
        NT_CASE(playAfterAnOutputChangeIsHeard)
        NT_CASE(aSeekWhileAServiceSongIsFetchedKeepsTheListen)
        NT_CASE(aSeekWhileTheAccountsLoadKeepsTheListen)
        NT_CASE(aWaitForTheAccountsKeepsTheListen)
        NT_CASE(aDueListenKnowsItsServiceSession)
    NT_END_SUITE()

    void init()
    {
        m_root = std::make_unique<nt::TempDir>("muzaiten-restored-play-");
        NT_VERIFY(m_root->isValid());
        m_env = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_root->pathString());
    }

    void cleanup()
    {
        stop();
        m_env.reset();
        m_root.reset();
    }

    void aSeekDuringTheRestoreKeepsTheListen()
    {
        for (const Kind kind : {Kind::Seek, Kind::SeekRelative}) {
            start();
            queueSongs();
            resume(10'000, true, 2);
            command(kind, 90'000);
            const std::int64_t target = kind == Kind::Seek ? 90'000 : 100'000;
            NT_TRY_COMPARE(m_output->position(), target);
            const std::size_t seeks = m_output->seeks;
            NT_COMPARE(savedState().first, std::string("playing"));
            NT_COMPARE(savedState().second, target);
            NT_TRY_VERIFY_WITH_TIMEOUT(tracker().isListenReached(), 8000);
            // Settling leaves the newer place alone.
            NT_COMPARE(m_output->position(), target);
            NT_COMPARE(m_output->seeks, seeks);
            stop();
        }
    }

    void aSongThatWaitsForTheOutputIsNotHeard()
    {
        start(/*missing=*/true);
        queueSongs();
        NT_VERIFY(tracker().setThreshold(100, 1));
        core().player()->playAt(0);
        NT_VERIFY(m_output->state() == PlaybackBackend::State::Buffering);
        command(Kind::Next);
        NT_TRY_COMPARE(core().player()->currentTrack().path, songPath("two"));
        nt::SignalSpy reached(tracker().listenReached);
        NT_WAIT(2500);
        NT_COMPARE(reached.count(), std::size_t{0});

        const std::int64_t back = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        m_output->comesBack();
        NT_TRY_COMPARE(reached.count(), std::size_t{1});
        NT_COMPARE(reached.arg<0>(0).path, songPath("two"));
        NT_VERIFY(reached.arg<1>(0) >= back);
    }

    void aJumpBeforeTheRestartIsNotTimeHeard()
    {
        const std::int64_t heard = hearPauseAndSeek(500, 2'900);
        const std::int64_t further = hearUntilReached();
        NT_VERIFY2(heard + further >= 2'900, std::to_string(heard + further));
    }

    void aJumpBackBeforeTheRestartKeepsTheTimeHeard()
    {
        (void)hearPauseAndSeek(2'000, 0);
        const std::int64_t further = hearUntilReached();
        NT_VERIFY2(further < 2'000, std::to_string(further));
    }

    void aPauseDuringTheRestoreIsKept()
    {
        start();
        queueSongs();
        resume(10'000, true, 100);
        command(Kind::Pause);
        NT_TRY_VERIFY(m_output->state() == PlaybackBackend::State::Paused);
        NT_COMPARE(savedState().first, std::string("paused"));
        stop();

        start();
        NT_TRY_COMPARE(core().player()->currentTrack().path, songPath("one"));
        NT_VERIFY(m_output->state() == PlaybackBackend::State::Paused);
        NT_COMPARE(m_output->position(), std::int64_t{10'000});
    }

    void playDuringARestoreThatIsPausedIsHeard()
    {
        start();
        queueSongs();
        resume(0, false, 1);
        command(Kind::Play);
        NT_TRY_VERIFY(m_output->state() == PlaybackBackend::State::Playing);
        NT_COMPARE(savedState().first, std::string("playing"));
        NT_TRY_VERIFY_WITH_TIMEOUT(tracker().isListenReached(), 8000);
    }

    // The loop is busy until the player quits, so that no timer has run.
    void quittingRightAfterTheThresholdCounts()
    {
        start();
        queueSongs();
        NT_VERIFY(tracker().setThreshold(100, 1));
        nt::SignalSpy reached(tracker().listenReached);
        core().player()->playAt(0);
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        NT_VERIFY(m_runtime->shutdown());
        NT_COMPARE(reached.count(), std::size_t{1});
        stop();

        // One play counts once.
        start();
        nt::SignalSpy again(tracker().listenReached);
        NT_TRY_VERIFY(tracker().hasCurrentTrack());
        NT_WAIT(200);
        NT_VERIFY(tracker().isListenReached());
        NT_COMPARE(again.count(), std::size_t{0});
    }

    // The loop is busy past the threshold, and the next song comes before any timer.
    void theNextSongTakesNoDueListen()
    {
        for (const bool gapless : {false, true}) {
            start();
            queueSongs();
            NT_VERIFY(tracker().setThreshold(100, 1));
            nt::SignalSpy reached(tracker().listenReached);
            core().player()->playAt(0);
            std::this_thread::sleep_for(std::chrono::milliseconds(1100));
            if (gapless) m_output->preparedTrackStarted();
            else core().player()->next();
            NT_COMPARE(core().player()->currentTrack().path, songPath("two"));
            NT_COMPARE(reached.count(), std::size_t{1});
            NT_COMPARE(reached.arg<0>(0).path, songPath("one"));
            NT_VERIFY(!tracker().isListenReached());
            stop();
        }
    }

    // The output opens the paused song again, and play is pressed before it settles.
    void playAfterAnOutputChangeIsHeard()
    {
        start();
        queueSongs();
        NT_VERIFY(tracker().setThreshold(100, 2));
        core().player()->playAt(0);
        command(Kind::Pause);
        m_output->reopens = true;
        CoreCommand change{.kind = Kind::ApplyPlaybackProfile};
        change.profile.sharedEndpoint = "other";
        m_runtime->client().post(change);
        NT_VERIFY(m_runtime->drain());
        NT_VERIFY(m_output->state() == PlaybackBackend::State::Paused);
        command(Kind::Play);
        NT_VERIFY(m_output->state() == PlaybackBackend::State::Playing);
        NT_VERIFY(!tracker().isListenReached());
        NT_TRY_VERIFY_WITH_TIMEOUT(tracker().isListenReached(), 8000);
    }

    void aSeekWhileAServiceSongIsFetchedKeepsTheListen() { restoreAServiceSong(false, true); }
    void aSeekWhileTheAccountsLoadKeepsTheListen() { restoreAServiceSong(true, true); }
    void aWaitForTheAccountsKeepsTheListen() { restoreAServiceSong(true, false); }

    // The extension reports the play, so the listen has to name the session of it.
    void aDueListenKnowsItsServiceSession()
    {
        for (const bool natural : {false, true}) {
            SlowResolver resolver;
            start();
            const auto detach = nt::makeScopeGuard([&] { if (m_runtime) core().player()->setMediaResolver(nullptr); });
            core().player()->setMediaResolver(&resolver);
            core().player()->resetQueue({serviceSong("one"), serviceSong("two")});
            NT_VERIFY(tracker().setThreshold(100, 1));
            core().player()->playAt(0);
            resolver.answer();
            NT_TRY_VERIFY(m_output->state() == PlaybackBackend::State::Playing);
            m_output->positionChanged(0);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            m_output->positionChanged(40);
            const std::string session = core().player()->currentPlaybackSessionId();
            NT_VERIFY(!session.empty());
            std::vector<std::string> sessions;
            const auto listening = tracker().listenReached.connect([&](const Track &, std::int64_t) {
                sessions.push_back(core().player()->currentPlaybackSessionId());
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(1100));
            if (natural) m_output->finished();
            else core().player()->next();
            tracker().listenReached.disconnect(listening);
            NT_COMPARE(sessions, std::vector<std::string>{session});
            core().player()->stop();
            core().player()->setMediaResolver(nullptr);
            stop();
        }
    }

private:
    static Track serviceSong(const std::string &name)
    {
        Track song;
        song.path = MediaRef{"example.native", name}.toUri();
        song.title = name;
        song.durationMs = 600'000;
        return song;
    }

    void restoreAServiceSong(bool loading, bool seek)
    {
        SlowResolver resolver;
        resolver.loading = loading;
        start();
        const auto detach = nt::makeScopeGuard([&] { core().player()->setMediaResolver(nullptr); });
        core().player()->setMediaResolver(&resolver);
        const Track song = serviceSong("one");
        NT_VERIFY(song.hasServiceSource());
        core().player()->resetQueue({song});
        resume(10'000, false, 1);
        NT_COMPARE(resolver.waiting.size(), std::size_t{loading ? 0u : 1u});
        const std::int64_t place = seek ? 95'000 : 10'000;
        if (seek) {
            command(Kind::Seek, 90'000);
            command(Kind::SeekRelative, 5'000);
        }
        if (loading) {
            resolver.loading = false;
            core().player()->serviceRoutingChanged(true);
            NT_TRY_COMPARE(resolver.waiting.size(), std::size_t{1});
        }
        resolver.answer();
        NT_TRY_COMPARE(m_output->position(), place);
        NT_COMPARE(savedState().second, place);
        command(Kind::Play);
        NT_TRY_VERIFY(m_output->state() == PlaybackBackend::State::Playing);
        NT_TRY_VERIFY_WITH_TIMEOUT(tracker().isListenReached(), 8000);
    }

    void start(bool missing = false)
    {
        m_runtime = std::make_unique<nt::RuntimeFixture>(
            [this, missing] { return m_output = new Output(missing); });
        NT_VERIFY2(m_runtime->start(), m_runtime->startupError());
    }

    void stop()
    {
        if (m_runtime) NT_VERIFY(m_runtime->shutdown());
        m_runtime.reset();
        m_output = nullptr;
    }

    AppCore &core() { return m_runtime->core(); }
    ListenTracker &tracker() { return *core().listenTracker(); }

    std::string songPath(const std::string &name) const { return m_root->filePathString(name + ".flac"); }

    void queueSongs()
    {
        std::vector<Track> songs;
        for (const char *name : {"one", "two"}) {
            Track song;
            song.path = songPath(name);
            NT_VERIFY(nt::writeFile(song.path, "song"));
            song.title = name;
            song.artistName = "Artist";
            song.durationMs = 600'000;
            songs.push_back(song);
        }
        core().player()->resetQueue(songs);
        NT_COMPARE(core().player()->queue().size(), std::size_t{2});
    }

    // The settle delay leaves the test time to act before it ends.
    void resume(std::int64_t position, bool playing, int seconds)
    {
        core().playbackStateKeeper()->resumeAt(0, position, playing, 1000,
            ListenTracker::ResumeState{.alreadyReached = false, .policy = ListenTracker::Policy{100, seconds}});
        NT_WAIT(50);
        NT_VERIFY(!tracker().hasCurrentTrack());
    }

    void command(Kind kind, std::int64_t number = 0)
    {
        CoreCommand command{.kind = kind};
        command.number = number;
        m_runtime->client().post(command);
        NT_VERIFY(m_runtime->drain());
    }

    std::pair<std::string, std::int64_t> savedState()
    {
        core().playbackStateKeeper()->save(true);
        const auto saved = nj::parseJson(core().settings()->setting("playback.state"));
        if (!saved) return {};
        return {nj::getString(*saved, "state"), std::stoll(nj::getString(*saved, "positionMs", "-1"))};
    }

    // Plays for a while under a rule of three seconds, pauses, jumps and quits.
    std::int64_t hearPauseAndSeek(int forMs, std::int64_t position)
    {
        start();
        queueSongs();
        NT_VERIFY(tracker().setThreshold(100, 3));
        const std::int64_t began = nowMs();
        core().player()->playAt(0);
        NT_WAIT(forMs);
        command(Kind::Pause);
        const std::int64_t heard = nowMs() - began;
        command(Kind::Seek, position);
        NT_VERIFY(!tracker().isListenReached());
        stop();
        return heard;
    }

    std::int64_t hearUntilReached()
    {
        start();
        NT_TRY_VERIFY(tracker().hasCurrentTrack());
        NT_VERIFY(!tracker().isListenReached());
        nt::SignalSpy reached(tracker().listenReached);
        const std::int64_t began = nowMs();
        command(Kind::Play);
        NT_VERIFY(nt::waitFor([&] { return reached.count() == 1; }, 8000));
        return nowMs() - began;
    }

    std::unique_ptr<nt::TempDir> m_root;
    std::unique_ptr<nt::ScopedEnv> m_env;
    std::unique_ptr<nt::RuntimeFixture> m_runtime;
    Output *m_output = nullptr;
};

NT_MAIN(RestoredPlayTest)
