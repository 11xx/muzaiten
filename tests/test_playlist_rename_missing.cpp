#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

// Renaming a playlist of the older storage that another window has deleted.
class PlaylistRenameMissingTest final {
public:
    NT_SUITE(PlaylistRenameMissingTest)
        NT_CASE(deletedPlaylistIsReported)
    NT_END_SUITE()

private:
    void deletedPlaylistIsReported()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        const std::int64_t id = jInt64(client.request("playlist-create", {{"name", "Evening"}}), "id");
        NT_VERIFY(id > 0);

        const Json renamed = client.request("playlist-rename", {{"id", id}, {"name", "Night"}, {"comment", "Late"}});
        NT_VERIFY2(jBool(renamed, "ok"), jDump(renamed).c_str());
        const Json listed = client.request("playlists-list");
        const Json row = jArr(listed, "playlists").at(0);
        NT_COMPARE(jStr(row, "name"), "Night");
        NT_COMPARE(jStr(row, "comment"), "Late");

        NT_VERIFY(jBool(client.request("playlist-delete", {{"id", id}}), "ok"));
        const Json missing = client.request("playlist-rename", {{"id", id}, {"name", "Morning"}});
        NT_VERIFY2(!jBool(missing, "ok"), jDump(missing).c_str());
        NT_COMPARE(jStr(missing, "code"), "not-found");
    }
};

NT_MAIN(PlaylistRenameMissingTest)
