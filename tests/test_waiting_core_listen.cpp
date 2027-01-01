// A listen that the History refuses for a while, as with a full disk, waits in
// memory and is saved once, under the ID it was given at first.
#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#include "native_test/NativeRuntimeFixture.h"
#undef private

#include "test_runtime_ipc_v2_common.h"

#include "native/SqliteDb.h"

#include <chrono>
#include <thread>

using namespace ipc_v2_test;

namespace {
const std::string kept = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
const std::string cleared = "5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f";
constexpr auto listens = "SELECT COUNT(*) FROM ops_command WHERE kind='native-listen'";
}

class WaitingCoreListenTest final {
public:
    NT_SUITE(WaitingCoreListenTest)
        NT_CASE(aRefusedListenIsSavedLater)
        NT_CASE(anUnclearWriteAddsNoSecondListen)
        NT_CASE(aWaitingListenIsSavedAtTheClose)
        NT_CASE(aCloseDuringAnAttemptSavesEveryListen)
        NT_CASE(aListenLostAtTheCloseIsReported)
        NT_CASE(aClearedBacklogStaysCleared)
        NT_CASE(waitingListensAreBounded)
    NT_END_SUITE()

    void init()
    {
        m_fx = std::make_unique<ipc_v2_test::RuntimeFixture>();
        NT_VERIFY(m_fx->seedCore(true));
        m_env = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_fx->stateRoot);
        m_runtime = std::make_unique<nt::RuntimeFixture>([] { return new nt::InertPlayback; });
        NT_VERIFY2(m_runtime->start({}, 10000, &m_fx->corePath->generationId()), m_runtime->startupError());
        NT_VERIFY(core().m_selectedHistory != nullptr);
        m_history = (std::filesystem::path(m_fx->corePath->filePath()).parent_path() / "history.sqlite").string();
        m_scrobbles = core().m_deliveryPath.file.path();
        sql("CREATE TRIGGER full BEFORE INSERT ON ops_command BEGIN SELECT RAISE(ABORT, 'disk is full'); END");
    }

    void cleanup()
    {
        if (m_runtime && !m_closed) NT_VERIFY(m_runtime->shutdown());
        m_closed = false;
        m_runtime.reset();
        m_env.reset();
        m_fx.reset();
    }

    void aRefusedListenIsSavedLater()
    {
        nt::SignalSpy notices(core().notice);
        int accepted = 0;
        record("One", 1000, {kept}, &accepted);
        record("Two", 2000, {kept}, &accepted);
        NT_TRY_VERIFY(core().m_listenRetryMs > 1000);
        NT_COMPARE(notices.count(), std::size_t{1});
        NT_COMPARE(count(m_history, listens), 0);
        const std::string first = core().m_waitingListens.front().command.id;

        sql("DROP TRIGGER full");
        NT_TRY_COMPARE_WITH_TIMEOUT(accepted, 2, 10000);
        NT_VERIFY(core().m_waitingListens.empty());
        NT_COMPARE(core().m_waitingListenBytes, std::size_t{0});
        NT_COMPARE(count(m_history, listens), 2);
        NT_COMPARE(count(m_history, std::string(listens) + " AND listen_id='" + first + "'"), 1);
        NT_COMPARE(ready(kept), 2);
        close(true);
    }

    // The store has the listen although the answer said that it failed.
    void anUnclearWriteAddsNoSecondListen()
    {
        int accepted = 0;
        record("One", 1000, {kept}, &accepted);
        NT_TRY_VERIFY(core().m_listenRetry.isActive());
        core().m_listenRetry.stop();
        sql("DROP TRIGGER full");
        bool landed = false;
        NT_VERIFY(core().m_catalogueOwner->submit(core().aliveToken(), core().m_waitingListens.front().command,
            [&](auto result) { landed = result.has_value(); }).has_value());
        NT_TRY_VERIFY(landed);

        core().saveWaitingListens();
        NT_TRY_COMPARE(accepted, 1);
        NT_COMPARE(count(m_history, listens), 1);
        NT_COMPARE(ready(kept), 1);
    }

    void aWaitingListenIsSavedAtTheClose()
    {
        record("One", 1000, {kept});
        NT_TRY_VERIFY(core().m_listenRetry.isActive());
        core().m_listenRetry.start(600'000);
        sql("DROP TRIGGER full");
        close(true);
        NT_COMPARE(count(m_history, listens), 1);
        NT_COMPARE(ready(kept), 1);
    }

    // The first answer is a refusal that the close finds on its way.
    void aCloseDuringAnAttemptSavesEveryListen()
    {
        record("One", 1000, {kept});
        record("Two", 2000, {kept});
        NT_TRY_VERIFY(core().m_listenRetry.isActive());
        core().saveWaitingListens();
        NT_VERIFY(core().m_listenInFlight);
        // The close is queued first. The writer refuses while this thread is
        // away from its loop, so its answer comes behind.
        m_runtime->host().shutdown();
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        sql("DROP TRIGGER full");
        close(true);
        NT_COMPARE(count(m_history, listens), 2);
        NT_COMPARE(ready(kept), 2);
    }

    void aListenLostAtTheCloseIsReported()
    {
        record("One", 1000, {kept});
        record("Two", 2000, {kept});
        NT_TRY_VERIFY(core().m_listenRetry.isActive());
        close(false);
        NT_COMPARE(count(m_history, listens), 0);
        NT_COMPARE(ready(kept), 0);
    }

    void aClearedBacklogStaysCleared()
    {
        // The scrobble queue has no room either, so that nothing is staged.
        run(m_scrobbles, "CREATE TRIGGER full BEFORE INSERT ON scrobble_delivery BEGIN SELECT RAISE(ABORT, 'full'); END");
        int accepted = 0;
        record("One", 1000, {kept, cleared}, &accepted);
        NT_TRY_VERIFY(core().m_listenRetry.isActive());
        NT_VERIFY(!jBool(core().handleIpcCommand("scrobbler-clear-backlog",
            {{"destination_ids", Json::array({cleared})}}), "error"));
        run(m_scrobbles, "DROP TRIGGER full");
        sql("DROP TRIGGER full");
        NT_TRY_COMPARE_WITH_TIMEOUT(accepted, 1, 10000);
        NT_COMPARE(ready(kept), 1);
        NT_COMPARE(ready(cleared), 0);
    }

    void waitingListensAreBounded()
    {
        for (int i = 0; i < 1005; ++i) record("Song", 1000 + i, {});
        NT_COMPARE(core().m_waitingListens.size(), std::size_t{1000});
        NT_VERIFY(core().m_waitingListenBytes < 8 * 1024 * 1024);
        close(false);
    }

private:
    AppCore &core() { return m_runtime->core(); }

    void record(const std::string &title, std::int64_t at, const std::vector<std::string> &owed, int *accepted = nullptr)
    {
        Track track;
        track.path = "/music/" + title + ".flac";
        track.title = title;
        track.artistName = "Artist";
        core().recordSelectedListen(track, at, owed, [accepted] { if (accepted) ++*accepted; });
    }

    void close(bool clean)
    {
        m_closed = true;
        NT_COMPARE(m_runtime->shutdown(), clean);
        // The fixture takes an unclean stop for a failure of its own.
        m_runtime->clean_ = true;
    }

    void sql(const char *text) { run(m_history, text); }

    void run(const std::string &file, const char *text)
    {
        auto db = muzaiten::native::SqliteDb::open(file);
        NT_VERIFY(db.has_value());
        const auto ran = db->exec(text);
        NT_VERIFY2(ran.has_value(), ran ? "" : ran.error());
    }

    int count(const std::string &file, const std::string &text)
    {
        auto db = muzaiten::native::SqliteDb::open(file);
        if (!db) return -1;
        auto query = db->prepare(text);
        if (!query) return -1;
        const auto row = query->step();
        return row && *row ? query->columnInt(0) : -1;
    }

    int ready(const std::string &id)
    {
        return count(m_scrobbles, "SELECT COUNT(*) FROM scrobble_delivery WHERE ready=1 AND destination_id='" + id + "'");
    }

    std::unique_ptr<ipc_v2_test::RuntimeFixture> m_fx;
    std::unique_ptr<nt::ScopedEnv> m_env;
    std::unique_ptr<nt::RuntimeFixture> m_runtime;
    std::string m_history, m_scrobbles;
    bool m_closed = false;
};

NT_MAIN(WaitingCoreListenTest)
