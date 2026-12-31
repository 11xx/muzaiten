#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

// Saving the queue over a stored Core playlist.
class PlaylistQueueSaveTest final {
public:
    NT_SUITE(PlaylistQueueSaveTest)
        NT_CASE(refusedSaveKeepsTheSongs)
        NT_CASE(savedPlaylistMatchesTheQueue)
        NT_CASE(refusedChangesKeepTheSongs)
        NT_CASE(appliedChangesMatchTheQueue)
    NT_END_SUITE()

private:
    static std::string titles(JsonIpcClient &client, const std::string &coreId)
    {
        const Json reply = client.request("playlist-tracks", {{"core_id", coreId}});
        std::vector<std::string> out;
        for (const auto &item : jArr(reply, "items")) out.push_back(jStr(jObj(item, "track"), "title"));
        return joinVec(out, ", ");
    }

    static bool scan(JsonIpcClient &client)
    {
        if (!jBool(client.request("library-scan-start"), "started")) return false;
        return nt::waitFor([&] { return jBool(client.request("library-scan-status"), "idle"); }, 20000);
    }

    void refusedSaveKeepsTheSongs()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seedSlice2Core());
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(scan(client));
        const Json created = client.request("playlist-create",
            {{"name", "Evening"}, {"paths", Json::array({fx.track1Path, fx.track2Path, fx.track3Path})}});
        NT_VERIFY2(jBool(created, "ok"), jDump(created).c_str());
        const std::string coreId = jStr(created, "core_id");
        const std::string before = titles(client, coreId);
        NT_VERIFY(!before.empty());

        // One command takes at most 8,192 new songs, so this queue is refused.
        constexpr int kRows = 8193;
        for (int added = 0; added < kRows;) {
            Json paths = Json::array();
            for (int i = 0; i < 1000 && added < kRows; ++i, ++added) paths.push_back(fx.track4Path);
            const Json appended = client.request("queue-append", {{"paths", std::move(paths)}});
            NT_VERIFY2(jBool(appended, "ok"), jDump(appended).c_str());
        }
        const Json saved = client.request("queue-playlist-sync",
            {{"direction", "queue_to_playlist"}, {"core_id", coreId}});
        NT_COMPARE(jBool(saved, "ok"), false);
        NT_COMPARE(jStr(saved, "error"), "Too many playlist occurrences");
        NT_COMPARE(titles(client, coreId), before);
    }

    void savedPlaylistMatchesTheQueue()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seedSlice2Core());
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(scan(client));
        const auto create = [&](const char *name, Json paths) {
            return jStr(client.request("playlist-create", {{"name", name}, {"paths", std::move(paths)}}), "core_id");
        };
        const std::string wanted = create("Wanted", Json::array({fx.track4Path, fx.track2Path, fx.track1Path}));
        const std::string target = create("Target", Json::array({fx.track1Path, fx.track2Path, fx.track3Path}));
        NT_VERIFY(!wanted.empty() && !target.empty());
        const Json queued = client.request("queue-append",
            {{"paths", Json::array({fx.track4Path, fx.track2Path, fx.track1Path})}});
        NT_VERIFY2(jBool(queued, "ok"), jDump(queued).c_str());

        const Json saved = client.request("queue-playlist-sync",
            {{"direction", "queue_to_playlist"}, {"core_id", target}});
        NT_VERIFY2(jBool(saved, "ok"), jDump(saved).c_str());
        NT_COMPARE(titles(client, target), titles(client, wanted));
    }

    // Plays a playlist of three songs and leaves its first one out of the queue.
    static std::string playShortened(JsonIpcClient &client, const RuntimeFixture &fx)
    {
        const std::string coreId = jStr(client.request("playlist-create",
            {{"name", "Evening"}, {"paths", Json::array({fx.track1Path, fx.track2Path, fx.track3Path})}}), "core_id");
        if (coreId.empty() || !jBool(client.request("playlist-play", {{"core_id", coreId}, {"index", 1}}), "ok")
            || !jBool(client.request("pause"), "ok")) return {};
        const auto rows = jArr(client.request("sync"), "tracks");
        if (rows.size() != 3) return {};
        return jBool(client.request("queue-remove", {{"occurrences", Json::array({jStr(rows.front(), "occurrence_id")})}}), "ok")
            ? coreId : std::string{};
    }

    static Json applyEveryChange(JsonIpcClient &client)
    {
        const Json diff = client.request("queue-playlist-diff");
        Json hunks = Json::array();
        for (const auto &entry : jArr(diff, "entries"))
            if (const auto id = jVal(entry, "hunk_id"); id.is_number() && jInt(entry, "hunk_id") > 0) hunks.push_back(id);
        return client.request("queue-playlist-edit-diff",
            {{"action", "apply"}, {"diff_token", jVal(diff, "diff_token")}, {"hunk_ids", std::move(hunks)}});
    }

    void refusedChangesKeepTheSongs()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seedSlice2Core());
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(scan(client));
        const std::string coreId = playShortened(client, fx);
        NT_VERIFY(!coreId.empty());
        const std::string before = titles(client, coreId);
        for (int added = 0; added < 8193;) {
            Json paths = Json::array();
            for (int i = 0; i < 1000 && added < 8193; ++i, ++added) paths.push_back(fx.track4Path);
            NT_VERIFY(jBool(client.request("queue-append", {{"paths", std::move(paths)}}), "ok"));
        }
        const Json saved = applyEveryChange(client);
        NT_COMPARE(jBool(saved, "ok"), false);
        NT_COMPARE(titles(client, coreId), before);
        NT_COMPARE(jStr(saved, "error"), "Too many playlist occurrences");
        // The changes still wait to be saved.
        NT_VERIFY(jBool(client.request("queue-playlist-diff"), "has_diff"));
    }

    void appliedChangesMatchTheQueue()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seedSlice2Core());
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(scan(client));
        const std::string coreId = playShortened(client, fx);
        NT_VERIFY(!coreId.empty());
        NT_VERIFY(jBool(client.request("queue-append", {{"paths", Json::array({fx.track4Path, fx.track1Path})}}), "ok"));
        const Json saved = applyEveryChange(client);
        NT_VERIFY2(jBool(saved, "ok"), jDump(saved).c_str());
        const std::string wanted = jStr(client.request("playlist-create", {{"name", "Wanted"},
            {"paths", Json::array({fx.track2Path, fx.track3Path, fx.track4Path, fx.track1Path})}}), "core_id");
        // The reply comes after the whole save, so nothing has to be waited for.
        NT_COMPARE(titles(client, coreId), titles(client, wanted));
        NT_COMPARE(jBool(client.request("queue-playlist-diff"), "has_diff"), false);
    }
};

NT_MAIN(PlaylistQueueSaveTest)
