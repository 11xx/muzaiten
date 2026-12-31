// A finished listen can wait in memory for a history that cannot be written.
// What it owes to a scrobbler ends when the listener clears the backlog of that
// scrobbler or removes it. The listen itself and other scrobblers are kept.
#include <any>
#include <sstream>
#define private public
#include "app/AppCore.h"
#undef private

#include "native/Json.h"
#include "native/SqliteDb.h"
#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "scrobble/HistoryWriter.h"
#include "scrobble/ScrobbleDestination.h"

#include <memory>
#include <string>
#include <vector>

namespace nj = muzaiten::native;

namespace {
const std::string gone = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
const std::string other = "5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f";
}

class WaitingListenScrobblersTest final {
public:
    NT_SUITE(WaitingListenScrobblersTest)
        NT_CASE(aClearedBacklogStaysCleared)
        NT_CASE(aRemovedScrobblerIsOwedNothing)
        NT_CASE(aRefusedClearKeepsWhatIsOwed)
    NT_END_SUITE()

    void init()
    {
        m_root = std::make_unique<nt::TempDir>("muzaiten-waiting-listen-");
        NT_VERIFY(m_root->isValid());
        m_env = std::make_unique<nt::ScopedEnv>("MUZAITEN_STATE_ROOT", m_root->pathString());
        m_runtime = std::make_unique<nt::RuntimeFixture>([] { return new nt::InertPlayback; });
        NT_VERIFY2(m_runtime->start(), m_runtime->startupError());
        // Switched off, so that nothing is sent.
        ScrobbleDestinationSet set = core().scrobbleDestinations();
        for (const auto &id : {gone, other}) {
            ScrobbleDestination destination;
            destination.id = id;
            destination.name = "Server " + id.substr(0, 4);
            destination.type = ScrobbleDestination::Type::ListenBrainzCompatible;
            destination.apiRoot = "http://127.0.0.1:9";
            destination.enabled = false;
            set.items.push_back(destination);
        }
        NT_VERIFY(core().scrobbleSettings().setSetting(
            ScrobbleDestinationConfig::documentSettingKey(), ScrobbleDestinationConfig::toJson(set)));
        core().reconfigureScrobblers();

        sql("CREATE TRIGGER blocked BEFORE INSERT ON listens BEGIN SELECT RAISE(ABORT, 'blocked'); END");
        nt::SignalSpy failed(core().historyWriter()->writeFailed);
        record("One", 1000);
        NT_TRY_COMPARE(failed.count(), std::size_t{1});
    }

    void cleanup()
    {
        if (m_runtime) NT_VERIFY(m_runtime->shutdown());
        m_runtime.reset();
        m_env.reset();
        m_root.reset();
    }

    void aClearedBacklogStaysCleared()
    {
        NT_VERIFY(nj::getBool(clear(), "ok", true));
        saveWaiting();
        NT_COMPARE(count("SELECT COUNT(*) FROM listens"), 1);
        NT_COMPARE(owed(gone), 0);
        NT_COMPARE(owed(other), 1);
        // A listen that ends after the clear is owed again.
        record("Two", 2000);
        flush();
        NT_COMPARE(owed(gone), 1);
        NT_COMPARE(owed(other), 2);
    }

    void aRemovedScrobblerIsOwedNothing()
    {
        core().removeScrobbleDestination(gone);
        NT_TRY_VERIFY_WITH_TIMEOUT(!core().m_removingScrobblers.contains(gone), 10000);
        NT_VERIFY(core().scrobbleDestinations().find(gone) == nullptr);
        saveWaiting();
        NT_COMPARE(count("SELECT COUNT(*) FROM listens"), 1);
        NT_COMPARE(owed(gone), 0);
        NT_COMPARE(owed(other), 1);
    }

    void aRefusedClearKeepsWhatIsOwed()
    {
        sql("CREATE TRIGGER epoch BEFORE INSERT ON meta BEGIN SELECT RAISE(ABORT, 'blocked'); END");
        NT_VERIFY(!nj::getString(clear(), "error").empty());
        sql("DROP TRIGGER epoch");
        saveWaiting();
        NT_COMPARE(owed(gone), 1);
        NT_COMPARE(owed(other), 1);
    }

private:
    AppCore &core() { return m_runtime->core(); }

    void record(const std::string &title, std::int64_t at)
    {
        Track track;
        track.path = "/music/" + title + ".flac";
        track.title = title;
        track.artistName = "Artist";
        core().historyWriter()->recordListen(track, at, {gone, other});
    }

    nj::Json clear()
    {
        return core().handleIpcCommand("scrobbler-clear-backlog", {{"destination_ids", nj::Json::array({gone})}});
    }

    void flush()
    {
        bool done = false;
        bool clean = false;
        core().historyWriter()->flush([&](bool ok) { clean = ok; done = true; });
        NT_TRY_VERIFY(done);
        NT_VERIFY(clean);
    }

    void saveWaiting()
    {
        sql("DROP TRIGGER blocked");
        flush();
    }

    void sql(const char *text)
    {
        auto db = nj::SqliteDb::open(core().legacyHistoryFile().path());
        NT_VERIFY(db.has_value());
        const auto ran = db->exec(text);
        NT_VERIFY2(ran.has_value(), ran ? "" : ran.error());
    }

    int count(const std::string &text)
    {
        auto db = nj::SqliteDb::open(core().legacyHistoryFile().path());
        if (!db) return -1;
        auto query = db->prepare(text);
        if (!query) return -1;
        const auto row = query->step();
        return row && *row ? query->columnInt(0) : -1;
    }

    int owed(const std::string &id)
    {
        return count("SELECT COUNT(*) FROM listen_deliveries WHERE destination_id='" + id + "'");
    }

    std::unique_ptr<nt::TempDir> m_root;
    std::unique_ptr<nt::ScopedEnv> m_env;
    std::unique_ptr<nt::RuntimeFixture> m_runtime;
};

NT_MAIN(WaitingListenScrobblersTest)
