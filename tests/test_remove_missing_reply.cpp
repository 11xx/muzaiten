#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

class TestRemoveMissingReply final {
public:
    NT_SUITE(TestRemoveMissingReply)
        NT_CASE(removingMissingSongsMovesThePlaylistRevision)
    NT_END_SUITE()

    void removingMissingSongsMovesThePlaylistRevision()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        {
            Database db("mark-missing");
            NT_VERIFY(db.open(joinPath(fx.dataDir, "library.sqlite")));
            NT_VERIFY2(db.markTracksMissing({fx.track3Path}) == 1, db.lastError());
        }
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request("subscribe", {{"domains", Json::array({"playlists"})}}), "subscribed"));
        const auto created = client.request("playlist-create", {{"name", "Invented list"}});
        NT_VERIFY2(jBool(created, "ok"), jDump(created));
        const auto id = jInt64(asObj(jArr(client.request("playlists-list"), "playlists").at(0)), "id");
        NT_VERIFY(id > 0);
        const auto added = client.request("playlist-add-items",
            {{"id", id}, {"paths", Json::array({fx.track1Path, fx.track3Path})}});
        NT_VERIFY2(jBool(added, "ok"), jDump(added));

        const auto read = [&] { return client.request("playlist-tracks", {{"id", id}}); };
        const auto before = read();
        client.clearEvents();
        const auto removed = client.request("library-remove-missing");
        NT_VERIFY2(jBool(removed, "ok"), jDump(removed));
        NT_COMPARE(jInt(removed, "removed"), 1);
        const auto after = read();
        NT_VERIFY2(jDump(jVal(before, "items")) != jDump(jVal(after, "items")), jDump(after));
        NT_VERIFY2(jInt64(after, "revision") > jInt64(before, "revision"),
                   "The playlist changed under an unchanged revision");
        NT_VERIFY(client.waitForEvent([&](const Json &event) {
            return jInt64(event, "playlists_revision") == jInt64(after, "revision");
        }));
    }
};

NT_MAIN(TestRemoveMissingReply)
