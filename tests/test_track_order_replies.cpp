#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

class TrackOrderRepliesTest final {
public:
    NT_SUITE(TrackOrderRepliesTest)
        NT_CASE(repliesDoNotDependOnEarlierRequests)
    NT_END_SUITE()

    // The player remembers the order of recent listings. A listing that differs
    // in one part of the request has to get an order of its own.
    void repliesDoNotDependOnEarlierRequests()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        {
            Database db("seed-order");
            NT_VERIFY(db.open(joinPath(fx.dataDir, "library.sqlite")));
            for (int i = 0; i < 24; ++i) NT_VERIFY2(db.upsertTrack(song(fx, i)), db.lastError());
            // Listed by a scan, with tags still to be read.
            NT_VERIFY2(db.insertEnumeratedPlaceholders({song(fx, 24)}), db.lastError());
            SettingsStore state(joinPath(fx.stateDir, "state.sqlite"));
            NT_VERIFY(state.isOpen() && state.setSetting("scan.fillPaused", "1"));
        }
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));

        const auto listing = [&](const Json &request) {
            const Json page = client.request("library-tracks", request);
            std::string text = std::to_string(jInt(page, "total_count"));
            for (const Json &row : jArr(page, "tracks")) text += "\n" + jStr(row, "path");
            return text;
        };
        const Json plain{{"filter", "Zuvo"}, {"sort", "title"}, {"dir", "asc"}, {"show_placeholders", false}};
        const std::vector<std::pair<std::string, Json>> changes{
            {"artist", "Zuvo 1"}, {"albums", Json::array({"Onelo 2"})}, {"filter", "Zuvo 2"}, {"sort", "duration"},
            {"dir", "desc"}, {"show_placeholders", true}, {"group_mode", "track_artist"}, {"offset", 3}, {"limit", 5}};
        // More listings than are remembered, so that the next one is new.
        const auto forget = [&] {
            for (const char *filter : {"a", "b", "c", "d", "e", "f"}) listing({{"filter", filter}});
        };
        for (const auto &[name, value] : changes) {
            Json changed = plain;
            changed[name] = value;
            forget();
            const std::string alone = listing(changed);
            forget();
            const std::string before = listing(plain);
            NT_VERIFY2(before.starts_with("24\n"), before);
            NT_COMPARE(listing(changed), alone);
            forget();
            listing(changed);
            NT_COMPARE(listing(plain), before);
        }
    }

private:
    static Track song(const RuntimeFixture &fx, int number)
    {
        Track track;
        track.artistName = track.albumArtistName = "Zuvo " + std::to_string(number % 3);
        track.albumTitle = "Onelo " + std::to_string(number % 4);
        track.title = "Mira " + std::to_string(number * 7 % 25);
        track.trackNumber = number;
        track.durationMs = number * 11 % 25 * 1000;
        track.fileSize = track.fileMtime = 1;
        track.parentDir = joinPath(fx.mediaDir, track.artistName + "/" + track.albumTitle);
        track.filename = std::to_string(number) + ".wav";
        track.path = joinPath(track.parentDir, track.filename);
        NT_VERIFY(mkpath(track.parentDir) && writeSilentWav(track.path, 500));
        return track;
    }
};

NT_MAIN(TrackOrderRepliesTest)
