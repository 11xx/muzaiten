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
    Database library{"saved-queue-named"};
    PlaylistDatabase playlists{"saved-queue-named-playlists"};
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

class SavedQueueNamedTest final {
public:
    NT_SUITE(SavedQueueNamedTest)
        NT_CASE(aNamedQueueSurvivesRestoring)
        NT_CASE(anAutomaticQueueLeavesTheListWhenRestored)
    NT_END_SUITE()

    void aNamedQueueSurvivesRestoring()
    {
        Fixture fx;
        fx.player.resetQueue({makeTrack("A"), makeTrack("B")}, 0);
        fx.session.saveCurrentQueueAs("Sunday");
        const nj::Json saved = nj::getArrayOrEmpty(fx.session.loadQueueSnapshotsRoot(), "saved");
        NT_COMPARE(saved.size(), std::size_t{1});
        const std::string key = nj::getString(saved.front(), "id");

        fx.player.resetQueue({makeTrack("C")}, 0);
        fx.session.restoreSnapshot(fx.session.queueSnapshotByKey(key), key, 0);
        NT_COMPARE(fx.player.queue().size(), std::size_t{2});

        const nj::Json kept = nj::getArrayOrEmpty(fx.session.loadQueueSnapshotsRoot(), "saved");
        NT_COMPARE(kept.size(), std::size_t{1});
        NT_COMPARE(nj::getString(kept.front(), "name"), std::string("Sunday"));

        // The restored queue is a copy. Replacing it saves that copy next to
        // the named one, and removing the copy leaves the named one alone.
        fx.session.pushCurrentQueueToBacklog({});
        const nj::Json root = fx.session.loadQueueSnapshotsRoot();
        const nj::Json backlog = nj::getArrayOrEmpty(root, "backlog");
        NT_COMPARE(backlog.size(), std::size_t{1});
        NT_VERIFY(nj::getString(backlog.front(), "id") != key);
    }

    void anAutomaticQueueLeavesTheListWhenRestored()
    {
        Fixture fx;
        fx.player.resetQueue({makeTrack("A"), makeTrack("B")}, 0);
        fx.session.setQueueIdentity("automatic", "queue");
        fx.session.pushCurrentQueueToBacklog({});
        fx.session.setQueueIdentity("next", "queue");
        fx.player.resetQueue({makeTrack("C")}, 0);
        fx.session.restoreSnapshot(fx.session.queueSnapshotByKey("automatic"), "automatic", 0);
        NT_COMPARE(fx.player.queue().size(), std::size_t{2});
        NT_VERIFY(nj::getArrayOrEmpty(fx.session.loadQueueSnapshotsRoot(), "backlog").empty());
    }
};

NT_MAIN(SavedQueueNamedTest)
