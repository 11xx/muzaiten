#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

// Status stops naming a cover that the playing song no longer has.
class RuntimeRemovedCoverTest final {
public:
    NT_SUITE(RuntimeRemovedCoverTest)
        NT_CASE(statusForgetsRemovedCover)
    NT_END_SUITE()

    void statusForgetsRemovedCover();
};

void RuntimeRemovedCoverTest::statusForgetsRemovedCover()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seed());
    NT_VERIFY(fx.start());
    JsonIpcClient client;
    NT_VERIFY(client.connectTo(fx.socketPath));
    NT_VERIFY(jBool(client.request("hello", {{"client_id", "removed-cover"}}), "ok"));
    NT_VERIFY(jBool(client.request("queue-replace", {
        {"paths", Json::array({fx.track1Path})}, {"index", 0}, {"play", false},
    }), "ok"));
    NT_VERIFY(jBool(client.request("queue-jump", {{"index", 0}}), "ok"));
    NT_VERIFY(nt::waitFor([&] {
        return jStr(jObj(client.request("status"), "file"), "path") == fx.track1Path;
    }, 5000));

    // Returns the settled answer for the playing song's cover.
    const auto currentCover = [&] {
        Json settled = Json::object();
        const auto pick = [&](const Json &items) {
            for (const auto &value : items) {
                const Json item = asObj(value);
                if (jStr(item, "key") == "current" && jStr(item, "status") != "pending") settled = item;
            }
            return !settled.empty();
        };
        client.clearEvents();
        const Json reply = client.request("artwork-sync", {
            {"idle_ms", 250},
            {"items", Json::array({Json{{"key", "current"}, {"source", "current"}, {"tier", 256}}})},
        });
        if (!pick(jArr(reply, "results"))) {
            client.waitForEvent([&](const Json &event) {
                return jStr(event, "type") == "artwork-ready" && pick(jArr(event, "items"));
            }, 5000);
        }
        return settled;
    };

    const Json shown = currentCover();
    NT_COMPARE(jStr(shown, "status"), std::string("ready"));
    const Json before = client.request("status");
    NT_COMPARE(jStr(before, "artwork_path"), jStr(shown, "path"));

    NT_VERIFY(removeFile(joinPath(fx.album1Dir, "cover.png")));
    NT_VERIFY(nt::waitFor([&] { return jStr(currentCover(), "status") == "definitive_missing"; }, 5000));
    const Json after = client.request("status");
    NT_COMPARE(jStr(after, "artwork_path"), std::string{});
    NT_VERIFY(jStr(after, "artwork_key") != jStr(before, "artwork_key"));
}

NT_MAIN(RuntimeRemovedCoverTest)
