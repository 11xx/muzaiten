#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

class CoreRadioExclusionsTest final {
public:
    NT_SUITE(CoreRadioExclusionsTest)
        NT_CASE(everyExclusionIsListedInStatusAndReplies)
    NT_END_SUITE()

    static bool lists(const Json &reply, const std::string &kind, const std::string &value)
    {
        for (const Json &row : jArr(reply, "exclusions")) {
            if (jStr(row, "kind") == kind && toLowerAscii(jStr(row, "value")) == toLowerAscii(value)) return true;
        }
        return false;
    }

    void everyExclusionIsListedInStatusAndReplies()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seedSlice2Core());
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request("library-scan-start"), "ok"));
        NT_VERIFY(nt::waitFor([&] {
            const Json scan = client.request("library-scan-status");
            return jBool(scan, "ok") && !jBool(scan, "running") && jVal(scan, "last_outcome").is_object();
        }, 15000));
        const auto exclude = [&](const char *kind, const std::string &value, bool remove = false) {
            const Json reply = client.request("taste-profile-exclude",
                {{"kind", kind}, {"value", value}, {"remove", remove}});
            NT_VERIFY2(jBool(reply, "ok"), jDump(reply).c_str());
            return reply;
        };

        const Json genre = exclude("genre", "Ambient");
        NT_VERIFY2(lists(genre, "genre", "Ambient"), jDump(genre).c_str());

        const Json track = exclude("track", fx.track1Path);
        NT_VERIFY2(lists(track, "track", fx.track1Path), jDump(track).c_str());
        NT_VERIFY(lists(track, "genre", "Ambient"));

        const Json artist = exclude("artist", "Artist Beta");
        NT_VERIFY(lists(artist, "artist", "Artist Beta"));
        NT_VERIFY(lists(artist, "genre", "Ambient"));
        NT_VERIFY(lists(artist, "track", fx.track1Path));

        const Json status = client.request("taste-profile-status");
        NT_VERIFY(lists(status, "genre", "Ambient"));
        NT_VERIFY(lists(status, "track", fx.track1Path));
        NT_VERIFY(lists(status, "artist", "Artist Beta"));

        const Json restored = exclude("track", fx.track1Path, true);
        NT_VERIFY(!lists(restored, "track", fx.track1Path));
        NT_VERIFY(lists(restored, "genre", "Ambient"));
    }
};

NT_MAIN(CoreRadioExclusionsTest)
