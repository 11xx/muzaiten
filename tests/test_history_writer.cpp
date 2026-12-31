#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/StoreFile.h"
#include "app/StoreGeneration.h"
#include "native/SqliteDb.h"
#include "scrobble/HistoryWriter.h"
#include "scrobble/ScrobbleDeliveryStore.h"

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>

namespace {

StoreFile makeStoreFile(std::string path)
{
    nt::TempDir root("muzaiten-store-gen-");
    nt::ScopedEnv env("MUZAITEN_STATE_ROOT", root.pathString());
    return StoreGeneration::select().inputFile(std::move(path));
}

class WriterFixture final {
public:
    WriterFixture() : writer(makeStoreFile(directory.filePathString("history.sqlite"))) {}
    WriterFixture(const std::string &historyPath, const std::string &deliveryPath)
        : writer(makeStoreFile(historyPath), makeStoreFile(deliveryPath)) {}
    ~WriterFixture()
    {
        bool stopped = false;
        auto stopConn = writer.stopped.connectScoped([&] { stopped = true; });
        writer.stop();
        if (!nt::waitFor([&] { return stopped; }, 5000)) {
            NT_RECORD_FAILURE("History writer did not stop");
        }
    }
    nt::TempDir directory;
    HistoryWriter writer;
};

struct Completion {
    bool done = false;
    bool ok = false;
};

int deliveryRowsFor(const std::string &path, std::string_view destination)
{
    muzaiten::native::SqliteOpenOptions opts;
    opts.readOnly = true;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto db = muzaiten::native::SqliteDb::open(path, opts);
    if (!db) return -1;
    auto stmt = db->prepare("SELECT COUNT(*) FROM scrobble_delivery WHERE destination_id = ?");
    if (!stmt) return -1;
    stmt->bind(1, destination);
    auto row = stmt->step();
    return (row && *row) ? stmt->columnInt(0) : -1;
}
} // namespace

class HistoryWriterTest final {
public:
    NT_SUITE(HistoryWriterTest)
        NT_CASE(rejectedInputLeavesFlushClean)
        NT_CASE(rejectedInputPreservesAnEarlierFailure)
        NT_CASE(listensWaitForALockedHistory)
        NT_CASE(waitingListensAreSavedAtTheStop)
        NT_CASE(bridgedWriterForgetsDestinationAtomicallyAndKeepsRecording)
        NT_CASE(unavailableBridgedLedgerPreservesLocalListensAndFailsForgetUntilRestored)
    NT_END_SUITE()

    // Invalid input reports failure to its caller without turning a healthy
    // persistence barrier into an unclean shutdown.
    void rejectedInputLeavesFlushClean()
    {
        WriterFixture fixture;
        NT_VERIFY(fixture.directory.isValid());
        nt::SignalSpy failed(fixture.writer.writeFailed);
        const auto rejection = std::make_shared<Completion>();
        fixture.writer.recordListen({}, 0, {}, [rejection](Async::Result<std::int64_t> result) {
            rejection->ok = result.status == Async::Status::Failed;
            rejection->done = true;
        });
        NT_TRY_VERIFY(rejection->done);
        NT_VERIFY(rejection->ok);
        NT_COMPARE(failed.count(), std::size_t{1});

        const auto flush = std::make_shared<Completion>();
        fixture.writer.flush([flush](bool ok) {
            flush->ok = ok;
            flush->done = true;
        });
        NT_TRY_VERIFY(flush->done);
        NT_VERIFY2(flush->ok, "Rejected history input must not poison the persistence barrier");
    }

    // A rejected input cannot hide a preceding storage failure. Only a later
    // successful transaction establishes that the writer has recovered.
    void rejectedInputPreservesAnEarlierFailure()
    {
        WriterFixture fixture;
        NT_VERIFY(fixture.directory.isValid());
        nt::SignalSpy failed(fixture.writer.writeFailed);
        fixture.writer.write([](ListenHistoryStore &) -> std::int64_t {
            throw std::runtime_error("Injected history write failure");
        });
        fixture.writer.recordListen({}, 0, {});
        NT_TRY_COMPARE(failed.count(), std::size_t{2});

        const auto flush = std::make_shared<Completion>();
        fixture.writer.flush([flush](bool ok) {
            flush->ok = ok;
            flush->done = true;
        });
        NT_TRY_VERIFY(flush->done);
        NT_VERIFY2(!flush->ok, "Rejecting input must not clear a genuine storage failure");

        Track track;
        track.path = "/music/recovered.flac";
        track.title = "Recovered";
        const auto commit = std::make_shared<Completion>();
        fixture.writer.recordListen(track, 1000, {}, [commit](Async::Result<std::int64_t> result) {
            commit->ok = result.ok();
            commit->done = true;
        });
        NT_TRY_VERIFY(commit->done);
        NT_VERIFY(commit->ok);
        const auto recovery = std::make_shared<Completion>();
        fixture.writer.flush([recovery](bool ok) {
            recovery->ok = ok;
            recovery->done = true;
        });
        NT_TRY_VERIFY(recovery->done);
        NT_VERIFY(recovery->ok);
    }

