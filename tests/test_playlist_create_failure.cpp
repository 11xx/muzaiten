#include "test_runtime_ipc_v2_common.h"

#include "native/SqliteDb.h"

using namespace ipc_v2_test;

// Creating a playlist of the older storage when its songs cannot be written.
class PlaylistCreateFailureTest final {
public:
    NT_SUITE(PlaylistCreateFailureTest)
        NT_CASE(failedSongsLeaveNoEmptyPlaylist)
    NT_END_SUITE()

private:
    void failedSongsLeaveNoEmptyPlaylist()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        const std::string path = joinPath(fx.dataDir, "playlists.sqlite");
        {
            PlaylistDatabase playlists("playlist-create-failure");
            NT_VERIFY(playlists.open(path));
        }
        {
            auto db = muzaiten::native::SqliteDb::open(path);
            NT_VERIFY(db && db->exec("CREATE TRIGGER refuse BEFORE INSERT ON playlist_items "
                                     "BEGIN SELECT RAISE(ABORT, 'song refused'); END;"));
        }
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));

        const Json created = client.request("playlist-create",
            {{"name", "Evening"}, {"paths", Json::array({fx.track1Path, fx.track2Path})}});
        NT_VERIFY2(!jBool(created, "ok"), jDump(created).c_str());
        NT_VERIFY2(jStr(created, "error").find("song refused") != std::string::npos, jDump(created).c_str());
        NT_COMPARE(jArr(client.request("playlists-list"), "playlists").size(), std::size_t{0});

        // A playlist without songs is still allowed.
        const Json empty = client.request("playlist-create", {{"name", "Empty"}});
        NT_VERIFY2(jBool(empty, "ok"), jDump(empty).c_str());
        NT_COMPARE(jInt(empty, "added"), 0);
    }
};

NT_MAIN(PlaylistCreateFailureTest)
