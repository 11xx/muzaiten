#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

class TestGuessedMetadataSetting final {
public:
    NT_SUITE(TestGuessedMetadataSetting)
        NT_CASE(settingShowsAndHidesGuessedSongs)
    NT_END_SUITE()

    void settingShowsAndHidesGuessedSongs()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        {
            // A song that a scan has listed, with names guessed from its path and
            // its tags still to be read.
            Track guessed;
            guessed.parentDir = joinPath(fx.mediaDir, "Guessed Artist/Guessed Album");
            guessed.filename = "01 Guessed Song.wav";
            guessed.path = joinPath(guessed.parentDir, guessed.filename);
            guessed.title = "Guessed Song";
            guessed.artistName = "Guessed Artist";
            guessed.albumArtistName = "Guessed Artist";
            guessed.albumTitle = "Guessed Album";
            guessed.trackNumber = 1;
            guessed.fileSize = 1;
            guessed.fileMtime = 1;
            NT_VERIFY(mkpath(guessed.parentDir) && writeSilentWav(guessed.path, 500));
            Database db("seed-guessed");
            NT_VERIFY(db.open(joinPath(fx.dataDir, "library.sqlite")));
            NT_VERIFY2(db.insertEnumeratedPlaceholders({guessed}), db.lastError());
            // A paused scan keeps the song in this state.
            SettingsStore state(joinPath(fx.stateDir, "state.sqlite"));
            NT_VERIFY(state.isOpen() && state.setSetting("scan.fillPaused", "1"));
        }
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request("subscribe", {{"domains", Json::array({"library"})}}), "subscribed"));

        const auto counts = [&] {
            std::string text;
            for (const char *page : {"library-artists", "library-albums", "library-tracks"}) {
                text += std::to_string(jInt(client.request(page, {{"filter", "Guessed"}}), "total_count"));
            }
            return text;
        };
        const auto show = [&](bool value) {
            client.clearEvents();
            NT_VERIFY(jBool(client.request("library-scan-config", {{"show_placeholders", value}}), "ok"));
        };
        // The desktop reads the library again only for this key.
        const auto refreshed = [&] {
            return client.waitForEvent([](const Json &event) {
                return jArrContains(jArr(event, "changed_keys"), std::string("library"));
            }, 2000);
        };

        NT_COMPARE(counts(), std::string("000"));
        show(true);
        NT_COMPARE(counts(), std::string("111"));
        NT_VERIFY2(refreshed(), "Nothing told the desktop to read the library again");
        show(false);
        NT_COMPARE(counts(), std::string("000"));
        NT_VERIFY2(refreshed(), "Nothing told the desktop to read the library again");
    }
};

NT_MAIN(TestGuessedMetadataSetting)