    void bridgedWriterForgetsDestinationAtomicallyAndKeepsRecording()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string historyPath = dir.filePathString("history.sqlite");
        const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
        const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";
        const std::string other = "5e97b3c7-5a40-4d1f-bfdc-d9a5cf8e205f";

        Track track;
        track.path = "/music/bridged.flac";
        track.title = "Bridged";
        track.artistName = "Artist";
        track.durationMs = 180000;

        {
            ListenHistoryStore seed(historyPath);
            NT_VERIFY(seed.isOpen());
            const std::int64_t listen = seed.recordListen(track, 1000, {target, other});
            NT_VERIFY(listen > 0);
            ScrobbleDeliveryStore legacy({makeStoreFile(deliveryPath), std::string(ScrobbleDeliveryStore::legacyGeneration)});
            NT_VERIFY(legacy.isOpen());
            NT_VERIFY(legacy.seedLegacy(listen, 1000, track, target, false));
            NT_VERIFY(legacy.seedLegacy(listen, 1000, track, other, false));
            ScrobbleDeliveryStore adopted({makeStoreFile(deliveryPath), "adopted-gen-1"});
            NT_VERIFY(adopted.isOpen());
            NT_COMPARE(adopted.owe({"listen_0123456789abcdef0123456789", 2000, track},
                {target, other}, true), 2);
        }

        WriterFixture fixture(historyPath, deliveryPath);

        Track fresh = track;
        fresh.title = "Fresh";
        const auto recorded = std::make_shared<Completion>();
        fixture.writer.recordListen(fresh, 3000, {target, other}, [recorded](Async::Result<std::int64_t> result) {
            recorded->ok = result.ok() && *result.value > 0;
            recorded->done = true;
        });
        NT_TRY_VERIFY(recorded->done);
        NT_VERIFY(recorded->ok);

        const auto forgotten = std::make_shared<Completion>();
        fixture.writer.write([target](ListenHistoryStore &store) { return store.forgetDestination(target); },
            [forgotten](Async::Result<std::int64_t> result) {
                forgotten->ok = result.ok() && *result.value > 0;
                forgotten->done = true;
            });
        NT_TRY_VERIFY(forgotten->done);
        NT_VERIFY(forgotten->ok);

        NT_COMPARE(deliveryRowsFor(deliveryPath, target), 0);
        NT_COMPARE(deliveryRowsFor(deliveryPath, other), 2);
        {
            ListenHistoryStore inspect(historyPath);
            NT_VERIFY(inspect.isOpen());
            NT_VERIFY(inspect.bindBridgedDeliveries(deliveryPath));
            NT_COMPARE(inspect.pendingCount(target), 0);
            NT_COMPARE(inspect.sentCount(target), 0);
            NT_COMPARE(inspect.pendingCount(other), 2);
            NT_COMPARE(inspect.totalCount(), 2);
        }

        // Inject a delete failure on listen_deliveries and verify both stores roll back.
        {
            auto db = muzaiten::native::SqliteDb::open(historyPath);
            NT_VERIFY(db.has_value());
            NT_VERIFY(db->exec(
                "CREATE TRIGGER reject_hw_forget BEFORE DELETE ON listen_deliveries "
                "BEGIN SELECT RAISE(ABORT, 'blocked'); END").has_value());
        }

