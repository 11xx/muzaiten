#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

class TestAdoptionRatingCount final {
public:
    NT_SUITE(TestAdoptionRatingCount)
        NT_CASE(statusCountsTheRatedSongs)
    NT_END_SUITE()

    void statusCountsTheRatedSongs()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));

        const auto before = client.request("legacy-adoption-status");
        NT_COMPARE(jInt(before, "track_count"), 3);
        NT_VERIFY2(jVal(before, "rating_count") == Json(0), jDump(before));

        for (const auto &path : {fx.track1Path, fx.track3Path}) {
            const auto rated = client.request("rate", {{"path", path}, {"rating", 80}});
            NT_VERIFY2(jBool(rated, "ok"), jDump(rated));
        }
        // The rating is written after the reply.
        NT_VERIFY2(nt::waitFor([&] {
            return jVal(client.request("legacy-adoption-status"), "rating_count") == Json(2);
        }, 5000), jDump(client.request("legacy-adoption-status")));
    }
};

NT_MAIN(TestAdoptionRatingCount)
