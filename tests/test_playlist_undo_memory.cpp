#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

// The playlist undo steps that the player keeps in memory.
class PlaylistUndoMemoryTest final {
public:
    NT_SUITE(PlaylistUndoMemoryTest)
        NT_CASE(longPlaylistsKeepFewerSteps)
        NT_CASE(shortPlaylistsKeepFiftySteps)
    NT_END_SUITE()

private:
    struct Session {
        RuntimeFixture fx;
        std::int64_t playlist = 0;
        JsonIpcClient client;

        bool open(int rows)
        {
            if (!fx.seed()) return false;
            {
                PlaylistDatabase playlists("playlist-undo-memory");
                if (!playlists.open(joinPath(fx.dataDir, "playlists.sqlite"))) return false;
                playlist = playlists.createPlaylist("Long");
                std::vector<PlaylistItem> items(static_cast<std::size_t>(rows));
                for (int row = 0; row < rows; ++row) {
                    auto &item = items[static_cast<std::size_t>(row)];
                    item.titleSnapshot = "Title " + std::to_string(row);
                    item.artistSnapshot = "Artist";
                    item.status = PlaylistItemStatus::Pending;
                }
                if (playlists.appendItems(playlist, items).size() != items.size()) return false;
            }
            return fx.start() && client.connectTo(fx.socketPath);
        }
        bool comment(int step)
        {
            return jBool(client.request("playlist-edit-comment",
                {{"id", playlist}, {"comment", "Note " + std::to_string(step)}}), "ok");
        }
        int undoAll()
        {
            int steps = 0;
            while (jBool(client.request("playlist-undo", {{"id", playlist}}), "ok")) ++steps;
            return steps;
        }
    };

    void longPlaylistsKeepFewerSteps()
    {
        Session session;
        NT_VERIFY(session.open(5000));
        for (int step = 0; step < 30; ++step) NT_VERIFY(session.comment(step));
        // Ten steps of 5,000 rows, each before and after the edit.
        NT_COMPARE(session.undoAll(), 10);
    }

    void shortPlaylistsKeepFiftySteps()
    {
        Session session;
        NT_VERIFY(session.open(3));
        for (int step = 0; step < 60; ++step) NT_VERIFY(session.comment(step));
        NT_COMPARE(session.undoAll(), 50);
    }
};

NT_MAIN(PlaylistUndoMemoryTest)
