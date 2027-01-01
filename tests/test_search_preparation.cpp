#include "test_runtime_ipc_v2_common.h"

#include <filesystem>
#include <fstream>
#include <string>

using namespace ipc_v2_test;

namespace {

// Read calls of the player so far.
int reads(RuntimeFixture &fx)
{
    std::ifstream io("/proc/" + std::to_string(fx.process.pid()) + "/io");
    std::string name;
    int value = 0;
    while (io >> name >> value)
        if (name == "syscr:") return value;
    return -1;
}

// Waits until the player has read next to nothing for a while.
int settled(RuntimeFixture &fx)
{
    int before = -100;
    NT_VERIFY(nt::waitFor([&] {
        const int now = reads(fx);
        const bool still = now - before < 4;
        before = now;
        nt::wait(400);
        return still;
    }, 20000));
    return before;
}

struct Cost {
    int prepared = 0;
    int search = 0;
    bool built = false;
};

} // namespace

class TestSearchPreparation final {
public:
    NT_SUITE(TestSearchPreparation)
        NT_CASE(firstSearchFindsTheIndexOpen)
        NT_CASE(firstSearchLeavesOutADisabledFolder)
        NT_CASE(firstSearchFindsAnMpdImport)
    NT_END_SUITE()

    // The first search after the library was shown, with and without the
    // preparation. Neither builds a second list. After a rating the search
    // writes it into the stored list, as it does without the preparation.
    void firstSearchFindsTheIndexOpen()
    {
        const auto plain = firstSearch("600000", false);
        const auto prepared = firstSearch("0", false);
        (void)firstSearch("0", true);
        NT_VERIFY(!plain.built);
        NT_VERIFY(!prepared.built);
        NT_VERIFY2(plain.search > prepared.search,
            std::to_string(plain.search) + " reads unprepared, " + std::to_string(prepared.search) + " prepared");
        NT_VERIFY(prepared.prepared > plain.prepared);
    }

    // Each change comes after the preparation and right before the first search.
    void firstSearchLeavesOutADisabledFolder()
    {
        RuntimeFixture fx;
        JsonIpcClient client;
        browse(fx, client);
        const auto roots = jArr(client.request("library-roots-list"), "roots");
        NT_COMPARE(roots.size(), std::size_t{1});
        NT_VERIFY(jBool(client.request("library-roots-add",
            {{"id", jInt(asObj(roots.at(0)), "id")}, {"path", fx.mediaDir}, {"library_enabled", false}}), "ok"));
        NT_COMPARE(found(client, "Aurora"), 0);
    }

    void firstSearchFindsAnMpdImport()
    {
        OwnedTcpServer mpd;
        NT_VERIFY(mpd.listen());
        mpd.onNewConnection([&] {
            auto *socket = mpd.nextPendingConnection();
            socket->write("OK MPD 0.24.0\n");
            socket->onReadyRead([socket] {
                while (socket->canReadLine()) {
                    (void)socket->readLine();
                    socket->write("file: Elsewhere/01-zephyr.wav\nTitle: Zephyrine\nArtist: Far Away\nOK\n");
                }
            });
        });
        RuntimeFixture fx;
        JsonIpcClient client;
        browse(fx, client);
        NT_VERIFY(jBool(client.request("library-mpd", {{"action", "settings"}, {"host", "127.0.0.1"},
            {"port", mpd.serverPort()}, {"music_directory", fx.mediaDir}}), "ok"));
        NT_VERIFY(jBool(client.request("library-mpd", {{"action", "import"}}), "ok"));
        NT_VERIFY(nt::waitFor([&] { return jStr(client.request("library-mpd"), "message").contains("Imported 1"); }, 8000));
        NT_COMPARE(found(client, "Zephyrine"), 1);
    }

private:
    static int found(JsonIpcClient &client, const char *query)
    {
        const auto reply = client.request("search-query", {{"query", query}, {"limit", 10}}, 15000);
        NT_VERIFY2(jBool(reply, "ok"), jDump(reply));
        return jInt(reply, "total_matches");
    }

    // Scans, shows the library and waits until the index is warm.
    static void browse(RuntimeFixture &fx, JsonIpcClient &client)
    {
        ::setenv("MZT_SEARCH_PREPARE_MS", "0", 1);
        NT_VERIFY(fx.seedCore(true));
        NT_VERIFY(fx.start(true));
        ::unsetenv("MZT_SEARCH_PREPARE_MS");
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request("library-scan-start"), "ok"));
        NT_VERIFY(nt::waitFor([&] {
            const auto status = client.request("library-scan-status");
            return !jBool(status, "running") && jVal(status, "last_outcome").is_object();
        }, 15000));
        (void)settled(fx);
        NT_VERIFY(jBool(client.request("library-artists", {{"limit", 10}}), "ok"));
        (void)settled(fx);
    }

    // When the list of the library was last written.
    static std::filesystem::file_time_type storedList(RuntimeFixture &fx)
    {
        for (const auto &entry : std::filesystem::recursive_directory_iterator(fx.tempDir.pathString())) {
            const auto name = entry.path().filename().string();
            if (name.starts_with("catalogue-") && name.ends_with(".idx")) return entry.last_write_time();
        }
        NT_VERIFY2(false, "The library list is not stored");
        return {};
    }

    static Cost firstSearch(const char *delay, bool rateBefore)
    {
        ::setenv("MZT_SEARCH_PREPARE_MS", delay, 1);
        Cost cost;
        RuntimeFixture fx;
        NT_VERIFY(fx.seedCore(true));
        NT_VERIFY(fx.start(true));
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request("library-scan-start"), "ok"));
        NT_VERIFY(nt::waitFor([&] {
            const auto status = client.request("library-scan-status");
            return !jBool(status, "running") && jVal(status, "last_outcome").is_object();
        }, 15000));
        const int before = settled(fx);
        NT_VERIFY(jBool(client.request("library-artists", {{"limit", 10}}), "ok"));
        cost.prepared = settled(fx) - before;
        if (rateBefore) {
            NT_VERIFY(jBool(client.request("rate", {{"path", fx.track1Path}, {"rating", 80}}), "ok"));
            (void)settled(fx);
        }
        const auto list = storedList(fx);
        const int first = reads(fx);
        const auto reply = client.request("search-query", {{"query", "Aurora"}, {"limit", 10}}, 15000);
        cost.search = reads(fx) - first;
        cost.built = storedList(fx) != list;
        NT_VERIFY2(jBool(reply, "ok"), jDump(reply));
        NT_VERIFY(jInt(reply, "total_matches") > 0);
        if (rateBefore) {
            bool shown = false;
            for (const auto &hit : jArr(reply, "results")) {
                const auto track = jObj(asObj(hit), "track");
                if (jStr(track, "path") == fx.track1Path) shown = jInt(track, "effective_rating") == 80;
            }
            NT_VERIFY2(shown, jDump(reply));
        }
        ::unsetenv("MZT_SEARCH_PREPARE_MS");
        return cost;
    }
};

NT_MAIN(TestSearchPreparation)
