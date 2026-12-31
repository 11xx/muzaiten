#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

// Loading a stored playlist into the queue, including rows without a file.
class PlaylistQueueLoadTest final {
public:
    NT_SUITE(PlaylistQueueLoadTest)
        NT_CASE(unmatchedRowsKeepTheirPlace)
        NT_CASE(addingASongKeepsTheRowsWithoutAFile)
    NT_END_SUITE()

private:
    void unmatchedRowsKeepTheirPlace()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        std::int64_t playlistId = 0;
        {
            PlaylistDatabase playlists("playlist-queue-load");
            NT_VERIFY(playlists.open(joinPath(fx.dataDir, "playlists.sqlite")));
            playlistId = playlists.createPlaylist("Partly matched");
            NT_VERIFY(playlistId > 0);
            const auto add = [&](const std::string &path, const std::string &title) {
                PlaylistItem item;
                item.trackPath = path;
                item.titleSnapshot = title;
                item.status = path.empty() ? PlaylistItemStatus::Pending : PlaylistItemStatus::Matched;
                return playlists.addItem(playlistId, item) > 0;
            };
            NT_VERIFY(add(fx.track1Path, "Café Sunrise"));
            NT_VERIFY(add({}, "Never found"));
            NT_VERIFY(add(fx.track2Path, "Midnight Echo"));
            NT_VERIFY(add(fx.track3Path, "Neon Drift"));
        }
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));

        const Json loaded = client.request("queue-playlist-sync",
            {{"direction", "playlist_to_queue"}, {"playlist_id", playlistId}});
        NT_VERIFY2(jBool(loaded, "ok"), jDump(loaded).c_str());
        const Json queue = client.request("queue");
        std::vector<std::string> paths;
        for (const auto &track : jArr(queue, "tracks")) paths.push_back(jStr(track, "path"));
        NT_COMPARE(joinVec(paths, "\n"), joinVec({fx.track1Path, fx.track2Path, fx.track3Path}, "\n"));
        NT_COMPARE(jInt(loaded, "track_count"), 3);

        // Every queued song still belongs to its own playlist row.
        const Json diff = client.request("queue-playlist-diff");
        NT_VERIFY2(jBool(diff, "ok"), jDump(diff).c_str());
        NT_COMPARE(jInt(diff, "added_count"), 0);
        NT_COMPARE(jInt(diff, "moved_count"), 0);
    }

    void addingASongKeepsTheRowsWithoutAFile()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        const std::string store = joinPath(fx.dataDir, "playlists.sqlite");
        std::int64_t playlistId = 0;
        {
            PlaylistDatabase playlists("playlist-queue-pending");
            NT_VERIFY(playlists.open(store));
            playlistId = playlists.createPlaylist("Partly matched");
            for (const auto &[path, title] : {std::pair{fx.track1Path, "One"}, std::pair{std::string(), "Never found"},
                                              std::pair{fx.track2Path, "Two"}, std::pair{std::string(), "Not yet found"}}) {
                PlaylistItem item;
                item.trackPath = path;
                item.titleSnapshot = title;
                item.status = path.empty() ? PlaylistItemStatus::Pending : PlaylistItemStatus::Matched;
                NT_VERIFY(playlists.addItem(playlistId, item) > 0);
            }
        }
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request("queue-playlist-sync",
            {{"direction", "playlist_to_queue"}, {"playlist_id", playlistId}}), "ok"));
        NT_VERIFY(jBool(client.request("queue-append", {{"paths", Json::array({fx.track3Path})}}), "ok"));

        const auto apply = [&](const std::string &op) {
            const Json diff = client.request("queue-playlist-diff");
            Json hunks = Json::array();
            for (const auto &entry : jArr(diff, "entries"))
                if (jStr(entry, "op") == op) hunks.push_back(jVal(entry, "hunk_id"));
            NT_VERIFY2(hunks.size() == 1, jDump(diff).c_str());
            const Json saved = client.request("queue-playlist-edit-diff",
                {{"action", "apply"}, {"diff_token", jVal(diff, "diff_token")}, {"hunk_ids", std::move(hunks)}});
            NT_VERIFY2(jBool(saved, "ok"), jDump(saved).c_str());
        };
        const auto stored = [&] {
            PlaylistDatabase playlists("playlist-queue-pending-check");
            NT_VERIFY(playlists.open(store));
            std::vector<std::string> rows;
            for (const auto &item : playlists.items(playlistId))
                rows.push_back(item.trackPath.empty() ? item.titleSnapshot
                                                      : std::filesystem::path(item.trackPath).filename().string());
            return joinVec(rows, ", ");
        };
        const auto file = [](const std::string &path) { return std::filesystem::path(path).filename().string(); };
        // Only the new song was chosen, so the songs that wait for a file stay.
        apply("add");
        NT_COMPARE(stored(), joinVec({file(fx.track1Path), "Never found", file(fx.track2Path), "Not yet found",
                                      file(fx.track3Path)}, ", "));
        // They never were in the queue, so the review has no removal of them. The playlist itself does.
        NT_COMPARE(jBool(client.request("queue-playlist-diff"), "has_diff"), false);
        const Json row = jArr(client.request("playlist-tracks", {{"id", playlistId}}), "items").at(1);
        NT_VERIFY(jBool(client.request("playlist-remove-items",
            {{"id", playlistId}, {"item_ids", Json::array({jVal(row, "item_id")})}}), "ok"));
        NT_COMPARE(stored(), joinVec({file(fx.track1Path), file(fx.track2Path), "Not yet found", file(fx.track3Path)}, ", "));
    }
};

NT_MAIN(PlaylistQueueLoadTest)
