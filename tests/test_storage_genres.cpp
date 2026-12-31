// Several genres in one tag, through the real runtime on both storages.

#include "test_runtime_ipc_v2_common.h"

#include <algorithm>
#include <string>
#include <vector>

using namespace ipc_v2_test;

class TestStorageGenres final {
public:
    NT_SUITE(TestStorageGenres)
        NT_CASE(splitsATagOnOlderStorage)
        NT_CASE(splitsATagOnCore)
    NT_END_SUITE()

    static void check(bool core)
    {
        RuntimeFixture fx;
        NT_VERIFY(core ? fx.seedCore(true) : fx.seed());
        const auto write = [&](const char *name, const char *genre, int seed) {
            const std::string path = joinPath(fx.mediaDir, std::string(name));
            return writeTaggedWav(path, name, "Velmor", "Velmor", "Silver Road", "2001", "1", 1500 + seed * 10,
                                  static_cast<std::uint8_t>(0x20 + seed), genre) ? path : std::string();
        };
        const std::string both = write("S/1.wav", "Zeuhl; Drift", 1);
        const std::string slash = write("S/2.wav", "Drum & Bass/Jungle", 2);
        const std::string one = write("S/3.wav", "drift", 3);
        NT_VERIFY(!both.empty() && !slash.empty() && !one.empty());

        NT_VERIFY(fx.start(core));
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        const auto status = [&] { return client.request(std::string("library-scan-status")); };
        NT_VERIFY(nt::waitFor([&] { return !jBool(status(), std::string("scanning")); }, 15000));
        NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("started")));
        NT_VERIFY(nt::waitFor([&] {
            const auto now = status();
            return asObj(jVal(now, std::string("last_outcome"))).size() > 0 && jBool(now, std::string("idle"))
                && jInt(now, std::string("scan_pending_fill_count"), -1) == 0;
        }, 15000));

        const auto groups = [&] {
            std::vector<std::string> names;
            const Json reply = client.request(std::string("library-artists"), {{"group_mode", "genre"}}, 15000);
            for (const auto &group : jArr(reply, std::string("artists"))) names.push_back(jStr(group, std::string("name")));
            std::ranges::sort(names);
            // The fixture brings songs of its own.
            for (const char *other : {"Ambient", "Electronic", "Unknown genre"}) std::erase(names, other);
            return names;
        };
        NT_VERIFY(nt::waitFor([&] { return groups().size() >= 3; }, 15000));
        std::vector<std::string> listed = groups();
        // The two songs spell this genre differently, and either spelling can name the group.
        std::ranges::replace(listed, std::string("drift"), std::string("Drift"));
        std::ranges::sort(listed);
        NT_COMPARE(listed, (std::vector<std::string>{"Drift", "Drum & Bass", "Jungle", "Zeuhl"}));

        const auto details = [&](const std::string &path) {
            const Json reply = client.request(std::string("library-track-details"), {{"path", path}}, 15000);
            std::vector<std::string> genres;
            for (const auto &genre : jArr(reply, std::string("genres"))) genres.push_back(genre.get<std::string>());
            return genres;
        };
        NT_COMPARE(details(both), (std::vector<std::string>{"Drift", "Zeuhl"}));
        NT_COMPARE(details(slash), (std::vector<std::string>{"Drum & Bass", "Jungle"}));
        NT_COMPARE(details(one), (std::vector<std::string>{"drift"}));
        client.close();
        fx.stop();
    }

    void splitsATagOnOlderStorage() { check(false); }
    void splitsATagOnCore() { check(true); }
};

NT_MAIN(TestStorageGenres)
