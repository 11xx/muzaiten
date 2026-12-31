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
    Database library{"saved-queue-metadata"};
    PlaylistDatabase playlists{"saved-queue-metadata-playlists"};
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

class SavedQueueMetadataTest final {
public:
    NT_SUITE(SavedQueueMetadataTest)
        NT_CASE(restoringShowsTheLibraryAsItIsNow)
        NT_CASE(mergingShowsTheLibraryAsItIsNow)
        NT_CASE(aSongOutsideTheLibraryKeepsItsStoredDetails)
    NT_END_SUITE()

    static std::string saveThenRetag(Fixture &fx)
    {
        NT_VERIFY(fx.library.upsertTrack(makeTrack("A")));
        NT_VERIFY(fx.library.upsertTrack(makeTrack("B")));
        fx.player.resetQueue({makeTrack("A"), makeTrack("B")}, 0);
        fx.session.saveCurrentQueueAs("Sunday");
        Track retagged = makeTrack("B");
        retagged.title = "Corrected title";
        NT_VERIFY(fx.library.upsertTrack(retagged));
        fx.player.resetQueue({makeTrack("C")}, 0);
        return nj::getString(nj::getArrayOrEmpty(fx.session.loadQueueSnapshotsRoot(), "saved").front(), "id");
    }

    void restoringShowsTheLibraryAsItIsNow()
    {
        Fixture fx;
        const std::string key = saveThenRetag(fx);
        fx.session.restoreSnapshot(fx.session.queueSnapshotByKey(key), key, 0);
        NT_COMPARE(fx.player.queue().size(), std::size_t{2});
        NT_COMPARE(fx.player.queue().at(0).title, std::string("A"));
        NT_COMPARE(fx.player.queue().at(1).title, std::string("Corrected title"));
    }

    void mergingShowsTheLibraryAsItIsNow()
    {
        Fixture fx;
        const std::string key = saveThenRetag(fx);
        NT_COMPARE(fx.session.mergeSnapshot(fx.session.queueSnapshotByKey(key), "test"), 2);
        NT_COMPARE(fx.player.queue().size(), std::size_t{3});
        NT_COMPARE(fx.player.queue().at(2).title, std::string("Corrected title"));
    }

    void aSongOutsideTheLibraryKeepsItsStoredDetails()
    {
        Fixture fx;
        fx.player.resetQueue({makeTrack("X"), makeTrack("Y")}, 0);
        fx.session.saveCurrentQueueAs("Sunday");
        fx.player.resetQueue({makeTrack("C")}, 0);
        const std::string key = nj::getString(
            nj::getArrayOrEmpty(fx.session.loadQueueSnapshotsRoot(), "saved").front(), "id");
        fx.session.restoreSnapshot(fx.session.queueSnapshotByKey(key), key, 0);
        NT_COMPARE(fx.player.queue().at(1).title, std::string("Y"));
    }
};

NT_MAIN(SavedQueueMetadataTest)
