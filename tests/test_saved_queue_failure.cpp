#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

class SavedQueueFailureTest final {
public:
    NT_SUITE(SavedQueueFailureTest)
        NT_CASE(aQueueThatCannotBeRestoredIsAnError)
    NT_END_SUITE()

    void aQueueThatCannotBeRestoredIsAnError()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
        {
            SettingsStore state(joinPath(fx.stateDir, "state.sqlite"));
            NT_VERIFY(state.setSetting("queue.snapshots", jDump(Json{
                {"saved", Json::array({Json{{"id", "empty"}, {"name", "Empty"}, {"tracks", Json::array()}}})},
            })));
        }
        fx.selectEndpoint();
        const nt::ScopedEnv root("MUZAITEN_STATE_ROOT", fx.stateRoot);
        RuntimeHost runtime(RuntimeHost::Mode::Inline);
        // The runtime stops in steps. Wait for the last one, so that none of its
        // threads outlives the test.
        const auto stopRuntime = nt::makeScopeGuard([&runtime] {
            bool stopped = false;
            const auto connection = runtime.stopped.connectScoped([&stopped](bool) { stopped = true; });
            runtime.shutdown();
            (void)nt::waitFor([&stopped] { return stopped; }, 10000);
        });
        runtime.start(StoreGeneration::select());
        NT_TRY_VERIFY(runtime.isReady());

        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request("queue-append", {{"paths", Json::array({fx.track1Path})}}), "ok"));
        NT_COMPARE(jArr(client.request("queue-snapshots-list"), "saved").size(), std::size_t{1});
        const Json reply = client.request("queue-snapshot-restore", {{"key", "empty"}});
        NT_VERIFY2(!jBool(reply, "ok", true), jDump(reply).c_str());
        NT_VERIFY(!jBool(reply, "restored"));
        NT_COMPARE(jStr(reply, "code"), std::string("unavailable"));
        NT_COMPARE(runtime.inlineRuntime()->player()->queue().size(), std::size_t{1});
        NT_COMPARE(jArr(client.request("queue-snapshots-list"), "saved").size(), std::size_t{1});
    }
};

NT_MAIN(SavedQueueFailureTest)
