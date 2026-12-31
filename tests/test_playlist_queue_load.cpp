#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

// Loading a stored playlist into the queue, including rows without a file.
class PlaylistQueueLoadTest final {
public:
    NT_SUITE(PlaylistQueueLoadTest)
        NT_CASE(unmatchedRowsKeepTheirPlace)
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
};

NT_MAIN(PlaylistQueueLoadTest)
