#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "native/Json.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "runtime/QueueSession.h"

#include <cstdint>
#include <string>
#include <vector>

namespace nj = muzaiten::native;

namespace {

class SilentBackend final : public PlaybackBackend {
public:
    State state() const override { return State::Stopped; }
    bool hasSource() const override { return false; }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 0; }
    void setProfile(const PlaybackProfile &) override {}
    void prepareNext(const std::string &) override {}
    void play(const std::string &) override {}
    void loadPaused(const std::string &) override {}
    void pause() override {}
    void resume() override {}
    void stop() override {}
    void seek(std::int64_t) override {}
    void setVolume(double) override {}
};

Track makeTrack(const std::string &name)
{
    Track track;
    track.path = "/music/" + name + ".flac";
    track.title = name;
    track.artistName = "Artist";
    return track;
}

struct Fixture {
    nt::TempDir dir;
    Database library{"saved-queue-limit"};
    PlaylistDatabase playlists{"saved-queue-limit-playlists"};
    SettingsStore state;
    PlayerCore player;
    QueueSession session;

    Fixture()
        : state((dir.path() / "state.sqlite").string())
        , player(new SilentBackend())
        , session(player, library, playlists, state, /*legacyPlaylists=*/true)
    {
        NT_VERIFY(library.open((dir.path() / "library.sqlite").string()));
        NT_VERIFY(playlists.open((dir.path() / "playlists.sqlite").string()));
        session.loadQueueState();
    }
};

} // namespace

class SavedQueueLimitTest final {
public:
    NT_SUITE(SavedQueueLimitTest)
        NT_CASE(theLimitHoldsFromOneUp)
    NT_END_SUITE()

    void theLimitHoldsFromOneUp()
    {
        for (const char *source : {"", "radio"}) {
            const std::string bucket = *source ? "radioBacklog" : "backlog";
            for (int limit = 1; limit <= 3; ++limit) {
                Fixture fx;
                fx.session.applySavedQueueLimits(false, false, limit, limit);
                for (int round = 0; round < 5; ++round) {
                    fx.session.setQueueIdentity("queue-" + std::to_string(round), "queue");
                    fx.player.resetQueue({makeTrack("A"), makeTrack("B")}, 0);
                    fx.session.pushCurrentQueueToBacklog({}, source);
                }
                const nj::Json kept = nj::getArrayOrEmpty(fx.session.loadQueueSnapshotsRoot(), bucket);
                NT_COMPARE(static_cast<int>(kept.size()), limit);
                NT_COMPARE(nj::getString(kept.front(), "id"), std::string("queue-4"));
            }
        }
    }
};

NT_MAIN(SavedQueueLimitTest)
