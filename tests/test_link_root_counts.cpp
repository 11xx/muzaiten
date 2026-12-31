#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

class TestLinkRootCounts final {
public:
    NT_SUITE(TestLinkRootCounts)
        NT_CASE(eachLinkCountsTheSongsUnderItsOldFolder)
    NT_END_SUITE()

    void eachLinkCountsTheSongsUnderItsOldFolder()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));

        const std::string twoSongs = joinPath(fx.mediaDir, "ArtistAlpha");
        const std::string noSongs = "/elsewhere/music";
        for (const auto &prefix : {twoSongs, noSongs}) {
            const auto applied = client.request("library-link-roots-apply",
                {{"old_prefix", prefix}, {"new_prefix", fx.album2Dir}});
            NT_VERIFY2(jBool(applied, "ok"), jDump(applied));
            // The notice after linking and the table state the same number.
            NT_COMPARE(jInt(applied, "updated_count"), prefix == twoSongs ? 2 : 0);
        }

        const auto links = jArr(client.request("library-link-roots-list"), "link_roots");
        NT_COMPARE(links.size(), std::size_t{2});
        for (const auto &link : links) {
            const auto row = asObj(link);
            const int expected = jStr(row, "old_prefix") == twoSongs ? 2 : 0;
            NT_VERIFY2(jVal(row, "affected_tracks") == Json(expected), jDump(row));
        }
    }
};

NT_MAIN(TestLinkRootCounts)
