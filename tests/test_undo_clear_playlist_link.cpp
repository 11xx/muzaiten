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
    Database library{"undo-clear-link"};
    PlaylistDatabase playlists{"undo-clear-link-playlists"};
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

class UndoClearPlaylistLinkTest final {
public:
    NT_SUITE(UndoClearPlaylistLinkTest)
        NT_CASE(undoingClearKeepsThePlaylistLink)
        NT_CASE(aNewQueueAfterClearIsNotLinked)
    NT_END_SUITE()

    static void openPlaylist(Fixture &fx)
    {
        fx.player.resetQueue({makeTrack("A"), makeTrack("B"), makeTrack("C")}, 0);
        fx.session.setQueueIdentity("from-playlist", "playlist", 7, "Mix");
        fx.session.setBasePlaylistTracks(fx.player.queue());
    }

    void undoingClearKeepsThePlaylistLink()
    {
        Fixture fx;
        openPlaylist(fx);
        fx.player.removeRows({1});
        const auto changes = fx.session.currentPlaylistDiff().removedCount;
        NT_COMPARE(changes, 1);
        fx.player.clearAll();
        NT_COMPARE(fx.session.sourceKind(), std::string("queue"));
        NT_VERIFY(fx.player.undoQueueEdit());
        NT_COMPARE(fx.player.queue().size(), std::size_t{2});
        NT_COMPARE(fx.session.sourceKind(), std::string("playlist"));
        NT_COMPARE(fx.session.sourcePlaylistId(), std::int64_t{7});
        NT_COMPARE(fx.session.sourceName(), std::string("Mix"));
        NT_COMPARE(fx.session.currentPlaylistDiff().removedCount, changes);
        NT_VERIFY(!fx.session.queueId().empty());
    }

    void aNewQueueAfterClearIsNotLinked()
    {
        Fixture fx;
        openPlaylist(fx);
        fx.player.clearAll();
        fx.player.resetQueue({makeTrack("A"), makeTrack("B")}, 0);
        NT_COMPARE(fx.session.sourceKind(), std::string("queue"));
        NT_COMPARE(fx.session.sourcePlaylistId(), std::int64_t{0});
    }
};

NT_MAIN(UndoClearPlaylistLinkTest)
