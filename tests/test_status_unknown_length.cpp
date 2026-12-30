// A song that was never scanned has no length until the backend reports one.
// Its status still has to say how much of it has played.
#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#undef private

#include "native/Json.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "player/PlayerCore.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace {

namespace nj = muzaiten::native;

class TimedPlayback final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void play(const std::string &url) override
    {
        m_source = url;
        positionMs = 0;
        m_state = State::Playing;
        stateChanged(m_state);
    }
    void prepareNext(const std::string &) override {}
    void pause() override {}
    void resume() override {}
    void stop() override
    {
        m_source.clear();
        m_state = State::Stopped;
        stateChanged(m_state);
    }
    void seek(std::int64_t) override {}
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.empty(); }
    std::int64_t position() const override { return positionMs; }
    std::int64_t duration() const override { return durationMs; }

    std::int64_t positionMs = 0;
    std::int64_t durationMs = 0;

private:
    std::string m_source;
    State m_state = State::Stopped;
};

} // namespace

class StatusUnknownLengthTest final {
public:
    NT_SUITE(StatusUnknownLengthTest)
        NT_CASE(elapsedAdvancesWithoutALength)
        NT_CASE(elapsedStopsAtAKnownLength)
        NT_CASE(songChangeDoesNotShowTheOutgoingPosition)
    NT_END_SUITE()

    void init()
    {
        m_root = std::make_unique<nt::TempDir>("muzaiten-status-length-");
        NT_VERIFY(m_root->isValid());
        m_env = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_root->pathString());
        m_runtime = std::make_unique<nt::RuntimeFixture>([this] { return m_playback = new TimedPlayback; });
        NT_VERIFY2(m_runtime->start(), m_runtime->startupError());
        std::vector<Track> tracks;
        for (const char *name : {"first", "second"}) {
            Track track;
            track.path = m_root->filePathString(std::string(name) + ".wav");
            NT_VERIFY(nt::writeFile(track.path, "fake playback fixture\n"));
            tracks.push_back(std::move(track));
        }
        core().player()->resetQueue(tracks, 0);
        core().player()->playAt(1);
    }

    void cleanup()
    {
        if (m_runtime) NT_VERIFY(m_runtime->shutdown());
        m_runtime.reset();
        m_env.reset();
        m_root.reset();
    }

    void elapsedAdvancesWithoutALength()
    {
        m_playback->positionMs = 2500;
        NT_COMPARE(playback("elapsed"), 2.5);
        NT_COMPARE(playback("duration"), 0.0);
        NT_COMPARE(playback("elapsed_percent"), 0.0);
        m_playback->positionMs = 4000;
        NT_COMPARE(playback("elapsed"), 4.0);
    }

    void elapsedStopsAtAKnownLength()
    {
        m_playback->durationMs = 3000;
        m_playback->durationChanged(3000);
        m_playback->positionMs = 3400;
        m_playback->positionChanged(3400);
        NT_COMPARE(playback("elapsed"), 3.0);
        NT_COMPARE(playback("elapsed_percent"), 100.0);
    }

    void songChangeDoesNotShowTheOutgoingPosition()
    {
        // While a song change is announced the backend still plays the old one.
        m_playback->positionMs = 2500;
        core().m_inCurrentTrackChanged = true;
        NT_COMPARE(playback("elapsed"), 0.0);
        core().m_inCurrentTrackChanged = false;
        NT_COMPARE(playback("elapsed"), 2.5);
    }

private:
    AppCore &core() { return m_runtime->core(); }

    double playback(const char *field)
    {
        const nj::Json status = core().handleIpcCommand("status", nj::Json::object());
        return nj::getDouble(nj::getObjectOrEmpty(status, "playback"), field, -1.0);
    }

    std::unique_ptr<nt::TempDir> m_root;
    std::unique_ptr<nt::ScopedEnv> m_env;
    std::unique_ptr<nt::RuntimeFixture> m_runtime;
    TimedPlayback *m_playback = nullptr;
};

NT_MAIN(StatusUnknownLengthTest)
