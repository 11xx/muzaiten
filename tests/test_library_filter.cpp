// The filters of the library lists through the real runtime, on both storages.

#include "test_runtime_ipc_v2_common.h"

#include <algorithm>
#include <string>
#include <vector>

using namespace ipc_v2_test;

class TestLibraryFilter final {
public:
    NT_SUITE(TestLibraryFilter)
        NT_CASE(findsWhatSearchFindsOnOlderStorage)
        NT_CASE(findsWhatSearchFindsOnCore)
    NT_END_SUITE()

    static int count(JsonIpcClient &client, const char *command, const std::string &filter)
    {
        const Json reply = client.request(std::string(command), {
            {std::string("filter"), filter}, {std::string("offset"), 0}, {std::string("limit"), 0}}, 15000);
        NT_VERIFY2(jBool(reply, std::string("ok")), std::string(jDump(reply)).c_str());
        return jInt(reply, std::string("total_count"), -1);
    }

    static void scan(JsonIpcClient &client)
    {
        const auto status = [&] { return client.request(std::string("library-scan-status")); };
        NT_VERIFY(nt::waitFor([&] { return !jBool(status(), std::string("scanning")); }, 15000));
        NT_VERIFY(jBool(client.request(std::string("library-scan-start")), std::string("started")));
        NT_VERIFY(nt::waitFor([&] {
            const auto now = status();
            return asObj(jVal(now, std::string("last_outcome"))).size() > 0 && jBool(now, std::string("idle"))
                && jInt(now, std::string("scan_pending_fill_count"), -1) == 0;
        }, 15000));
    }

    static void check(bool core)
    {
        RuntimeFixture fx;
        NT_VERIFY(core ? fx.seedCore(true) : fx.seed());
        NT_VERIFY(writeTaggedWav(joinPath(fx.mediaDir, std::string("B/1.wav")), "Jörð", "Björk Velmor", "Björk Velmor",
                                 "Silver Road", "2001", "1", 1510, 0x21));
        NT_VERIFY(writeTaggedWav(joinPath(fx.mediaDir, std::string("T/1.wav")), "夜", "東京", "東京", "Lamp", "2002", "1",
                                 1520, 0x22));
        NT_VERIFY(fx.start(core));
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        scan(client);

        for (const char *command : {"library-artists", "library-albums", "library-tracks"}) {
            // Accents, case and the order of words do not matter.
            NT_VERIFY2(count(client, command, "bjork") == 1, command);
            NT_VERIFY2(count(client, command, "VELMOR bjo") == 1, command);
            NT_VERIFY2(count(client, command, "björk velmor") == 1, command);
            NT_VERIFY2(count(client, command, "東京") == 1, command);
            NT_VERIFY2(count(client, command, "bjork nowhere") == 0, command);
        }
        // Words may come from different fields of one row.
        NT_COMPARE(count(client, "library-albums", "velmor silver"), 1);
        NT_COMPARE(count(client, "library-tracks", "road jord bjork"), 1);
        // Words of two rows never add up.
        NT_COMPARE(count(client, "library-tracks", "lamp velmor"), 0);
        // The short lists also know how a name in another script is read.
        NT_COMPARE(count(client, "library-artists", "tokyo"), 1);
        NT_COMPARE(count(client, "library-albums", "tokyo"), 1);
    }

    void findsWhatSearchFindsOnOlderStorage() { check(false); }
    void findsWhatSearchFindsOnCore() { check(true); }
};

NT_MAIN(TestLibraryFilter)
