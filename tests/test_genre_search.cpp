// The genre: term of Search through the real runtime, on both storages, with a
// new index and with the stored one after a restart.

#include "test_runtime_ipc_v2_common.h"

#include <string>

using namespace ipc_v2_test;

class TestGenreSearch final {
public:
    NT_SUITE(TestGenreSearch)
        NT_CASE(findsGenresOnOlderStorage)
        NT_CASE(findsGenresOnCore)
    NT_END_SUITE()

    static int count(JsonIpcClient &client, const std::string &query)
    {
        const Json reply = client.request(std::string("search-query"), {{std::string("query"), query}}, 15000);
        NT_VERIFY2(jBool(reply, std::string("ok")), std::string(jDump(reply)).c_str());
        return jInt(reply, std::string("total_matches"), -1);
    }

    static void checkQueries(JsonIpcClient &client)
    {
        NT_COMPARE(count(client, "velmor"), 3);
        NT_COMPARE(count(client, "genre:rock"), 2);
        NT_COMPARE(count(client, "g:ROCK"), 2);
        // Anchors and quotes apply to each genre of a song.
        NT_COMPARE(count(client, "^genre:rock$"), 1);
        NT_COMPARE(count(client, "genre:\"progressive rock\""), 1);
        NT_COMPARE(count(client, "^genre:jazz"), 1);
        // Accents do not matter, and terms combine as usual.
        NT_COMPARE(count(client, "genre:electronique"), 1);
        NT_COMPARE(count(client, "velmor !genre:rock"), 1);
        NT_COMPARE(count(client, "genre:jazz | genre:electronique velmor"), 2);
        NT_COMPARE(count(client, "genre:river"), 0);
        // A plain word does not look at genres.
        NT_COMPARE(count(client, "progressive"), 0);
    }

    static void check(bool core)
    {
        RuntimeFixture fx;
        NT_VERIFY(core ? fx.seedCore(true) : fx.seed());
        const auto write = [&](const char *path, const char *title, const char *genre, int seed) {
            return writeTaggedWav(joinPath(fx.mediaDir, std::string(path)), title, "Velmor", "Velmor", "Silver Road", "2001",
                                  "1", 1500 + seed * 10, static_cast<std::uint8_t>(0x20 + seed), genre);
        };
        NT_VERIFY(write("S/1.wav", "River", "Rock; Jazz", 1));
        NT_VERIFY(write("S/2.wav", "Lamp", "Progressive Rock", 2));
        NT_VERIFY(write("S/3.wav", "Stone", "Électronique", 3));
        for (const bool stored : {false, true}) {
            NT_VERIFY(fx.start(core));
            JsonIpcClient client;
            NT_VERIFY(client.connectTo(fx.socketPath));
            const auto status = [&] { return client.request(std::string("library-scan-status")); };
            if (!stored) {
                NT_VERIFY(nt::waitFor([&] { return !jBool(status(), std::string("scanning")); }, 15000));
                NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("started")));
                NT_VERIFY(nt::waitFor([&] {
                    const auto now = status();
                    return asObj(jVal(now, std::string("last_outcome"))).size() > 0 && jBool(now, std::string("idle"))
                        && jInt(now, std::string("scan_pending_fill_count"), -1) == 0;
                }, 15000));
            }
            NT_VERIFY(nt::waitFor([&] { return count(client, "velmor") == 3; }, 15000));
            checkQueries(client);
            client.close();
            fx.stop();
        }
    }

    void findsGenresOnOlderStorage() { check(false); }
    void findsGenresOnCore() { check(true); }
};

NT_MAIN(TestGenreSearch)