        const auto failed = std::make_shared<Completion>();
        fixture.writer.write([other](ListenHistoryStore &store) { return store.forgetDestination(other); },
            [failed](Async::Result<std::int64_t> result) {
                failed->ok = result.status == Async::Status::Failed;
                failed->done = true;
            });
        NT_TRY_VERIFY(failed->done);
        NT_VERIFY(failed->ok);
        NT_COMPARE(deliveryRowsFor(deliveryPath, other), 2);
    }

    void unavailableBridgedLedgerPreservesLocalListensAndFailsForgetUntilRestored()
    {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string historyPath = dir.filePathString("history.sqlite");
        const std::string deliveryPath = dir.filePathString("scrobble-delivery.sqlite");
        const std::string target = "4f32f046-df07-4be8-9d8b-6d7a8e6f1b2c";

        Track seeded;
        seeded.path = "/music/seeded.flac";
        seeded.title = "Seeded";
        seeded.artistName = "Artist";
        seeded.durationMs = 180000;
        {
            ListenHistoryStore seed(historyPath);
            NT_VERIFY(seed.isOpen());
            const std::int64_t listen = seed.recordListen(seeded, 1000, {target});
            NT_VERIFY(listen > 0);
            ScrobbleDeliveryStore legacy({makeStoreFile(deliveryPath), std::string(ScrobbleDeliveryStore::legacyGeneration)});
            NT_VERIFY(legacy.isOpen());
            NT_VERIFY(legacy.seedLegacy(listen, 1000, seeded, target, false));
        }

        const auto restorePerms = nt::makeScopeGuard([&] {
            ::chmod(deliveryPath.c_str(), 0600);
        });
        NT_COMPARE(::chmod(deliveryPath.c_str(), 0000), 0);

        WriterFixture fixture(historyPath, deliveryPath);
        nt::SignalSpy writeFailed(fixture.writer.writeFailed);

        // Unrelated local listening history must commit without touching the
        // unavailable scrobble delivery ledger.
        Track first = seeded;
        first.title = "First Local";
        const auto recordedFirst = std::make_shared<Completion>();
        fixture.writer.recordListen(first, 1001, {}, [recordedFirst](Async::Result<std::int64_t> result) {
            recordedFirst->ok = result.ok() && *result.value > 0;
            recordedFirst->done = true;
        });
        NT_TRY_VERIFY(recordedFirst->done);
        NT_VERIFY(recordedFirst->ok);
        NT_COMPARE(writeFailed.count(), std::size_t{0});

        // Operations that actually mutate bridged deliveries must fail until
        // ledger readability is restored.
        const auto failedForget = std::make_shared<Completion>();
        fixture.writer.write([target](ListenHistoryStore &store) { return store.forgetDestination(target); },
            [failedForget](Async::Result<std::int64_t> result) {
                failedForget->ok = result.status == Async::Status::Failed;
                failedForget->done = true;
            });
        NT_TRY_VERIFY(failedForget->done);
        NT_VERIFY(failedForget->ok);
        NT_COMPARE(writeFailed.count(), std::size_t{1});

        // Subsequent local listens still commit while the ledger remains unreadable.
        Track second = seeded;
        second.title = "Second Local";
        const auto recordedSecond = std::make_shared<Completion>();
        fixture.writer.recordListen(second, 1002, {}, [recordedSecond](Async::Result<std::int64_t> result) {
            recordedSecond->ok = result.ok() && *result.value > 0;
            recordedSecond->done = true;
        });
        NT_TRY_VERIFY(recordedSecond->done);
        NT_VERIFY(recordedSecond->ok);

        // Restore readability and verify forgetDestination now purges both stores.
        NT_COMPARE(::chmod(deliveryPath.c_str(), 0600), 0);
        const auto recoveredForget = std::make_shared<Completion>();
        fixture.writer.write([target](ListenHistoryStore &store) { return store.forgetDestination(target); },
            [recoveredForget](Async::Result<std::int64_t> result) {
                recoveredForget->ok = result.ok() && *result.value > 0;
                recoveredForget->done = true;
            });
        NT_TRY_VERIFY(recoveredForget->done);
        NT_VERIFY(recoveredForget->ok);
        NT_COMPARE(deliveryRowsFor(deliveryPath, target), 0);

        ListenHistoryStore inspect(historyPath);
        NT_VERIFY(inspect.isOpen());
        NT_COMPARE(inspect.totalCount(), 3);
        NT_COMPARE(inspect.pendingCount(target), 0);
    }

    static Track heard(const std::string &title)
    {
        Track track;
        track.path = "/music/" + title + ".flac";
        track.title = title;
        return track;
    }

    // A history whose listens cannot be written until the block is lifted.
    static void block(const std::string &path, bool blocked)
    {
        auto db = muzaiten::native::SqliteDb::open(path);
        NT_VERIFY(db.has_value());
        NT_VERIFY(db->exec(blocked ? "CREATE TRIGGER blocked BEFORE INSERT ON listens BEGIN SELECT RAISE(ABORT, 'blocked'); END"
                                   : "DROP TRIGGER blocked").has_value());
    }

    void listensWaitForALockedHistory()
    {
        nt::TempDir dir;
        const std::string path = dir.filePathString("history.sqlite");
        { ListenHistoryStore seed(path); NT_VERIFY(seed.isOpen()); }
        block(path, true);
        WriterFixture fixture(path, {});
        nt::SignalSpy failed(fixture.writer.writeFailed);
        int saved = 0;
        for (const char *title : {"One", "Two"})
            fixture.writer.recordListen(heard(title), 1000 + saved, {"lastfm"},
                [&saved](Async::Result<std::int64_t> result) { saved += result.ok() && *result.value > 0; });
        bool clean = true;
        bool flushed = false;
        fixture.writer.flush([&](bool ok) { clean = ok; flushed = true; });
        NT_TRY_VERIFY(flushed);
        NT_VERIFY(!clean);
        NT_COMPARE(saved, 0);
        NT_COMPARE(failed.count(), std::size_t{1});

        block(path, false);
        NT_VERIFY(nt::waitFor([&] { return saved == 2; }, 20000));
        ListenHistoryStore history(path);
        NT_COMPARE(history.totalCount(), 2);
        NT_COMPARE(history.pendingCount("lastfm"), 2);
    }

    void waitingListensAreSavedAtTheStop()
    {
        nt::TempDir dir;
        const std::string path = dir.filePathString("history.sqlite");
        { ListenHistoryStore seed(path); NT_VERIFY(seed.isOpen()); }
        block(path, true);
        {
            WriterFixture fixture(path, {});
            nt::SignalSpy failed(fixture.writer.writeFailed);
            fixture.writer.recordListen(heard("One"), 1000, {});
            NT_TRY_COMPARE(failed.count(), std::size_t{1});
            block(path, false);
        }
        ListenHistoryStore history(path);
        NT_COMPARE(history.totalCount(), 1);
    }
};

NT_MAIN(HistoryWriterTest)
