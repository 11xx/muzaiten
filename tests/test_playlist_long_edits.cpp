#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

// Editing long playlists of the older storage. The player does this work between
// the listener's own commands, so an edit that takes seconds stops the controls.
class PlaylistLongEditsTest final {
public:
    NT_SUITE(PlaylistLongEditsTest)
        NT_CASE(removingManySongsIsQuick)
    NT_END_SUITE()

private:
    void removingManySongsIsQuick()
    {
        constexpr std::size_t kRows = 8000;
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        std::int64_t playlist = 0;
        std::vector<std::int64_t> ids;
        {
            PlaylistDatabase playlists("playlist-long-edits");
            NT_VERIFY(playlists.open(joinPath(fx.dataDir, "playlists.sqlite")));
            playlist = playlists.createPlaylist("Long");
            std::vector<PlaylistItem> items(kRows);
            for (std::size_t row = 0; row < kRows; ++row) {
                items[row].titleSnapshot = std::to_string(row);
                items[row].artistSnapshot = "Artist";
                items[row].status = PlaylistItemStatus::Pending;
            }
            ids = playlists.appendItems(playlist, items);
            NT_COMPARE(ids.size(), kRows);
        }
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));

        // The client waits eight seconds for an answer.
        Json odd = Json::array();
        for (std::size_t row = 1; row < kRows; row += 2) odd.push_back(ids[row]);
        const Json removed = client.request("playlist-remove-items", {{"id", playlist}, {"item_ids", odd}});
        NT_VERIFY2(jBool(removed, "ok"), jDump(removed).c_str());
        NT_COMPARE(jInt(removed, "removed"), static_cast<int>(kRows / 2));

        const auto check = [&](std::size_t count, std::size_t step) {
            PlaylistDatabase playlists("playlist-long-edits-check");
            if (!playlists.open(joinPath(fx.dataDir, "playlists.sqlite"))) return false;
            const auto items = playlists.items(playlist);
            if (items.size() != count) return false;
            for (std::size_t row = 0; row < items.size(); ++row)
                if (items[row].ordinal != static_cast<int>(row) || items[row].titleSnapshot != std::to_string(row * step))
                    return false;
            return true;
        };
        NT_VERIFY(check(kRows / 2, 2));
        const Json undone = client.request("playlist-undo", {{"id", playlist}});
        NT_VERIFY2(jBool(undone, "ok"), jDump(undone).c_str());
        NT_VERIFY(check(kRows, 1));
    }
};

NT_MAIN(PlaylistLongEditsTest)
