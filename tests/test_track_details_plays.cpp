#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

// Track details over a Core profile, whose plays are in the Core history.
class TrackDetailsPlaysTest final {
public:
    NT_SUITE(TrackDetailsPlaysTest)
        NT_CASE(showsPlaysFromCoreHistory)
    NT_END_SUITE()

    void showsPlaysFromCoreHistory();
};

void TrackDetailsPlaysTest::showsPlaysFromCoreHistory()
{
    RuntimeFixture fx;
    NT_VERIFY(fx.seedCore(true));
    const std::int64_t startedAt = static_cast<std::int64_t>(::time(nullptr));

    const auto withRuntime = [&](const auto &check) {
        NT_VERIFY2(fx.start(true), fx.process.readAllStandardError().c_str());
        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request("hello", {{"client_id", "details"}, {"access_tier", "admin"}}), "ok"));
        check(client);
        client.close();
        fx.stop();
    };
    const auto details = [&](JsonIpcClient &client, const std::string &path) {
        return client.request("library-track-details", {{"path", path}});
    };
    const auto plays = [&](JsonIpcClient &client, const std::string &path) {
        const Json reply = details(client, path);
        return jBool(reply, "ok") ? jInt(reply, "play_count", -1) : -2;
    };

    withRuntime([&](JsonIpcClient &client) {
        NT_VERIFY(jBool(client.request("library-scan-start"), "ok"));
        NT_VERIFY(nt::waitFor([&] {
            const Json status = client.request("library-scan-status");
            return !jBool(status, "running") && jVal(status, "last_outcome").is_object();
        }, 15000));
        NT_COMPARE(plays(client, fx.track1Path), 0);
        NT_COMPARE(jInt64(details(client, fx.track1Path), "last_played"), std::int64_t{0});

        // Each Next ends one play of Aurora. The history the details read was
        // indexed before the first of them, and again before the second.
        for (int played = 1; played <= 2; ++played) {
            NT_VERIFY(jBool(client.request("queue-replace", {
                {"paths", Json::array({fx.track1Path, fx.track2Path})}, {"index", 0}, {"play", false},
            }), "ok"));
            NT_VERIFY(jBool(client.request("queue-jump", {{"index", 0}}), "ok"));
            NT_VERIFY(nt::waitFor([&] {
                const Json status = client.request("status");
                return jStr(jObj(status, "file"), "path") == fx.track1Path
                    && jStr(jObj(status, "timebase"), "state") == "playing";
            }, 10000));
            NT_VERIFY(jBool(client.request("next"), "ok"));
            NT_TRY_COMPARE_WITH_TIMEOUT(plays(client, fx.track1Path), played, 5000);
        }
        NT_VERIFY(jInt64(details(client, fx.track1Path), "last_played") >= startedAt);
        NT_COMPARE(plays(client, fx.track3Path), 0);
        NT_VERIFY(jBool(client.request("stop"), "ok"));
    });

    withRuntime([&](JsonIpcClient &client) {
        NT_COMPARE(plays(client, fx.track1Path), 2);
        NT_VERIFY(jInt64(details(client, fx.track1Path), "last_played") >= startedAt);
    });
}

NT_MAIN(TrackDetailsPlaysTest)
