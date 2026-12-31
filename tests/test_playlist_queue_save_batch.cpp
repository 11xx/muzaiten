#include "test_runtime_ipc_v2_common.h"

#include "native/SqliteDb.h"

using namespace ipc_v2_test;

// Saving the queue over a playlist of the older storage.
class PlaylistQueueSaveBatchTest final {
public:
    NT_SUITE(PlaylistQueueSaveBatchTest)
        NT_CASE(failedSaveChangesNothing)
        NT_CASE(savedPlaylistMatchesTheQueue)
        NT_CASE(failedSaveOfItsOwnQueueChangesNothing)
    NT_END_SUITE()

private:
    struct Session {
        RuntimeFixture fx;
        std::int64_t playlist = 0;
        JsonIpcClient client;

        // The playlist holds songs 1, 2 and 1 again. The queue holds 3, 1 and 3 again.
        bool open(bool refuseRemovals)
        {
            if (!fx.seed()) return false;
            const std::string path = joinPath(fx.dataDir, "playlists.sqlite");
            {
                PlaylistDatabase playlists("playlist-queue-save-batch");
                if (!playlists.open(path)) return false;
                playlist = playlists.createPlaylist("Evening");
                for (const auto &song : {fx.track1Path, fx.track2Path, fx.track1Path}) {
                    PlaylistItem item;
                    item.trackPath = song;
                    item.titleSnapshot = song;
                    if (playlists.addItem(playlist, item) <= 0) return false;
                }
            }
            if (refuseRemovals) {
                auto db = muzaiten::native::SqliteDb::open(path);
                if (!db || !db->exec("CREATE TRIGGER refuse BEFORE DELETE ON playlist_items "
                                     "BEGIN SELECT RAISE(ABORT, 'removal refused'); END;")) return false;
            }
            return fx.start() && client.connectTo(fx.socketPath)
                && jBool(client.request("queue-append",
                    {{"paths", Json::array({fx.track3Path, fx.track1Path, fx.track3Path})}}), "ok");
        }
        Json save()
        {
            return client.request("queue-playlist-sync",
                {{"direction", "queue_to_playlist"}, {"playlist_id", playlist}});
        }
        std::string songs()
        {
            PlaylistDatabase playlists("playlist-queue-save-batch-check");
            if (!playlists.open(joinPath(fx.dataDir, "playlists.sqlite"))) return "unreadable";
            std::vector<std::string> out;
            for (const auto &item : playlists.items(playlist))
                out.push_back(std::to_string(item.ordinal) + ' ' + std::filesystem::path(item.trackPath).filename().string());
            return joinVec(out, ", ");
        }
    };

    void failedSaveChangesNothing()
    {
        Session session;
        NT_VERIFY(session.open(/*refuseRemovals=*/true));
        const std::string before = session.songs();
        const Json saved = session.save();
        NT_COMPARE(jBool(saved, "ok"), false);
        NT_VERIFY2(jStr(saved, "error").find("removal refused") != std::string::npos, jDump(saved).c_str());
        NT_COMPARE(session.songs(), before);
    }

    void savedPlaylistMatchesTheQueue()
    {
        Session session;
        NT_VERIFY(session.open(/*refuseRemovals=*/false));
        const Json saved = session.save();
        NT_VERIFY2(jBool(saved, "ok"), jDump(saved).c_str());
        NT_COMPARE(session.songs(), "0 01-neon-drift.wav, 1 01-cafe-sunrise.wav, 2 01-neon-drift.wav");
    }

    void failedSaveOfItsOwnQueueChangesNothing()
    {
        Session session;
        NT_VERIFY(session.open(/*refuseRemovals=*/true));
        auto &client = session.client;
        NT_VERIFY(jBool(client.request("playlist-play", {{"id", session.playlist}, {"index", 1}}), "ok"));
        NT_VERIFY(jBool(client.request("pause"), "ok"));
        const auto rows = jArr(client.request("sync"), "tracks");
        NT_COMPARE(rows.size(), std::size_t{3});
        NT_VERIFY(jBool(client.request("queue-remove",
            {{"occurrences", Json::array({jStr(rows.front(), "occurrence_id")})}}), "ok"));
        NT_VERIFY(jBool(client.request("queue-append", {{"paths", Json::array({session.fx.track3Path})}}), "ok"));
        const std::string before = session.songs();
        const Json saved = session.save();
        NT_COMPARE(jBool(saved, "ok"), false);
        NT_COMPARE(session.songs(), before);
        // The playlist can still be changed afterwards.
        NT_VERIFY(jBool(client.request("playlist-rename", {{"id", session.playlist}, {"name", "Later"}}), "ok"));
    }
};

NT_MAIN(PlaylistQueueSaveBatchTest)
