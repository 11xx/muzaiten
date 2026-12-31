// Media keys and desktop widgets offer Next from the MPRIS capability. It must
// say what Next would do, which depends on Repeat, shuffle and Radio.
#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#undef private

#include "mpris/MprisService.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "player/PlayerCore.h"

#include <memory>
#include <string>
#include <vector>

class MediaKeyCapabilitiesTest final {
public:
    NT_SUITE(MediaKeyCapabilitiesTest)
        NT_CASE(lastRowWithoutAModeHasNoNext)
        NT_CASE(repeatAllWrapsFromTheLastRow)
        NT_CASE(shuffleOffersNextUntilEveryRowPlayed)
        NT_CASE(radioExtendsTheLastRow)
    NT_END_SUITE()

    void init()
    {
        m_root = std::make_unique<nt::TempDir>("muzaiten-media-keys-");
        NT_VERIFY(m_root->isValid());
        m_env = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_root->pathString());
        m_runtime = std::make_unique<nt::RuntimeFixture>([] { return new nt::InertPlayback; });
        NT_VERIFY2(m_runtime->start(), m_runtime->startupError());
        std::vector<Track> tracks;
        for (int i = 0; i < 3; ++i) {
            Track track;
            track.path = m_root->filePathString("song-" + std::to_string(i) + ".flac");
            NT_VERIFY(nt::writeFile(track.path, "fake playback fixture\n"));
            track.title = "Song " + std::to_string(i);
            track.durationMs = 180000;
            tracks.push_back(std::move(track));
        }
        player().resetQueue(tracks, 0);
    }

    void cleanup()
    {
        if (m_runtime) NT_VERIFY(m_runtime->shutdown());
        m_runtime.reset();
        m_env.reset();
        m_root.reset();
    }

    void lastRowWithoutAModeHasNoNext()
    {
        player().playAt(1);
        NT_VERIFY(canGoNext());
        player().playAt(2);
        NT_VERIFY(!canGoNext());
    }

    void repeatAllWrapsFromTheLastRow()
    {
        player().playAt(2);
        player().setRepeatMode(RepeatMode::All);
        NT_VERIFY(canGoNext());
        player().next();
        NT_COMPARE(player().queueIndex(), 0);
        player().playAt(2);
        player().setRepeatMode(RepeatMode::Off);
        NT_VERIFY(!canGoNext());
    }

    void shuffleOffersNextUntilEveryRowPlayed()
    {
        player().playAt(2);
        player().setShuffleMode(ShuffleMode::Queue);
        for (int step = 0; step < 2; ++step) {
            const int before = player().queueIndex();
            NT_VERIFY(canGoNext());
            player().next();
            NT_VERIFY(player().queueIndex() != before);
        }
        const int last = player().queueIndex();
        NT_VERIFY(!canGoNext());
        player().next();
        NT_COMPARE(player().queueIndex(), last);
    }

    void radioExtendsTheLastRow()
    {
        player().playAt(2);
        player().setRadioActive(true);
        NT_VERIFY(canGoNext());
        player().setRadioActive(false);
        NT_VERIFY(!canGoNext());
    }

private:
    PlayerCore &player() { return *m_runtime->core().player(); }
    bool canGoNext() { return m_runtime->core().m_mpris->canGoNext(); }

    std::unique_ptr<nt::TempDir> m_root;
    std::unique_ptr<nt::ScopedEnv> m_env;
    std::unique_ptr<nt::RuntimeFixture> m_runtime;
};

NT_MAIN(MediaKeyCapabilitiesTest)
