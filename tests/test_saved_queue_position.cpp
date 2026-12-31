#include "test_runtime_ipc_v2_common.h"

using namespace ipc_v2_test;

class SavedQueuePositionTest final {
public:
    NT_SUITE(SavedQueuePositionTest)
        NT_CASE(restoringWithoutAnIndexStartsAtTheSavedSong)
    NT_END_SUITE()

    void restoringWithoutAnIndexStartsAtTheSavedSong()
    {
        RuntimeFixture fx;
        NT_VERIFY(fx.seed());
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
        auto *player = runtime.inlineRuntime()->player();
        const auto track = [](const std::string &path) {
            Track value;
            value.path = path;
            return value;
        };
        player->resetQueue({track(fx.track1Path), track(fx.track2Path), track(fx.track3Path)}, 1, 3);

        JsonIpcClient client;
        NT_VERIFY(client.connectTo(fx.socketPath));
        NT_VERIFY(jBool(client.request("queue-snapshot-save-as", {{"name", "Evening"}}), "ok"));
        const auto saved = jArr(client.request("queue-snapshots-list"), "saved");
        NT_COMPARE(saved.size(), std::size_t{1});
        const std::string key = jStr(saved.front(), "id");

        player->resetQueue({track(fx.track3Path)}, 0);
        NT_VERIFY(jBool(client.request("queue-snapshot-restore", {{"key", key}}), "ok"));
        NT_COMPARE(player->queue().size(), std::size_t{3});
        NT_COMPARE(player->queueIndex(), 1);
        NT_COMPARE(player->playNextInsertIndex(), 3);

        // An explicit row still wins over the saved one.
        NT_VERIFY(jBool(client.request("queue-snapshot-save-as", {{"name", "Evening"}}), "ok"));
        const std::string second = jStr(jArr(client.request("queue-snapshots-list"), "saved").front(), "id");
        NT_VERIFY(!second.empty());
        NT_VERIFY(jBool(client.request("queue-snapshot-restore", {{"key", second}, {"play_index", 0}}), "ok"));
        NT_COMPARE(player->queueIndex(), 0);
        NT_COMPARE(player->playNextInsertIndex(), 1);
    }
};

NT_MAIN(SavedQueuePositionTest)
