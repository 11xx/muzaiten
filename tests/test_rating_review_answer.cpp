#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

// Answers a waiting rating with exactly what the reply said about it.
class RatingReviewAnswerTest final {
public:
    NT_SUITE(RatingReviewAnswerTest)
        NT_CASE(aWaitingRatingCanBeDismissed)
    NT_END_SUITE()

private:
    void aWaitingRatingCanBeDismissed()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seedSlice2Core());
        NT_VERIFY(fx.start());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request("library-scan-start"), "started"));
        NT_VERIFY(nt::waitFor([&] { return jBool(client.request("library-scan-status"), "idle"); }, 20000));
        const Json rated = client.request("rate", {{"path", fx.track1Path}, {"rating", 60}});
        NT_VERIFY2(jBool(rated, "ok"), jDump(rated).c_str());
        Json waiting;
        NT_VERIFY(nt::waitFor([&] {
            const auto items = jArr(client.request("rating-review-list"), "items");
            if (items.empty()) return false;
            waiting = items.front();
            return jBool(waiting, "can_keep_file");
        }, 10000));
        const Json answered = client.request("rating-review-resolve",
            {{"action", "keep_file"}, {"review_token", jVal(waiting, "review_token")}});
        NT_VERIFY2(jBool(answered, "resolved"), jDump(answered).c_str());
        const auto left = client.request("rating-review-list");
        for (const auto &item : jArr(left, "items")) NT_VERIFY2(!jBool(item, "can_keep_file"), jDump(item).c_str());
    }
};

NT_MAIN(RatingReviewAnswerTest)
