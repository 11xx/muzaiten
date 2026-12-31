#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

namespace {

class PositionBackend final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void setTimingAttempt(std::uint64_t value) override { attempt = value; }
    void play(const std::string &) override
    {
        resume();
        if (!outputMissing) firstAudioRendered(attempt);
    }
    void loadPaused(const std::string &) override { pause(); }
    void prepareNext(const std::string &) override {}
    void pause() override { current = State::Paused; stateChanged(current); }
    void resume() override { enter(outputMissing ? State::Buffering : State::Playing); }
    void outputReturns() { outputMissing = false; enter(State::Playing); }
    void stop() override { current = State::Stopped; stateChanged(current); }
    void seek(std::int64_t value) override { at = value; *seekedTo = value; }
    void setVolume(double) override {}
    State state() const override { return current; }
    bool hasSource() const override { return current != State::Stopped; }
    std::int64_t position() const override { return at; }
    std::int64_t duration() const override { return 600'000; }

    explicit PositionBackend(std::shared_ptr<std::int64_t> sought, bool missing = false)
        : seekedTo(std::move(sought)), outputMissing(missing) {}

private:
    void enter(State next) { current = next; stateChanged(current); }

    State current = State::Stopped;
    std::uint64_t attempt = 0;
    std::int64_t at = 0;
    std::shared_ptr<std::int64_t> seekedTo;
    bool outputMissing;
};

} // namespace

class ResumeCountedListenTest final {
public:
    NT_SUITE(ResumeCountedListenTest)
        NT_CASE(continuingByHandKeepsTheRecordedListen)
        NT_CASE(continuingByHandKeepsAnUnrecordedListenOpen)
        NT_CASE(aSongWaitingForItsOutputIsNotHeard)
    NT_END_SUITE()

    static bool reachedAfterResume(bool recorded, std::optional<ListenTracker::Policy> &policy)
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        {
            Database library("resume-counted-listen");
            NT_VERIFY(library.open(joinPath(fx.dataDir, "library.sqlite")));
            NT_VERIFY(library.setSetting("playback.resumeSettings", jDump(Json{
                {"savePosition", true}, {"restorePlaybackState", false},
            })));
            SettingsStore state(joinPath(fx.stateDir, "state.sqlite"));
            NT_VERIFY(state.setSetting("playback.state", jDump(Json{
                {"queueIndex", 0}, {"trackPath", fx.track1Path}, {"state", "paused"}, {"positionMs", "100"},
                {"listenReached", recorded}, {"listenPolicyPercent", 90}, {"listenPolicyMinSecs", 300},
            })));
        }
        fx.selectEndpoint();
        const nt::ScopedEnv root("MUZAITEN_STATE_ROOT", fx.stateRoot);
        const auto seekedTo = std::make_shared<std::int64_t>(-1);
        RuntimeHost runtime(RuntimeHost::Mode::Inline, [seekedTo] { return new PositionBackend(seekedTo); });
        // The runtime stops in steps. Wait for the last one, so that none of its
        // threads outlives the test.
        const auto stopRuntime = nt::makeScopeGuard([&runtime] {
            bool stopped = false;
            const auto connection = runtime.stopped.connectScoped([&stopped](bool) { stopped = true; });
            runtime.shutdown();
            (void)nt::waitFor([&stopped] { return stopped; }, 10000);
        });
        runtime.start(StoreGeneration::select());
        NT_TRY_VERIFY(runtime.isReady());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        const Json reply = client.request("playback-resume-apply", {{"action", "resume"}});
        NT_VERIFY2(jBool(reply, "ok"), jDump(reply).c_str());
        auto *core = runtime.inlineRuntime();
        NT_TRY_COMPARE(*seekedTo, std::int64_t{100});
        NT_TRY_VERIFY(core->listenTracker()->hasCurrentTrack());
        policy = core->listenTracker()->activePolicy();
        return core->listenTracker()->isListenReached();
    }

    void continuingByHandKeepsTheRecordedListen()
    {
        std::optional<ListenTracker::Policy> policy;
        NT_VERIFY(reachedAfterResume(true, policy));
    }

    void continuingByHandKeepsAnUnrecordedListenOpen()
    {
        std::optional<ListenTracker::Policy> policy;
        NT_VERIFY(!reachedAfterResume(false, policy));
        NT_VERIFY(policy == (ListenTracker::Policy{90, 300}));
    }

    // Half a second before the listen counts, the song is restored while its
    // output is away. Waiting adds nothing, and playing does.
    void aSongWaitingForItsOutputIsNotHeard()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        {
            Database library("resume-missing-output");
            NT_VERIFY(library.open(joinPath(fx.dataDir, "library.sqlite")));
            NT_VERIFY(library.setSetting("playback.resumeSettings", jDump(Json{
                {"savePosition", true}, {"restorePlaybackState", false},
            })));
            SettingsStore state(joinPath(fx.stateDir, "state.sqlite"));
            NT_VERIFY(state.setSetting("playback.state", jDump(Json{
                {"queueIndex", 0}, {"trackPath", fx.track1Path}, {"state", "playing"}, {"positionMs", "4500"},
                {"listenReached", false}, {"listenPolicyPercent", 100}, {"listenPolicyMinSecs", 5},
            })));
        }
        fx.selectEndpoint();
        const nt::ScopedEnv root("MUZAITEN_STATE_ROOT", fx.stateRoot);
        const auto seekedTo = std::make_shared<std::int64_t>(-1);
        PositionBackend *backend = nullptr;
        RuntimeHost runtime(RuntimeHost::Mode::Inline,
            [seekedTo, &backend] { return backend = new PositionBackend(seekedTo, true); });
        const auto stopRuntime = nt::makeScopeGuard([&runtime] {
            bool stopped = false;
            const auto connection = runtime.stopped.connectScoped([&stopped](bool) { stopped = true; });
            runtime.shutdown();
            (void)nt::waitFor([&stopped] { return stopped; }, 10000);
        });
        runtime.start(StoreGeneration::select());
        NT_TRY_VERIFY(runtime.isReady());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        const Json reply = client.request("playback-resume-apply", {{"action", "resume"}});
        NT_VERIFY2(jBool(reply, "ok"), jDump(reply).c_str());
        auto *tracker = runtime.inlineRuntime()->listenTracker();
        NT_TRY_VERIFY(tracker->hasCurrentTrack());
        NT_COMPARE(backend->position(), std::int64_t{4500});
        NT_VERIFY(backend->state() == PlaybackBackend::State::Buffering);
        NT_VERIFY(!nt::waitFor([&] { return tracker->isListenReached(); }, 2500));

        backend->outputReturns();
        NT_VERIFY(nt::waitFor([&] { return tracker->isListenReached(); }, 5000));
    }
};

NT_MAIN(ResumeCountedListenTest)
