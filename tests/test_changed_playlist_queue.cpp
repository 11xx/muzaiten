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
    Database library{"changed-playlist-queue"};
    PlaylistDatabase playlists{"changed-playlist-queue-playlists"};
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

class ChangedPlaylistQueueTest final {
public:
    NT_SUITE(ChangedPlaylistQueueTest)
        NT_CASE(aPlainCopyOfAPlaylistIsNotSaved)
        NT_CASE(unwrittenChangesAreSavedWhenTheQueueIsReplaced)
        NT_CASE(writtenChangesAreNotSaved)
        NT_CASE(unknownChangesAreSavedAfterARestart)
        NT_CASE(aRestoredQueueIsSavedAgain)
        NT_CASE(aPlaylistCutToOneSongIsSaved)
    NT_END_SUITE()

    static void openPlaylist(Fixture &fx)
    {
        fx.player.resetQueue({makeTrack("A"), makeTrack("B"), makeTrack("C")}, 0);
        fx.session.setQueueIdentity("from-playlist", "playlist", 7, "Mix");
        fx.session.setBasePlaylistTracks(fx.player.queue());
    }

    static nj::Json backlog(const QueueSession &session)
    {
        return nj::getArrayOrEmpty(session.loadQueueSnapshotsRoot(), "backlog");
    }

    void aPlainCopyOfAPlaylistIsNotSaved()
    {
        Fixture fx;
        openPlaylist(fx);
        NT_VERIFY(fx.session.captureCurrentQueueSnapshot("radio").empty());
        fx.session.snapshotCurrentQueueAsPrevious();
        NT_VERIFY(backlog(fx.session).empty());
    }

    void unwrittenChangesAreSavedWhenTheQueueIsReplaced()
    {
        Fixture fx;
        openPlaylist(fx);
        fx.player.removeRows({1});
        NT_COMPARE(fx.player.queue().size(), std::size_t{2});
        NT_VERIFY(!fx.session.captureCurrentQueueSnapshot("radio").empty());
        fx.session.snapshotCurrentQueueAsPrevious();
        const nj::Json saved = backlog(fx.session);
        NT_COMPARE(saved.size(), std::size_t{1});
        NT_COMPARE(nj::getString(saved.front(), "sourceName"), std::string("Mix"));
        NT_COMPARE(nj::getArrayOrEmpty(saved.front(), "tracks").size(), std::size_t{2});
    }

    void writtenChangesAreNotSaved()
    {
        Fixture fx;
        openPlaylist(fx);
        fx.player.removeRows({1});
        fx.session.setBasePlaylistTracks(fx.player.queue());
        fx.session.snapshotCurrentQueueAsPrevious();
        NT_VERIFY(backlog(fx.session).empty());
    }

    void unknownChangesAreSavedAfterARestart()
    {
        Fixture fx;
        openPlaylist(fx);
        fx.player.removeRows({1});
        fx.session.saveQueueState();

        PlayerCore player(new SilentBackend());
        QueueSession session(player, fx.library, fx.playlists, fx.state, /*legacyPlaylists=*/true);
        session.loadQueueState();
        NT_COMPARE(player.queue().size(), std::size_t{2});
        NT_COMPARE(session.sourceKind(), std::string("playlist"));
        session.snapshotCurrentQueueAsPrevious();
        NT_COMPARE(backlog(session).size(), std::size_t{1});
    }

    void aRestoredQueueIsSavedAgain()
    {
        Fixture fx;
        openPlaylist(fx);
        fx.player.removeRows({1});
        fx.session.snapshotCurrentQueueAsPrevious();
        fx.session.setQueueIdentity("album", "album");
        fx.player.resetQueue({makeTrack("X"), makeTrack("Y")}, 0);
        fx.session.restoreSnapshot(fx.session.queueSnapshotByKey("from-playlist"), "from-playlist", 0);
        NT_COMPARE(fx.session.sourceKind(), std::string("playlist"));
        NT_VERIFY(backlog(fx.session).empty());
        fx.session.snapshotCurrentQueueAsPrevious();
        NT_COMPARE(backlog(fx.session).size(), std::size_t{1});
    }

    void aPlaylistCutToOneSongIsSaved()
    {
        Fixture fx;
        openPlaylist(fx);
        fx.player.removeRows({1, 2});
        NT_COMPARE(fx.player.queue().size(), std::size_t{1});
        NT_VERIFY(!fx.session.captureCurrentQueueSnapshot("radio").empty());
        fx.session.snapshotCurrentQueueAsPrevious();
        const nj::Json saved = backlog(fx.session);
        NT_COMPARE(saved.size(), std::size_t{1});
        NT_COMPARE(nj::getArrayOrEmpty(saved.front(), "tracks").size(), std::size_t{1});
    }
};

NT_MAIN(ChangedPlaylistQueueTest)
