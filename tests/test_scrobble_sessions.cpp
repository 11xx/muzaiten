#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "db/Database.h"
#include "db/SettingsMirror.h"
#include "extensions/ExtensionSecrets.h"
#include "native/SqliteDb.h"
#include "scrobble/ScrobbleDestination.h"
#include "scrobble/ScrobbleSessions.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <sys/stat.h>

namespace {

using Backend = ExtensionSecretBackend;
using Result = ScrobbleSessions::Result;
namespace native = muzaiten::native;

// Holds a SQLite write transaction on `path` until `holdMs` elapses, signaling
// `locked` once BEGIN IMMEDIATE has acquired the write lock.
std::jthread holdWriteLock(const std::filesystem::path &path, int holdMs, std::atomic_bool &locked, std::atomic_bool &ok)
{
    return std::jthread([path, holdMs, &locked, &ok] {
        bool acquired = false;
        native::SqliteOpenOptions opts;
        opts.busyTimeoutMs = 5000;
        if (auto db = native::SqliteDb::open(path, opts)) {
            if (db->exec("BEGIN IMMEDIATE")
                && db->exec("INSERT INTO app_settings(key, value, updated_at) "
                            "VALUES('lock.probe', '1', datetime('now')) "
                            "ON CONFLICT(key) DO UPDATE SET value=excluded.value")) {
                acquired = true;
                ok.store(true);
                locked.store(true);
                std::this_thread::sleep_for(std::chrono::milliseconds(holdMs));
                (void)db->exec("COMMIT");
            }
        }
        if (!acquired) locked.store(true);
    });
}

std::string persistedBackend(const std::filesystem::path &path, const std::string &id)
{
    std::string backend;
    native::SqliteOpenOptions opts;
    opts.readOnly = true;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.busyTimeoutMs = 5000;
    if (auto db = native::SqliteDb::open(path, opts)) {
        if (auto query = db->prepare("SELECT backend FROM scrobbler_session_routes WHERE id = ?")) {
            (void)query->bind(1, id);
            if (auto r = query->step(); r && *r) backend = query->columnText(0);
        }
    }
    return backend;
}

bool execSqlOn(const std::filesystem::path &dbPath, std::string_view sql)
{
    auto db = native::SqliteDb::open(dbPath);
    return db.has_value() && db->exec(sql).has_value();
}

int tableCountOn(const std::filesystem::path &dbPath, std::string_view table)
{
    int count = -1;
    if (auto db = native::SqliteDb::open(dbPath)) {
        if (auto q = db->prepare("SELECT COUNT(*) FROM " + std::string(table))) {
            if (auto r = q->step(); r && *r) count = q->columnInt(0);
        }
    }
    return count;
}

std::optional<std::string> sqlLegacyValueOn(const std::filesystem::path &dbPath, const std::string &key)
{
    std::optional<std::string> found;
    if (auto db = native::SqliteDb::open(dbPath)) {
        if (auto q = db->prepare("SELECT value FROM app_settings WHERE key = ?")) {
            (void)q->bind(1, key);
            if (auto r = q->step(); r && *r) found = q->columnText(0);
        }
    }
    return found;
}

} // namespace

// One profile with a private vault and library, reopened on demand.
struct Storage {
    nt::TempDir dir;
    std::string dbPath;
    Database db;
    std::unique_ptr<ExtensionSecrets> secrets;
    std::unique_ptr<ScrobbleSessions> sessions;
    const std::string id = ScrobbleDestinationConfig::listenBrainzId();

    explicit Storage(bool openVault = true)
        : dir("scrobble-sessions-storage-"), dbPath(dir.filePathString("library.sqlite")),
          db("sessions-storage-" + nt::randomUuid())
    {
        NT_VERIFY(dir.isValid() && dir.mkpath("state"));
        NT_COMPARE(::chmod(dir.filePath("state").c_str(), 0700), 0);
        NT_VERIFY2(db.open(dbPath), db.lastError());
        secrets = std::make_unique<ExtensionSecrets>(std::vector<std::string>{dir.pathString()},
                                                     dir.filePathString("state"), Backend::Keyring);
        if (openVault) {
            secrets->openVault(true, ExtensionSecrets::passphrase("synthetic-storage-passphrase"));
            NT_TRY_VERIFY(secrets->vaultState().unlocked);
        }
        reopen();
    }

    void reopen(ScrobbleSessions::RetainedSettings retained = {})
    {
        sessions = std::make_unique<ScrobbleSessions>(db, *secrets, dbPath, std::move(retained));
    }

    template <typename Start>
    Result finish(Start start)
    {
        const auto results = std::make_shared<std::vector<Result>>();
        start([results](Result r) { results->push_back(r); });
        NT_TRY_VERIFY(!results->empty());
        NT_VERIFY(!sessions->busy(id));
        NT_WAIT(10);
        NT_COMPARE(results->size(), std::size_t(1));
        return results->empty() ? Result::Unavailable : results->front();
    }
    Result adopt(Backend backend) { return finish([&](auto done) { sessions->adopt(id, backend, done); }); }
    Result store(Backend backend, std::string token)
    {
        return finish([&](auto done) { sessions->store(id, backend, ScrobbleSessions::secret(std::move(token)), done); });
    }
    Result move(Backend backend) { return finish([&](auto done) { sessions->move(id, backend, done); }); }
    Result disconnect() { return finish([&](auto done) { sessions->disconnect(id, done); }); }

    // The active token, or the reason that it cannot be read.
    std::string token()
    {
        const auto answer = std::make_shared<std::optional<std::string>>();
        sessions->read(id, [answer](Result r, std::string_view bytes) {
            *answer = r == Result::Ok ? std::string(bytes) : "result-" + std::to_string(static_cast<int>(r));
        });
        NT_TRY_VERIFY(answer->has_value());
        return answer->value_or("");
    }

    std::vector<std::string> column(std::string_view sql)
    {
        std::vector<std::string> rows;
        if (auto open = native::SqliteDb::open(dbPath)) {
            if (auto query = open->prepare(sql)) {
                while (true) {
                    auto row = query->step();
                    if (!row || !*row) break;
                    rows.push_back(query->columnText(0));
                }
            }
        }
        return rows;
    }
    std::string slot() { return column("SELECT slot FROM scrobbler_session_routes").at(0); }

    Result slotOperation(Backend backend, const std::string &slot, ExtensionSecrets::HostOperation operation,
                         const std::string &value = {})
    {
        const auto result = std::make_shared<std::optional<Result>>();
        secrets->requestScrobbler(backend, id, slot, operation, value.empty() ? nullptr : ScrobbleSessions::secret(value),
                                  [] { return true; }, [result](Result r, std::string_view) { *result = r; });
        NT_TRY_VERIFY(result->has_value());
        return result->value_or(Result::Unavailable);
    }
    Result held(Backend backend, const std::string &slot)
    {
        return slotOperation(backend, slot, ExtensionSecrets::HostOperation::Get);
    }
    void vaultWritable(bool writable)
    {
        NT_COMPARE(::chmod(dir.filePath("state/extension-credentials").c_str(), writable ? 0700 : 0500), 0);
    }
};

class ScrobbleSessionsTest final {
public:
    NT_SUITE(ScrobbleSessionsTest)
        NT_CASE(openWaitsForConcurrentWriteLock)
        NT_CASE(publishWaitsForConcurrentWriteLock)
        NT_CASE(emptyPathStaysUnavailable)
        NT_CASE(disconnectTimeoutPreservesSurvivingRouteAndCredential)
        NT_CASE(disconnectRecoversAcrossInterruptedTransitions)
        NT_CASE(ordinaryDisconnectRecoveryRemovesAndFlushesLegacySetting)
        NT_CASE(bridgedDisconnectRecoveryPreservesRetainedLegacySetting)
        NT_CASE(legacyThreeColumnPendingDisconnectUpgradeInfersAuthority)
        NT_CASE(environmentOnlyStatusReflectsAuthorityAndSuppression)
        NT_CASE(publishedDisconnectedPendingRowHonorsExplicitClearLegacyFlag)
        NT_CASE(storeBeforeFirstReadReconcilesIndeterminatePendingDisconnect)
        NT_CASE(storeAndReadRefuseToRetireLegacyCleanupWhenDeleteTriggerIgnores)
        NT_CASE(routeAndDisconnectWriteVerificationRejectsRaiseIgnoreTriggers)
        NT_CASE(newTokenReplacesTheSignInInTheChosenStorage)
        NT_CASE(moveKeepsTheTokenAndEmptiesTheOldStorage)
        NT_CASE(moveFromPlayerSettingsRemovesTheSettingsRow)
        NT_CASE(moveToALockedVaultKeepsTheOldSignIn)
        NT_CASE(moveThatCannotPublishKeepsTheOldSignIn)
        NT_CASE(moveReportsAnOldCopyUntilARepeatRemovesIt)
        NT_CASE(moveInterruptedBeforePublicationIsFinishedByARepeat)
        NT_CASE(disconnectRemovesALeftoverCopy)
        NT_CASE(aRetiredCopyInUseIsKept)
        NT_CASE(movingBackAfterARestartKeepsTheSignIn)
        NT_CASE(repliesAfterTheEndTouchNothing)
        NT_CASE(moveRemovesThePlainCopyOfAnAdoptedSignIn)
        NT_CASE(settingsTakeOverWithTheirSignInOrNotAtAll)
    NT_END_SUITE()

    void openWaitsForConcurrentWriteLock()
    {
        nt::TempDir dir("scrobble-sessions-open-");
        NT_VERIFY(dir.isValid());
        const auto dbPath = dir.filePath("library.sqlite");
        const std::string dbPathStd = dbPath.string();
        Database db("sessions-open-test-" + nt::randomUuid());
        NT_VERIFY2(db.open(dbPathStd), db.lastError());
        ExtensionSecrets secrets({dir.pathString()}, dir.filePathString("state"), Backend::SessionMemory);

        std::atomic_bool locked{false};
        std::atomic_bool lockOk{false};
        auto holder = holdWriteLock(dbPath, 200, locked, lockOk);
        NT_TRY_VERIFY(locked.load());
        NT_VERIFY(lockOk.load());

        // ScrobbleSessions creates scrobbler_session_routes on first open; it
        // must wait through the brief concurrent write lock instead of failing
        // immediately with SQLITE_BUSY and staying permanently unready.
        ScrobbleSessions sessions(db, secrets, dbPathStd);
        holder.join();

        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        NT_COMPARE(sessions.status(id).result, Result::Missing);

        const auto stored = std::make_shared<std::optional<Result>>();
        sessions.store(id, Backend::SessionMemory, ScrobbleSessions::secret("synthetic-token"),
                       [stored](Result r) { *stored = r; });
        NT_TRY_VERIFY(stored->has_value());
        NT_COMPARE(**stored, Result::Ok);
        NT_COMPARE(persistedBackend(dbPath, id), std::string("session-memory"));
    }

    void publishWaitsForConcurrentWriteLock()
    {
        nt::TempDir dir("scrobble-sessions-publish-");
        NT_VERIFY(dir.isValid());
        const auto dbPath = dir.filePath("library.sqlite");
        const std::string dbPathStd = dbPath.string();
        Database db("sessions-publish-test-" + nt::randomUuid());
        NT_VERIFY2(db.open(dbPathStd), db.lastError());
        ExtensionSecrets secrets({dir.pathString()}, dir.filePathString("state"), Backend::SessionMemory);
        ScrobbleSessions sessions(db, secrets, dbPathStd);

        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        NT_COMPARE(sessions.status(id).result, Result::Missing);

        {
            std::atomic_bool locked{false};
            std::atomic_bool lockOk{false};
            auto holder = holdWriteLock(dbPath, 200, locked, lockOk);
            NT_TRY_VERIFY(locked.load());
            NT_VERIFY(lockOk.load());

            const auto stored = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::SessionMemory, ScrobbleSessions::secret("synthetic-token-1"),
                           [stored](Result r) { *stored = r; });
            NT_TRY_VERIFY(stored->has_value());
            holder.join();
            NT_COMPARE(**stored, Result::Ok);
            NT_COMPARE(persistedBackend(dbPath, id), std::string("session-memory"));
        }

        {
            std::atomic_bool locked{false};
            std::atomic_bool lockOk{false};
            auto holder = holdWriteLock(dbPath, 200, locked, lockOk);
            NT_TRY_VERIFY(locked.load());
            NT_VERIFY(lockOk.load());

            const auto disconnected = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
            NT_TRY_VERIFY(disconnected->has_value());
            holder.join();
            NT_COMPARE(**disconnected, Result::Ok);
            NT_COMPARE(persistedBackend(dbPath, id), std::string("disconnected"));
        }
    }

    void emptyPathStaysUnavailable()
    {
        nt::TempDir dir("scrobble-sessions-empty-");
        NT_VERIFY(dir.isValid());
        Database db("sessions-empty-path-" + nt::randomUuid());
        NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError());
        ExtensionSecrets secrets({dir.pathString()}, dir.filePathString("state"), Backend::SessionMemory);
        ScrobbleSessions sessions(db, secrets, std::string());

        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        NT_COMPARE(sessions.status(id).result, Result::Unavailable);
    }

    void disconnectTimeoutPreservesSurvivingRouteAndCredential()
    {
        nt::TempDir dir("scrobble-sessions-timeout-");
        NT_VERIFY(dir.isValid());
        const auto dbPath = dir.filePath("library.sqlite");
        const std::string dbPathStd = dbPath.string();
        Database db("sessions-timeout-test-" + nt::randomUuid());
        NT_VERIFY2(db.open(dbPathStd), db.lastError());
        ExtensionSecrets secrets({dir.pathString()}, dir.filePathString("state"), Backend::SessionMemory);
        ScrobbleSessions sessions(db, secrets, dbPathStd);

        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const auto stored = std::make_shared<std::optional<Result>>();
        sessions.store(id, Backend::SessionMemory, ScrobbleSessions::secret("surviving-session-token"),
                       [stored](Result r) { *stored = r; });
        NT_TRY_VERIFY(stored->has_value());
        NT_COMPARE(**stored, Result::Ok);

        const auto readBefore = std::make_shared<std::optional<std::pair<Result, std::string>>>();
        sessions.read(id, [readBefore](Result r, std::string_view bytes) {
            *readBefore = {r, std::string(bytes)};
        });
        NT_TRY_VERIFY(readBefore->has_value());
        NT_COMPARE((*readBefore)->first, Result::Ok);
        NT_COMPARE((*readBefore)->second, std::string("surviving-session-token"));

        // Hold BEGIN IMMEDIATE past the 5000 ms busy timeout so disconnect
        // aborts during Phase 1 before touching the secret backend.
        std::atomic_bool locked{false};
        std::atomic_bool lockOk{false};
        auto holder = holdWriteLock(dbPath, 5500, locked, lockOk);
        NT_TRY_VERIFY(locked.load());
        NT_VERIFY(lockOk.load());

        const auto disconnected = std::make_shared<std::optional<Result>>();
        sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
        NT_TRY_VERIFY_WITH_TIMEOUT(disconnected->has_value(), 10000);
        holder.join();
        NT_COMPARE(**disconnected, Result::Unavailable);

        // Surviving route and secret must both stay intact and readable.
        NT_COMPARE(persistedBackend(dbPath, id), std::string("session-memory"));
        const auto readAfter = std::make_shared<std::optional<std::pair<Result, std::string>>>();
        sessions.read(id, [readAfter](Result r, std::string_view bytes) {
            *readAfter = {r, std::string(bytes)};
        });
        NT_TRY_VERIFY(readAfter->has_value());
        NT_COMPARE((*readAfter)->first, Result::Ok);
        NT_COMPARE((*readAfter)->second, std::string("surviving-session-token"));
    }

    void disconnectRecoversAcrossInterruptedTransitions()
    {
        nt::TempDir dir("scrobble-sessions-recover-");
        NT_VERIFY(dir.isValid());
        const auto dbPath = dir.filePath("library.sqlite");
        const std::string dbPathStd = dbPath.string();
        Database db("sessions-recover-test-" + nt::randomUuid());
        NT_VERIFY2(db.open(dbPathStd), db.lastError());
        ExtensionSecrets secrets({dir.pathString()}, dir.filePathString("state"), Backend::SessionMemory);
        const auto id = ScrobbleDestinationConfig::listenBrainzId();

        auto pendingDisconnectCount = [&] {
            return tableCountOn(dbPath, "scrobbler_session_disconnects");
        };

        // 1. Backend delete succeeds, then final route publication fails.
        {
            ScrobbleSessions sessions(db, secrets, dbPathStd);
            const auto stored = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::SessionMemory, ScrobbleSessions::secret("token-phase3-fail"),
                           [stored](Result r) { *stored = r; });
            NT_TRY_VERIFY(stored->has_value());
            NT_COMPARE(**stored, Result::Ok);

            NT_VERIFY(execSqlOn(dbPath, "CREATE TRIGGER reject_route_update BEFORE UPDATE ON scrobbler_session_routes "
                                        "BEGIN SELECT RAISE(ABORT, 'blocked'); END"));

            const auto disconnected = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
            NT_TRY_VERIFY(disconnected->has_value());
            NT_COMPARE(**disconnected, Result::Unavailable);
            NT_COMPARE(pendingDisconnectCount(), 1);

            NT_VERIFY(execSqlOn(dbPath, "DROP TRIGGER reject_route_update"));
        }

        // Reopening reconciles the pending disconnect against the missing secret
        // and durably transitions the route to disconnected.
        {
            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto readReconciled = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readReconciled](Result r, std::string_view) { *readReconciled = r; });
            NT_TRY_VERIFY(readReconciled->has_value());
            NT_COMPARE(**readReconciled, Result::Missing);
            NT_COMPARE(persistedBackend(dbPath, id), std::string("disconnected"));
            NT_COMPARE(pendingDisconnectCount(), 0);
        }

        // 2. Crash after recording intent, before backend delete ran: the secret
        // still exists, so recovery clears the abandoned intent and keeps the route active.
        {
            ScrobbleSessions sessions(db, secrets, dbPathStd);
            const auto stored = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::SessionMemory, ScrobbleSessions::secret("token-pre-delete-crash"),
                           [stored](Result r) { *stored = r; });
            NT_TRY_VERIFY(stored->has_value());
            NT_COMPARE(**stored, Result::Ok);

            auto sdb = native::SqliteDb::open(dbPath);
            NT_VERIFY(sdb.has_value());
            auto q = sdb->prepare("INSERT INTO scrobbler_session_disconnects(id, backend, slot) "
                                  "SELECT id, backend, slot FROM scrobbler_session_routes WHERE id = ?");
            NT_VERIFY(q.has_value());
            (void)q->bind(1, id);
            NT_VERIFY(q->exec().has_value());
        }
        {
            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto readRecovered = std::make_shared<std::optional<std::pair<Result, std::string>>>();
            reopened.read(id, [readRecovered](Result r, std::string_view bytes) {
                *readRecovered = {r, std::string(bytes)};
            });
            NT_TRY_VERIFY(readRecovered->has_value());
            NT_COMPARE((*readRecovered)->first, Result::Ok);
            NT_COMPARE((*readRecovered)->second, std::string("token-pre-delete-crash"));
            NT_COMPARE(persistedBackend(dbPath, id), std::string("session-memory"));
            NT_COMPARE(pendingDisconnectCount(), 0);
        }
    }

    void ordinaryDisconnectRecoveryRemovesAndFlushesLegacySetting()
    {
        nt::TempDir dir("scrobble-sessions-ord-");
        NT_VERIFY(dir.isValid());
        const auto dbPath = dir.filePath("library.sqlite");
        const std::string dbPathStd = dbPath.string();
        const auto stateDir = dir.filePath("state");
        NT_VERIFY(dir.mkpath("state"));
        NT_COMPARE(::chmod(stateDir.c_str(), 0700), 0);

        Database db("sessions-ordinary-recover-" + nt::randomUuid());
        NT_VERIFY2(db.open(dbPathStd), db.lastError());
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const std::string key = ScrobbleSessions::legacyKey(id);
        NT_VERIFY(db.setSetting(key, "ordinary-legacy-secret-token"));
        {
            const auto flushed = std::make_shared<std::optional<bool>>();
            db.settingsMirror()->flush({}, [flushed](bool ok) { *flushed = ok; });
            NT_TRY_VERIFY(flushed->has_value() && **flushed);
        }

        const auto sqlLegacyValue = [&]() { return sqlLegacyValueOn(dbPath, key); };
        const auto pendingCount = [&]() { return tableCountOn(dbPath, "scrobbler_session_disconnects"); };
        const auto execSql = [&](std::string_view sql) { return execSqlOn(dbPath, sql); };

        ExtensionSecrets secrets({dir.pathString()}, stateDir.string(), Backend::Passphrase);
        secrets.openVault(true, ExtensionSecrets::passphrase("ordinary-test-passphrase"));
        NT_TRY_VERIFY(secrets.vaultState().unlocked);

        {
            ScrobbleSessions sessions(db, secrets, dbPathStd);
            const auto adopted = std::make_shared<std::optional<Result>>();
            sessions.adopt(id, Backend::Passphrase, [adopted](Result r) { *adopted = r; });
            NT_TRY_VERIFY(adopted->has_value());
            NT_COMPARE(**adopted, Result::Ok);

            NT_VERIFY(execSql("CREATE TRIGGER reject_ord_route_update BEFORE UPDATE ON scrobbler_session_routes "
                              "BEGIN SELECT RAISE(ABORT, 'route update blocked'); END"));
            const auto disconnected = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
            NT_TRY_VERIFY(disconnected->has_value());
            NT_COMPARE(**disconnected, Result::Unavailable);
            NT_COMPARE(pendingCount(), 1);
            NT_COMPARE(sqlLegacyValue(), std::optional<std::string>("ordinary-legacy-secret-token"));
            NT_VERIFY(execSql("DROP TRIGGER reject_ord_route_update"));
        }

        // Block app_settings deletion temporarily to verify the pending intent
        // stays alive until the writable legacy row is actually removed and flushed.
        NT_VERIFY(execSql("CREATE TRIGGER reject_ord_legacy_delete BEFORE DELETE ON app_settings "
                          "BEGIN SELECT RAISE(ABORT, 'legacy delete blocked'); END"));
        {
            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto failedRecover = std::make_shared<std::optional<Result>>();
            reopened.read(id, [failedRecover](Result r, std::string_view) { *failedRecover = r; });
            NT_TRY_VERIFY(failedRecover->has_value());
            NT_COMPARE(**failedRecover, Result::Unavailable);
            NT_COMPARE(pendingCount(), 1);
            NT_COMPARE(sqlLegacyValue(), std::optional<std::string>("ordinary-legacy-secret-token"));

            NT_VERIFY(execSql("DROP TRIGGER reject_ord_legacy_delete"));

            const auto recovered = std::make_shared<std::optional<Result>>();
            reopened.read(id, [recovered](Result r, std::string_view) { *recovered = r; });
            NT_TRY_VERIFY(recovered->has_value());
            NT_COMPARE(**recovered, Result::Missing);
            NT_COMPARE(persistedBackend(dbPath, id), std::string("disconnected"));
            NT_COMPARE(pendingCount(), 0);
            NT_VERIFY(!sqlLegacyValue().has_value());

            const auto view = reopened.status(id);
            NT_VERIFY(!view.backend.has_value());
            NT_VERIFY(!view.legacy);
            NT_VERIFY(!view.legacyActive);
            NT_VERIFY(!view.legacyRetained);
        }
    }

    void bridgedDisconnectRecoveryPreservesRetainedLegacySetting()
    {
        nt::TempDir dir("scrobble-sessions-bridged-");
        NT_VERIFY(dir.isValid());
        const auto dbPath = dir.filePath("library.sqlite");
        const std::string dbPathStd = dbPath.string();
        const auto stateDir = dir.filePath("state");
        NT_VERIFY(dir.mkpath("state"));
        NT_COMPARE(::chmod(stateDir.c_str(), 0700), 0);

        Database db("sessions-bridged-recover-" + nt::randomUuid());
        NT_VERIFY2(db.open(dbPathStd), db.lastError());
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const std::string key = ScrobbleSessions::legacyKey(id);
        NT_VERIFY(db.setSetting(key, "retained-source-token"));
        {
            const auto flushed = std::make_shared<std::optional<bool>>();
            db.settingsMirror()->flush({}, [flushed](bool ok) { *flushed = ok; });
            NT_TRY_VERIFY(flushed->has_value() && **flushed);
        }

        const auto retainedReader = [key](const std::string &k) {
            return k == key ? std::string("retained-source-token") : std::string();
        };
        const auto execSql = [&](std::string_view sql) { return execSqlOn(dbPath, sql); };

        ExtensionSecrets secrets({dir.pathString()}, stateDir.string(), Backend::Passphrase);
        secrets.openVault(true, ExtensionSecrets::passphrase("bridged-test-passphrase"));
        NT_TRY_VERIFY(secrets.vaultState().unlocked);

        {
            ScrobbleSessions sessions(db, secrets, dbPathStd, retainedReader);
            const auto adopted = std::make_shared<std::optional<Result>>();
            sessions.adopt(id, Backend::Passphrase, [adopted](Result r) { *adopted = r; });
            NT_TRY_VERIFY(adopted->has_value());
            NT_COMPARE(**adopted, Result::Ok);

            NT_VERIFY(execSql("CREATE TRIGGER reject_br_route_update BEFORE UPDATE ON scrobbler_session_routes "
                              "BEGIN SELECT RAISE(ABORT, 'route update blocked'); END"));
            const auto disconnected = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
            NT_TRY_VERIFY(disconnected->has_value());
            NT_COMPARE(**disconnected, Result::Unavailable);
            NT_VERIFY(execSql("DROP TRIGGER reject_br_route_update"));
        }

        {
            ScrobbleSessions reopened(db, secrets, dbPathStd, retainedReader);
            const auto recovered = std::make_shared<std::optional<Result>>();
            reopened.read(id, [recovered](Result r, std::string_view) { *recovered = r; });
            NT_TRY_VERIFY(recovered->has_value());
            NT_COMPARE(**recovered, Result::Missing);
            NT_COMPARE(persistedBackend(dbPath, id), std::string("disconnected"));
            const auto view = reopened.status(id);
            NT_VERIFY(!view.backend.has_value());
            NT_VERIFY(view.legacy);
            NT_VERIFY(!view.legacyActive);
            NT_VERIFY(view.legacyRetained);
        }

        // The bridged source setting in SQLite must remain untouched.
        const auto persisted = sqlLegacyValueOn(dbPath, key);
        NT_VERIFY(persisted.has_value());
        NT_COMPARE(*persisted, std::string("retained-source-token"));
    }

    void legacyThreeColumnPendingDisconnectUpgradeInfersAuthority()
    {
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const std::string key = ScrobbleSessions::legacyKey(id);

        const auto runCase = [&](bool bridged) {
            nt::TempDir dir("scrobble-sessions-upg-");
            NT_VERIFY(dir.isValid());
            const auto dbPath = dir.filePath("library.sqlite");
            const std::string dbPathStd = dbPath.string();
            const auto stateDir = dir.filePath("state");
            NT_VERIFY(dir.mkpath("state"));
            NT_COMPARE(::chmod(stateDir.c_str(), 0700), 0);

            Database db("sessions-legacy-upgrade-" + nt::randomUuid());
            NT_VERIFY2(db.open(dbPathStd), db.lastError());
            const std::string initialToken = bridged ? "retained-upgrade-token" : "ordinary-upgrade-token";
            NT_VERIFY(db.setSetting(key, initialToken));
            {
                const auto flushed = std::make_shared<std::optional<bool>>();
                db.settingsMirror()->flush({}, [flushed](bool ok) { *flushed = ok; });
                NT_TRY_VERIFY(flushed->has_value() && **flushed);
            }

            const auto execSql = [&](std::string_view sql) { return execSqlOn(dbPath, sql); };
            const auto sqlLegacyValue = [&]() { return sqlLegacyValueOn(dbPath, key); };
            const auto pendingCount = [&]() { return tableCountOn(dbPath, "scrobbler_session_disconnects"); };

            ScrobbleSessions::RetainedSettings retained;
            if (bridged) {
                retained = [key, initialToken](const std::string &k) { return k == key ? initialToken : std::string(); };
            }

            ExtensionSecrets secrets({dir.pathString()}, stateDir.string(), Backend::Passphrase);
            secrets.openVault(true, ExtensionSecrets::passphrase("upgrade-test-passphrase"));
            NT_TRY_VERIFY(secrets.vaultState().unlocked);

            {
                ScrobbleSessions sessions(db, secrets, dbPathStd, retained);
                const auto adopted = std::make_shared<std::optional<Result>>();
                sessions.adopt(id, Backend::Passphrase, [adopted](Result r) { *adopted = r; });
                NT_TRY_VERIFY(adopted->has_value());
                NT_COMPARE(**adopted, Result::Ok);

                NT_VERIFY(execSql("CREATE TRIGGER reject_upg_route_update BEFORE UPDATE ON scrobbler_session_routes "
                                  "BEGIN SELECT RAISE(ABORT, 'route update blocked'); END"));
                const auto disconnected = std::make_shared<std::optional<Result>>();
                sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
                NT_TRY_VERIFY(disconnected->has_value());
                NT_COMPARE(**disconnected, Result::Unavailable);
                NT_COMPARE(pendingCount(), 1);
                NT_VERIFY(execSql("DROP TRIGGER reject_upg_route_update"));
            }

            // Downgrade pending disconnect table to the 3-column schema to
            // exercise upgrading an interrupted disconnect.
            NT_VERIFY(execSql("ALTER TABLE scrobbler_session_disconnects DROP COLUMN clear_legacy"));

            {
                ScrobbleSessions reopened(db, secrets, dbPathStd, retained);
                const auto recovered = std::make_shared<std::optional<Result>>();
                reopened.read(id, [recovered](Result r, std::string_view) { *recovered = r; });
                NT_TRY_VERIFY(recovered->has_value());
                NT_COMPARE(**recovered, Result::Missing);
                NT_COMPARE(persistedBackend(dbPath, id), std::string("disconnected"));
                NT_COMPARE(pendingCount(), 0);
                if (bridged) {
                    NT_COMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
                } else {
                    NT_VERIFY(!sqlLegacyValue().has_value());
                }
            }
        };

        runCase(/*bridged=*/false);
        runCase(/*bridged=*/true);
    }

    void environmentOnlyStatusReflectsAuthorityAndSuppression()
    {
        nt::ScopedEnv tokenEnv("LISTENBRAINZ_TOKEN", "synthetic-env-session-status");

        nt::TempDir dir("scrobble-sessions-env-");
        NT_VERIFY(dir.isValid());
        const auto dbPath = dir.filePath("library.sqlite");
        const std::string dbPathStd = dbPath.string();
        const auto stateDir = dir.filePath("state");
        NT_VERIFY(dir.mkpath("state"));
        NT_COMPARE(::chmod(stateDir.c_str(), 0700), 0);

        Database db("sessions-env-status-" + nt::randomUuid());
        NT_VERIFY2(db.open(dbPathStd), db.lastError());
        ExtensionSecrets secrets({dir.pathString()}, stateDir.string(), Backend::Passphrase);
        const auto id = ScrobbleDestinationConfig::listenBrainzId();

        // Bridged profiles never advertise an active environment fallback.
        {
            ScrobbleSessions bridged(db, secrets, dbPathStd, [](const std::string &) { return std::string(); });
            const auto view = bridged.status(id);
            NT_VERIFY(!view.environmentActive);
            NT_VERIFY(!view.legacyActive);
            NT_VERIFY(!view.backend.has_value());
        }

        // Ordinary profile with LISTENBRAINZ_TOKEN active: non-secret status
        // reports environmentActive until explicitly disconnected.
        {
            ScrobbleSessions ordinary(db, secrets, dbPathStd);
            const auto before = ordinary.status(id);
            NT_VERIFY(before.environmentActive);
            NT_VERIFY(!before.legacyActive);
            NT_VERIFY(!before.backend.has_value());

            const auto disconnected = std::make_shared<std::optional<Result>>();
            ordinary.disconnect(id, [disconnected](Result r) { *disconnected = r; });
            NT_TRY_VERIFY(disconnected->has_value());
            NT_COMPARE(**disconnected, Result::Ok);

            const auto after = ordinary.status(id);
            NT_VERIFY(!after.environmentActive);
            NT_VERIFY(!after.legacyActive);
            NT_VERIFY(!after.backend.has_value());

            std::optional<Result> uploadRead;
            ordinary.read(id, [&](Result r, std::string_view) { uploadRead = r; }, /*upload=*/true);
            NT_COMPARE(uploadRead, std::optional<Result>(Result::Missing));
        }
    }

    void publishedDisconnectedPendingRowHonorsExplicitClearLegacyFlag()
    {
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const std::string key = ScrobbleSessions::legacyKey(id);

        for (const bool viaStore : {false, true}) {
            for (const int clearLegacyFlag : {0, 1}) {
                nt::TempDir dir("scrobble-sessions-flag-");
                NT_VERIFY(dir.isValid());
                const auto dbPath = dir.filePath("library.sqlite");
                const std::string dbPathStd = dbPath.string();
                const auto stateDir = dir.filePath("state");
                NT_VERIFY(dir.mkpath("state"));
                NT_COMPARE(::chmod(stateDir.c_str(), 0700), 0);

                Database db("sessions-published-flag-" + nt::randomUuid());
                NT_VERIFY2(db.open(dbPathStd), db.lastError());
                NT_VERIFY(db.setSetting(key, "ordinary-legacy-token"));
                {
                    const auto flushed = std::make_shared<std::optional<bool>>();
                    db.settingsMirror()->flush({}, [flushed](bool ok) { *flushed = ok; });
                    NT_TRY_VERIFY(flushed->has_value() && **flushed);
                }

                ExtensionSecrets secrets({dir.pathString()}, stateDir.string(), Backend::SessionMemory);
                {
                    ScrobbleSessions init(db, secrets, dbPathStd);
                    NT_COMPARE(init.status(id).result, Result::Missing);
                }

                const auto execSql = [&](std::string_view sql) { return execSqlOn(dbPath, sql); };
                const auto sqlLegacyValue = [&]() { return sqlLegacyValueOn(dbPath, key); };
                const auto pendingCount = [&]() { return tableCountOn(dbPath, "scrobbler_session_disconnects"); };

                NT_VERIFY(execSql(
                    "INSERT INTO scrobbler_session_routes(id, backend, slot, account) "
                    "VALUES('" + id + "', 'disconnected', 'initial', '')"));
                NT_VERIFY(execSql(
                    "INSERT INTO scrobbler_session_disconnects(id, backend, slot, clear_legacy) "
                    "VALUES('" + id + "', 'disconnected', 'initial', " + std::to_string(clearLegacyFlag) + ")"));

                ScrobbleSessions reopened(db, secrets, dbPathStd);
                if (!viaStore) {
                    const auto recovered = std::make_shared<std::optional<Result>>();
                    reopened.read(id, [recovered](Result r, std::string_view) { *recovered = r; });
                    NT_TRY_VERIFY(recovered->has_value());
                    NT_COMPARE(**recovered, Result::Missing);
                } else {
                    const auto stored = std::make_shared<std::optional<Result>>();
                    reopened.store(id, Backend::SessionMemory, ScrobbleSessions::secret("fresh-session"),
                                   [stored](Result r) { *stored = r; });
                    NT_TRY_VERIFY(stored->has_value());
                    NT_COMPARE(**stored, Result::Ok);
                }

                NT_COMPARE(pendingCount(), 0);
                if (clearLegacyFlag == 0) {
                    NT_COMPARE(sqlLegacyValue(), std::optional<std::string>("ordinary-legacy-token"));
                } else {
                    NT_VERIFY(!sqlLegacyValue().has_value());
                }
            }
        }
    }

    void storeBeforeFirstReadReconcilesIndeterminatePendingDisconnect()
    {
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const std::string key = ScrobbleSessions::legacyKey(id);

        enum class CaseKind {
            OrdinaryExplicitClear1,
            OrdinaryExplicitClear0,
            OrdinaryUpgradedNull,
            RetainedExplicitClear0,
            RetainedUpgradedNull,
            OrdinaryConfirmedDeleteDifferentBackend,
            PreDeleteInterruptedDifferentBackend,
            PreDeleteInterruptedSameBackend,
        };

        for (const CaseKind kind : {
                 CaseKind::OrdinaryExplicitClear1,
                 CaseKind::OrdinaryExplicitClear0,
                 CaseKind::OrdinaryUpgradedNull,
                 CaseKind::RetainedExplicitClear0,
                 CaseKind::RetainedUpgradedNull,
                 CaseKind::OrdinaryConfirmedDeleteDifferentBackend,
                 CaseKind::PreDeleteInterruptedDifferentBackend,
                 CaseKind::PreDeleteInterruptedSameBackend,
             }) {
            nt::TempDir dir("scrobble-sessions-reconcile-");
            NT_VERIFY(dir.isValid());
            const auto dbPath = dir.filePath("library.sqlite");
            const std::string dbPathStd = dbPath.string();
            const auto stateDir = dir.filePath("state");
            NT_VERIFY(dir.mkpath("state"));
            NT_COMPARE(::chmod(stateDir.c_str(), 0700), 0);

            Database db("sessions-store-reconcile-" + nt::randomUuid());
            NT_VERIFY2(db.open(dbPathStd), db.lastError());
            const std::string initialToken = "original-plaintext-token";
            NT_VERIFY(db.setSetting(key, initialToken));
            {
                const auto flushed = std::make_shared<std::optional<bool>>();
                db.settingsMirror()->flush({}, [flushed](bool ok) { *flushed = ok; });
                NT_TRY_VERIFY(flushed->has_value() && **flushed);
            }

            const auto execSql = [&](std::string_view sql) { return execSqlOn(dbPath, sql); };
            const auto sqlLegacyValue = [&]() { return sqlLegacyValueOn(dbPath, key); };
            const auto pendingCount = [&]() { return tableCountOn(dbPath, "scrobbler_session_disconnects"); };

            const bool retainedProfile = kind == CaseKind::RetainedExplicitClear0
                || kind == CaseKind::RetainedUpgradedNull;
            const bool preDelete = kind == CaseKind::PreDeleteInterruptedDifferentBackend
                || kind == CaseKind::PreDeleteInterruptedSameBackend;
            ScrobbleSessions::RetainedSettings retained;
            if (retainedProfile) {
                retained = [key, initialToken](const std::string &k) { return k == key ? initialToken : std::string(); };
            }

            ExtensionSecrets secrets({dir.pathString()}, stateDir.string(), Backend::Passphrase);
            secrets.openVault(true, ExtensionSecrets::passphrase("store-reconcile-passphrase"));
            NT_TRY_VERIFY(secrets.vaultState().unlocked);

            {
                ScrobbleSessions sessions(db, secrets, dbPathStd, retained);
                const auto adopted = std::make_shared<std::optional<Result>>();
                sessions.adopt(id, Backend::Passphrase, [adopted](Result r) { *adopted = r; });
                NT_TRY_VERIFY(adopted->has_value());
                NT_COMPARE(**adopted, Result::Ok);

                if (preDelete) {
                    // Simulate a crash after persisting the disconnect intent
                    // and before the backend secret delete executed.
                    NT_VERIFY(execSql(
                        "INSERT INTO scrobbler_session_disconnects(id, backend, slot, clear_legacy) "
                        "SELECT id, backend, slot, 1 FROM scrobbler_session_routes WHERE id = '" + id + "'"));
                } else {
                    NT_VERIFY(execSql("CREATE TRIGGER reject_sr_route_update BEFORE UPDATE ON scrobbler_session_routes "
                                      "BEGIN SELECT RAISE(ABORT, 'route update blocked'); END"));
                    const auto disconnected = std::make_shared<std::optional<Result>>();
                    sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
                    NT_TRY_VERIFY(disconnected->has_value());
                    NT_COMPARE(**disconnected, Result::Unavailable);
                    NT_VERIFY(execSql("DROP TRIGGER reject_sr_route_update"));
                }
                NT_COMPARE(pendingCount(), 1);
            }

            if (kind == CaseKind::OrdinaryExplicitClear0) {
                NT_VERIFY(execSql(
                    "UPDATE scrobbler_session_disconnects SET clear_legacy = 0 WHERE id = '" + id + "'"));
            } else if (kind == CaseKind::OrdinaryUpgradedNull || kind == CaseKind::RetainedUpgradedNull) {
                NT_VERIFY(execSql("ALTER TABLE scrobbler_session_disconnects DROP COLUMN clear_legacy"));
            }

            // Reopen and call store() BEFORE any read().
            {
                ScrobbleSessions reopened(db, secrets, dbPathStd, retained);
                const Backend targetBackend = (kind == CaseKind::OrdinaryConfirmedDeleteDifferentBackend
                    || kind == CaseKind::PreDeleteInterruptedDifferentBackend)
                    ? Backend::SessionMemory : Backend::Passphrase;
                const auto stored = std::make_shared<std::optional<Result>>();
                reopened.store(id, targetBackend, ScrobbleSessions::secret("fresh-replacement-token"),
                               [stored](Result r) { *stored = r; });
                NT_TRY_VERIFY(stored->has_value());

                if (kind == CaseKind::PreDeleteInterruptedDifferentBackend) {
                    NT_COMPARE(**stored, Result::Ok);
                    NT_COMPARE(reopened.status(id).backend, std::optional<Backend>(Backend::SessionMemory));
                    NT_VERIFY(!reopened.status(id).leftover);
                    NT_COMPARE(pendingCount(), 0);
                    NT_COMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
                    const auto readBack = std::make_shared<std::optional<std::pair<Result, std::string>>>();
                    reopened.read(id, [readBack](Result r, std::string_view bytes) {
                        *readBack = {r, std::string(bytes)};
                    });
                    NT_TRY_VERIFY(readBack->has_value());
                    NT_COMPARE((*readBack)->first, Result::Ok);
                    NT_COMPARE((*readBack)->second, std::string("fresh-replacement-token"));
                    continue;
                }

                NT_COMPARE(**stored, Result::Ok);
                NT_COMPARE(pendingCount(), 0);

                const bool expectLegacyCleared = kind == CaseKind::OrdinaryExplicitClear1
                    || kind == CaseKind::OrdinaryUpgradedNull
                    || kind == CaseKind::OrdinaryConfirmedDeleteDifferentBackend;
                if (expectLegacyCleared) {
                    NT_VERIFY(!sqlLegacyValue().has_value());
                } else {
                    NT_COMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
                }

                const auto readBack = std::make_shared<std::optional<std::pair<Result, std::string>>>();
                reopened.read(id, [readBack](Result r, std::string_view bytes) {
                    *readBack = {r, std::string(bytes)};
                });
                NT_TRY_VERIFY(readBack->has_value());
                NT_COMPARE((*readBack)->first, Result::Ok);
                NT_COMPARE((*readBack)->second, std::string("fresh-replacement-token"));
            }
        }
    }

    void storeAndReadRefuseToRetireLegacyCleanupWhenDeleteTriggerIgnores()
    {
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const std::string key = ScrobbleSessions::legacyKey(id);
        const std::string initialToken = "plaintext-cleanup-token";

        for (const bool storeFirst : {true, false}) {
            nt::TempDir dir("scrobble-sessions-ign-");
            NT_VERIFY(dir.isValid());
            const auto dbPath = dir.filePath("library.sqlite");
            const std::string dbPathStd = dbPath.string();
            const auto stateDir = dir.filePath("state");
            NT_VERIFY(dir.mkpath("state"));
            NT_COMPARE(::chmod(stateDir.c_str(), 0700), 0);

            Database db("sessions-ignore-del-" + nt::randomUuid());
            NT_VERIFY2(db.open(dbPathStd), db.lastError());
            NT_VERIFY(db.setSetting(key, initialToken));
            {
                const auto flushed = std::make_shared<std::optional<bool>>();
                db.settingsMirror()->flush({}, [flushed](bool ok) { *flushed = ok; });
                NT_TRY_VERIFY(flushed->has_value() && **flushed);
            }

            const auto execSql = [&](std::string_view sql) { return execSqlOn(dbPath, sql); };
            const auto sqlLegacyValue = [&]() { return sqlLegacyValueOn(dbPath, key); };
            const auto pendingCount = [&]() { return tableCountOn(dbPath, "scrobbler_session_disconnects"); };

            ExtensionSecrets secrets({dir.pathString()}, stateDir.string(), Backend::Passphrase);
            secrets.openVault(true, ExtensionSecrets::passphrase("ignore-del-passphrase"));
            NT_TRY_VERIFY(secrets.vaultState().unlocked);

            // Adopt into Passphrase, complete backend Delete, and interrupt route publication.
            {
                ScrobbleSessions sessions(db, secrets, dbPathStd);
                const auto adopted = std::make_shared<std::optional<Result>>();
                sessions.adopt(id, Backend::Passphrase, [adopted](Result r) { *adopted = r; });
                NT_TRY_VERIFY(adopted->has_value());
                NT_COMPARE(**adopted, Result::Ok);

                NT_VERIFY(execSql("CREATE TRIGGER reject_ign_route_update BEFORE UPDATE ON scrobbler_session_routes "
                                  "BEGIN SELECT RAISE(ABORT, 'route update blocked'); END"));
                const auto disconnected = std::make_shared<std::optional<Result>>();
                sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
                NT_TRY_VERIFY(disconnected->has_value());
                NT_COMPARE(**disconnected, Result::Unavailable);
                NT_VERIFY(execSql("DROP TRIGGER reject_ign_route_update"));
                NT_COMPARE(pendingCount(), 1);
                NT_COMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
            }

            // Suppress only app_settings DELETE silently via RAISE(IGNORE).
            NT_VERIFY(execSql("CREATE TRIGGER skip_app_settings_delete BEFORE DELETE ON app_settings "
                              "BEGIN SELECT RAISE(IGNORE); END"));

            {
                ScrobbleSessions reopened(db, secrets, dbPathStd);
                if (storeFirst) {
                    const auto stored = std::make_shared<std::optional<Result>>();
                    reopened.store(id, Backend::Passphrase, ScrobbleSessions::secret("replacement-token"),
                                   [stored](Result r) { *stored = r; });
                    NT_TRY_VERIFY(stored->has_value());
                    NT_COMPARE(**stored, Result::Unavailable);
                    NT_COMPARE(pendingCount(), 1);
                    NT_COMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
                    NT_COMPARE(persistedBackend(dbPath, id), std::string("disconnected"));

                    // read() must also refuse while the plaintext row persists on disk.
                    const auto readAttempt = std::make_shared<std::optional<Result>>();
                    reopened.read(id, [readAttempt](Result r, std::string_view) { *readAttempt = r; });
                    NT_TRY_VERIFY(readAttempt->has_value());
                    NT_COMPARE(**readAttempt, Result::Unavailable);
                    NT_COMPARE(pendingCount(), 1);
                    NT_COMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
                } else {
                    const auto readAttempt = std::make_shared<std::optional<Result>>();
                    reopened.read(id, [readAttempt](Result r, std::string_view) { *readAttempt = r; });
                    NT_TRY_VERIFY(readAttempt->has_value());
                    NT_COMPARE(**readAttempt, Result::Unavailable);
                    NT_COMPARE(pendingCount(), 1);
                    NT_COMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
                    NT_COMPARE(persistedBackend(dbPath, id), std::string("disconnected"));

                    // store() must also refuse while the plaintext row persists on disk.
                    const auto stored = std::make_shared<std::optional<Result>>();
                    reopened.store(id, Backend::Passphrase, ScrobbleSessions::secret("replacement-token"),
                                   [stored](Result r) { *stored = r; });
                    NT_TRY_VERIFY(stored->has_value());
                    NT_COMPARE(**stored, Result::Unavailable);
                    NT_COMPARE(pendingCount(), 1);
                    NT_COMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
                }

                // Lifting the trigger completes cleanup, retires the intent, and allows recovery.
                NT_VERIFY(execSql("DROP TRIGGER skip_app_settings_delete"));

                if (storeFirst) {
                    const auto stored = std::make_shared<std::optional<Result>>();
                    reopened.store(id, Backend::Passphrase, ScrobbleSessions::secret("replacement-token"),
                                   [stored](Result r) { *stored = r; });
                    NT_TRY_VERIFY(stored->has_value());
                    NT_COMPARE(**stored, Result::Ok);
                    NT_COMPARE(pendingCount(), 0);
                    NT_VERIFY(!sqlLegacyValue().has_value());
                    NT_COMPARE(persistedBackend(dbPath, id), std::string("passphrase"));

                    const auto readBack = std::make_shared<std::optional<std::pair<Result, std::string>>>();
                    reopened.read(id, [readBack](Result r, std::string_view bytes) {
                        *readBack = {r, std::string(bytes)};
                    });
                    NT_TRY_VERIFY(readBack->has_value());
                    NT_COMPARE((*readBack)->first, Result::Ok);
                    NT_COMPARE((*readBack)->second, std::string("replacement-token"));
                } else {
                    const auto recovered = std::make_shared<std::optional<Result>>();
                    reopened.read(id, [recovered](Result r, std::string_view) { *recovered = r; });
                    NT_TRY_VERIFY(recovered->has_value());
                    NT_COMPARE(**recovered, Result::Missing);
                    NT_COMPARE(pendingCount(), 0);
                    NT_VERIFY(!sqlLegacyValue().has_value());
                    NT_COMPARE(persistedBackend(dbPath, id), std::string("disconnected"));
                }
            }
        }
    }

    void newTokenReplacesTheSignInInTheChosenStorage()
    {
        Storage profile;
        NT_COMPARE(profile.store(Backend::SessionMemory, "first-token"), Result::Ok);
        const auto oldSlot = profile.slot();

        NT_COMPARE(profile.store(Backend::Passphrase, "second-token"), Result::Ok);
        NT_COMPARE(profile.sessions->status(profile.id).backend, std::optional<Backend>(Backend::Passphrase));
        NT_COMPARE(profile.token(), std::string("second-token"));
        NT_COMPARE(profile.held(Backend::SessionMemory, oldSlot), Result::Missing);
        NT_VERIFY(!profile.sessions->status(profile.id).leftover);
        NT_VERIFY(profile.column("SELECT slot FROM scrobbler_session_retired").empty());
        // The choice for one scrobbler leaves the shared default alone.
        NT_COMPARE(profile.secrets->status().backend, Backend::Keyring);
    }

    void moveKeepsTheTokenAndEmptiesTheOldStorage()
    {
        Storage profile;
        NT_COMPARE(profile.move(Backend::Passphrase), Result::Missing);
        NT_COMPARE(profile.store(Backend::SessionMemory, "moving-token"), Result::Ok);
        const auto memorySlot = profile.slot();

        NT_COMPARE(profile.move(Backend::Passphrase), Result::Ok);
        const auto vaultSlot = profile.slot();
        NT_COMPARE(profile.token(), std::string("moving-token"));
        NT_COMPARE(profile.sessions->status(profile.id).backend, std::optional<Backend>(Backend::Passphrase));
        NT_COMPARE(profile.held(Backend::SessionMemory, memorySlot), Result::Missing);

        // A repeat has nothing left to do, and a reopened profile agrees.
        NT_COMPARE(profile.move(Backend::Passphrase), Result::Ok);
        NT_COMPARE(profile.slot(), vaultSlot);
        profile.reopen();
        NT_COMPARE(profile.token(), std::string("moving-token"));

        NT_COMPARE(profile.move(Backend::SessionMemory), Result::Ok);
        NT_COMPARE(profile.token(), std::string("moving-token"));
        NT_COMPARE(profile.held(Backend::Passphrase, vaultSlot), Result::Missing);
        NT_VERIFY(profile.column("SELECT slot FROM scrobbler_session_retired").empty());
        NT_COMPARE(profile.secrets->status().backend, Backend::Keyring);
    }

    void moveFromPlayerSettingsRemovesTheSettingsRow()
    {
        Storage profile;
        const auto key = ScrobbleSessions::legacyKey(profile.id);
        NT_VERIFY(profile.db.setSetting(key, "settings-token"));
        NT_COMPARE(profile.move(Backend::Passphrase), Result::Ok);
        NT_COMPARE(profile.token(), std::string("settings-token"));
        NT_VERIFY(profile.db.setting(key).empty());
        NT_VERIFY(!sqlLegacyValueOn(profile.dbPath, key).has_value());
        NT_VERIFY(!profile.sessions->status(profile.id).leftover);
    }

    void moveToALockedVaultKeepsTheOldSignIn()
    {
        Storage profile;
        NT_COMPARE(profile.store(Backend::SessionMemory, "kept-token"), Result::Ok);
        profile.secrets->lockVault();
        NT_COMPARE(profile.move(Backend::Passphrase), Result::Locked);
        NT_COMPARE(profile.store(Backend::Passphrase, "refused-token"), Result::Locked);
        NT_COMPARE(profile.token(), std::string("kept-token"));
        NT_COMPARE(profile.sessions->status(profile.id).backend, std::optional<Backend>(Backend::SessionMemory));
        // Nothing was written, so nothing is reported as left behind.
        NT_VERIFY(!profile.sessions->status(profile.id).leftover);
    }

    void moveThatCannotPublishKeepsTheOldSignIn()
    {
        Storage profile;
        NT_COMPARE(profile.store(Backend::SessionMemory, "kept-token"), Result::Ok);
        NT_VERIFY(execSqlOn(profile.dbPath,
            "CREATE TABLE seen_slots(slot TEXT);"
            "CREATE TRIGGER note_slot AFTER INSERT ON scrobbler_session_retired "
            "BEGIN INSERT INTO seen_slots VALUES(new.slot); END;"
            "CREATE TRIGGER reject_route BEFORE UPDATE ON scrobbler_session_routes "
            "BEGIN SELECT RAISE(ABORT, 'blocked'); END"));
        NT_COMPARE(profile.move(Backend::Passphrase), Result::Unavailable);
        NT_COMPARE(profile.token(), std::string("kept-token"));
        NT_COMPARE(profile.sessions->status(profile.id).backend, std::optional<Backend>(Backend::SessionMemory));
        const auto attempted = profile.column("SELECT slot FROM seen_slots");
        NT_COMPARE(attempted.size(), std::size_t(1));
        NT_COMPARE(profile.held(Backend::Passphrase, attempted.at(0)), Result::Missing);
        NT_VERIFY(!profile.sessions->status(profile.id).leftover);

        NT_VERIFY(execSqlOn(profile.dbPath, "DROP TRIGGER reject_route"));
        NT_COMPARE(profile.move(Backend::Passphrase), Result::Ok);
        NT_COMPARE(profile.token(), std::string("kept-token"));
    }

    void moveReportsAnOldCopyUntilARepeatRemovesIt()
    {
        Storage profile;
        NT_COMPARE(profile.store(Backend::Passphrase, "half-moved-token"), Result::Ok);
        const auto oldSlot = profile.slot();
        profile.vaultWritable(false);
        NT_COMPARE(profile.move(Backend::SessionMemory), Result::Ok);
        NT_COMPARE(profile.token(), std::string("half-moved-token"));
        NT_COMPARE(profile.held(Backend::Passphrase, oldSlot), Result::Ok);

        const auto unfinished = [&] {
            const auto status = profile.sessions->status(profile.id);
            return status.leftover && status.leftoverBackend == Backend::Passphrase
                && status.backend == Backend::SessionMemory;
        };
        NT_VERIFY(unfinished());
        profile.reopen();
        NT_VERIFY(unfinished());
        NT_COMPARE(profile.move(Backend::SessionMemory), Result::Ok);
        NT_VERIFY(unfinished());

        profile.vaultWritable(true);
        NT_COMPARE(profile.move(Backend::SessionMemory), Result::Ok);
        NT_VERIFY(!profile.sessions->status(profile.id).leftover);
        NT_COMPARE(profile.held(Backend::Passphrase, oldSlot), Result::Missing);
        NT_COMPARE(profile.token(), std::string("half-moved-token"));
    }

    void moveInterruptedBeforePublicationIsFinishedByARepeat()
    {
        Storage profile;
        NT_COMPARE(profile.store(Backend::SessionMemory, "interrupted-token"), Result::Ok);
        const std::string orphan = "0a0a0a0a-0b0b-4c0c-8d0d-0e0e0e0e0e0e";
        const auto interrupt = [&] {
            NT_VERIFY(execSqlOn(profile.dbPath, "INSERT INTO scrobbler_session_retired VALUES('listenbrainz','passphrase','"
                                                    + orphan + "')"));
            NT_COMPARE(profile.slotOperation(Backend::Passphrase, orphan, ExtensionSecrets::HostOperation::Copy,
                                             "interrupted-token"), Result::Ok);
            profile.reopen();
        };

        interrupt();
        NT_COMPARE(profile.token(), std::string("interrupted-token"));
        NT_COMPARE(profile.move(Backend::Passphrase), Result::Ok);
        NT_COMPARE(profile.held(Backend::Passphrase, orphan), Result::Missing);
        NT_COMPARE(profile.token(), std::string("interrupted-token"));
        NT_VERIFY(!profile.sessions->status(profile.id).leftover);

        // The sweep at startup also removes it, and leaves the active slot alone.
        interrupt();
        profile.sessions->sweepRetired();
        NT_TRY_VERIFY(!profile.sessions->status(profile.id).leftover);
        NT_COMPARE(profile.held(Backend::Passphrase, orphan), Result::Missing);
        NT_COMPARE(profile.token(), std::string("interrupted-token"));
    }

    // A player without the retired list reuses the slot, or the settings row,
    // that an interrupted change recorded for deletion.
    void aRetiredCopyInUseIsKept()
    {
        for (const std::string storage : {"passphrase", "settings"}) {
            Storage profile;
            const auto key = ScrobbleSessions::legacyKey(profile.id);
            std::string olderPlayer = "INSERT INTO scrobbler_session_retired VALUES('listenbrainz','" + storage + "','initial');"
                "CREATE TRIGGER keep_record BEFORE DELETE ON scrobbler_session_retired BEGIN SELECT RAISE(ABORT, 'kept'); END;";
            if (storage == "settings") {
                NT_VERIFY(profile.db.setSetting(key, "older-token"));
            } else {
                NT_COMPARE(profile.slotOperation(Backend::Passphrase, "initial", ExtensionSecrets::HostOperation::Copy,
                                                 "older-token"), Result::Ok);
                olderPlayer += "INSERT INTO scrobbler_session_routes VALUES('listenbrainz','passphrase','initial','');";
            }
            NT_VERIFY(execSqlOn(profile.dbPath, olderPlayer));
            // The record cannot be dropped at first, so the deletion itself has to refuse.
            profile.reopen();
            profile.sessions->sweepRetired();
            NT_WAIT(100);
            NT_COMPARE(profile.token(), std::string("older-token"));

            NT_VERIFY(execSqlOn(profile.dbPath, "DROP TRIGGER keep_record"));
            profile.reopen();
            NT_VERIFY(!profile.sessions->status(profile.id).leftover);
            NT_VERIFY(profile.column("SELECT slot FROM scrobbler_session_retired").empty());
            profile.sessions->sweepRetired();
            NT_WAIT(100);
            NT_COMPARE(profile.token(), std::string("older-token"));
        }
    }

    void settingsTakeOverWithTheirSignInOrNotAtAll()
    {
        Storage profile;
        const auto save = [&](Backend backend, const char *token) {
            return profile.finish([&](auto done) {
                profile.sessions->store(profile.id, backend, ScrobbleSessions::secret(token), done, {}, {}, [] {
                    return ScrobbleSessions::SettingRows{{"test.address", "second"}, {"test.user", std::nullopt}};
                });
            });
        };
        const auto rows = [&] { return profile.column("SELECT key || '=' || value FROM app_settings WHERE key LIKE 'test.%'"); };
        const std::vector<std::string> before{"test.address=first", "test.user=listener"};
        const auto unchanged = [&] {
            NT_VERIFY(rows() == before);
            NT_COMPARE(profile.db.setting("test.address"), std::string("first"));
            NT_COMPARE(profile.db.setting("test.user"), std::string("listener"));
            NT_COMPARE(profile.token(), std::string("old-token"));
        };
        NT_COMPARE(profile.store(Backend::SessionMemory, "old-token"), Result::Ok);
        NT_VERIFY(profile.db.setSetting("test.address", "first") && profile.db.setSetting("test.user", "listener"));
        NT_TRY_VERIFY(rows() == before);

        profile.secrets->lockVault();
        NT_TRY_VERIFY(!profile.secrets->vaultState().unlocked);
        NT_COMPARE(save(Backend::Passphrase, "new-token"), Result::Locked);
        unchanged();
        // The route, then one of its settings, cannot be written.
        for (const char *blocked : {"UPDATE ON scrobbler_session_routes", "DELETE ON app_settings"}) {
            NT_VERIFY(execSqlOn(profile.dbPath, "CREATE TRIGGER blocked BEFORE " + std::string(blocked)
                                                    + " BEGIN SELECT RAISE(ABORT, 'blocked'); END"));
            NT_COMPARE(save(Backend::SessionMemory, "new-token"), Result::Unavailable);
            unchanged();
            NT_VERIFY(execSqlOn(profile.dbPath, "DROP TRIGGER blocked"));
        }

        // The commit that moves the route also holds the settings.
        NT_VERIFY(execSqlOn(profile.dbPath,
            "CREATE TABLE seen(rows INTEGER);"
            "CREATE TRIGGER note BEFORE DELETE ON app_settings WHEN old.key = 'test.user' BEGIN INSERT INTO seen "
            "SELECT count(*) FROM scrobbler_session_retired; END"));
        NT_COMPARE(save(Backend::SessionMemory, "new-token"), Result::Ok);
        NT_VERIFY(rows() == std::vector<std::string>{"test.address=second"});
        NT_COMPARE(profile.column("SELECT rows FROM seen").at(0), std::string("1"));
        NT_COMPARE(profile.db.setting("test.address"), std::string("second"));
        NT_COMPARE(profile.db.setting("test.user"), std::string());
        NT_COMPARE(profile.token(), std::string("new-token"));
    }

    void repliesAfterTheEndTouchNothing()
    {
        Storage profile;
        NT_COMPARE(profile.store(Backend::Passphrase, "surviving-token"), Result::Ok);
        const std::string orphan = "0a0a0a0a-0b0b-4c0c-8d0d-0e0e0e0e0e0e";
        const auto recorded = [&] { return profile.column("SELECT slot FROM scrobbler_session_retired"); };
        int completions = 0;
        const auto end = [&](auto start) {
            NT_VERIFY(execSqlOn(profile.dbPath, "INSERT OR IGNORE INTO scrobbler_session_retired "
                                                "VALUES('listenbrainz','passphrase','" + orphan + "')"));
            profile.reopen();
            start();
            profile.sessions.reset();
            // The queue is in order, so this answer comes after every earlier one.
            (void)profile.held(Backend::Passphrase, orphan);
            NT_WAIT(20);
            NT_COMPARE(completions, 0);
            NT_COMPARE(recorded(), std::vector<std::string>{orphan});
        };
        const auto count = [&](Result) { ++completions; };
        end([&] { profile.sessions->sweepRetired(); });
        end([&] { profile.sessions->move(profile.id, Backend::SessionMemory, count); });
        end([&] { profile.sessions->move(profile.id, Backend::Passphrase, count); });
        end([&] { profile.sessions->store(profile.id, Backend::Passphrase, ScrobbleSessions::secret("late"), count); });

        profile.reopen();
        profile.sessions->sweepRetired();
        NT_TRY_VERIFY(recorded().empty());
        NT_COMPARE(profile.token(), std::string("surviving-token"));
    }

    void moveRemovesThePlainCopyOfAnAdoptedSignIn()
    {
        for (const Backend target : {Backend::Passphrase, Backend::SessionMemory}) {
            Storage profile;
            const auto key = ScrobbleSessions::legacyKey(profile.id);
            NT_VERIFY(profile.db.setSetting(key, "adopted-token"));
            NT_COMPARE(profile.adopt(Backend::Passphrase), Result::Ok);
            NT_COMPARE(profile.db.setting(key), std::string("adopted-token"));

            // Saving a new token and moving a retained profile leave the row alone.
            NT_COMPARE(profile.store(Backend::Passphrase, "newer-token"), Result::Ok);
            profile.reopen([&profile](const std::string &name) { return profile.db.setting(name); });
            NT_COMPARE(profile.move(Backend::SessionMemory), Result::Ok);
            NT_COMPARE(profile.move(Backend::Passphrase), Result::Ok);
            NT_COMPARE(profile.db.setting(key), std::string("adopted-token"));
            profile.reopen();

            // The row goes with the change of storage or not at all.
            NT_VERIFY(execSqlOn(profile.dbPath, "CREATE TRIGGER reject_plain BEFORE INSERT ON scrobbler_session_retired "
                "WHEN new.backend = 'settings' BEGIN SELECT RAISE(ABORT, 'blocked'); END"));
            NT_COMPARE(profile.move(target), Result::Unavailable);
            NT_COMPARE(profile.sessions->status(profile.id).backend, std::optional<Backend>(Backend::Passphrase));
            NT_COMPARE(profile.token(), std::string("newer-token"));
            NT_COMPARE(profile.db.setting(key), std::string("adopted-token"));
            NT_VERIFY(execSqlOn(profile.dbPath, "DROP TRIGGER reject_plain"));

            NT_COMPARE(profile.move(target), Result::Ok);
            NT_VERIFY(!sqlLegacyValueOn(profile.dbPath, key).has_value());
            NT_VERIFY(!profile.sessions->status(profile.id).leftover);
            NT_COMPARE(profile.token(), std::string("newer-token"));
        }
    }

    void movingBackAfterARestartKeepsTheSignIn()
    {
        Storage profile;
        NT_COMPARE(profile.store(Backend::Passphrase, "returning-token"), Result::Ok);
        const auto firstSlot = profile.slot();
        NT_VERIFY(firstSlot != "initial");
        profile.vaultWritable(false);
        NT_COMPARE(profile.move(Backend::SessionMemory), Result::Ok);
        profile.vaultWritable(true);
        profile.reopen();
        NT_VERIFY(profile.sessions->status(profile.id).leftover);

        NT_COMPARE(profile.move(Backend::Passphrase), Result::Ok);
        profile.reopen();
        profile.sessions->sweepRetired();
        NT_WAIT(100);
        NT_COMPARE(profile.token(), std::string("returning-token"));
        NT_COMPARE(profile.held(Backend::Passphrase, firstSlot), Result::Missing);
        NT_VERIFY(profile.column("SELECT slot FROM scrobbler_session_retired").empty());
    }

    void disconnectRemovesALeftoverCopy()
    {
        Storage profile;
        NT_COMPARE(profile.store(Backend::Passphrase, "leftover-token"), Result::Ok);
        const auto oldSlot = profile.slot();
        profile.vaultWritable(false);
        NT_COMPARE(profile.move(Backend::SessionMemory), Result::Ok);
        NT_COMPARE(profile.disconnect(), Result::Ok);
        NT_VERIFY(!profile.sessions->status(profile.id).backend.has_value());
        NT_VERIFY(profile.sessions->status(profile.id).leftover);

        profile.vaultWritable(true);
        NT_COMPARE(profile.disconnect(), Result::Ok);
        NT_VERIFY(!profile.sessions->status(profile.id).leftover);
        NT_COMPARE(profile.held(Backend::Passphrase, oldSlot), Result::Missing);
    }

    void routeAndDisconnectWriteVerificationRejectsRaiseIgnoreTriggers()
    {
        nt::ScopedEnv tokenEnv("LISTENBRAINZ_TOKEN", "synthetic-env-raise-ignore-token");

        nt::TempDir dir("scrobble-sessions-ri-");
        NT_VERIFY(dir.isValid());
        const auto dbPath = dir.filePath("library.sqlite");
        const std::string dbPathStd = dbPath.string();
        const auto stateDir = dir.filePath("state");
        NT_VERIFY(dir.mkpath("state"));
        NT_COMPARE(::chmod(stateDir.c_str(), 0700), 0);

        Database db("sessions-raise-ignore-" + nt::randomUuid());
        NT_VERIFY2(db.open(dbPathStd), db.lastError());
        ExtensionSecrets secrets({dir.pathString()}, stateDir.string(), Backend::Passphrase);
        secrets.openVault(true, ExtensionSecrets::passphrase("raise-ignore-passphrase"));
        NT_TRY_VERIFY(secrets.vaultState().unlocked);

        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const auto execSql = [&](std::string_view sql) { return execSqlOn(dbPath, sql); };
        const auto tableCount = [&](std::string_view table) { return tableCountOn(dbPath, table); };

        // 1. Ordinary profile using only LISTENBRAINZ_TOKEN: BEFORE INSERT RAISE(IGNORE)
        // on scrobbler_session_routes or scrobbler_session_disconnects must make
        // disconnect() fail atomically instead of claiming success and losing suppression.
        {
            ScrobbleSessions sessions(db, secrets, dbPathStd);
            NT_VERIFY(sessions.status(id).environmentActive);

            NT_VERIFY(execSql("CREATE TRIGGER skip_route_ins BEFORE INSERT ON scrobbler_session_routes "
                              "BEGIN SELECT RAISE(IGNORE); END"));
            const auto discRouteSkip = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [discRouteSkip](Result r) { *discRouteSkip = r; });
            NT_TRY_VERIFY(discRouteSkip->has_value());
            NT_COMPARE(**discRouteSkip, Result::Unavailable);
            NT_VERIFY(sessions.status(id).environmentActive);
            NT_COMPARE(tableCount("scrobbler_session_routes"), 0);
            NT_COMPARE(tableCount("scrobbler_session_disconnects"), 0);
            NT_VERIFY(execSql("DROP TRIGGER skip_route_ins"));

            // Reopening still reflects the environment token because disconnect did not commit.
            {
                ScrobbleSessions reopened(db, secrets, dbPathStd);
                const auto readEnv = std::make_shared<std::optional<std::pair<Result, std::string>>>();
                reopened.read(id, [readEnv](Result r, std::string_view bytes) {
                    *readEnv = {r, std::string(bytes)};
                }, /*upload=*/true);
                NT_TRY_VERIFY(readEnv->has_value());
                NT_COMPARE((*readEnv)->first, Result::Ok);
                NT_COMPARE((*readEnv)->second, std::string("synthetic-env-raise-ignore-token"));
            }

            // Suppressing scrobbler_session_disconnects INSERT inside publish() must roll back
            // the entire publication transaction so no route row leaks without its pending marker.
            NT_VERIFY(execSql("CREATE TRIGGER skip_disc_ins BEFORE INSERT ON scrobbler_session_disconnects "
                              "BEGIN SELECT RAISE(IGNORE); END"));
            const auto discMarkerSkip = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [discMarkerSkip](Result r) { *discMarkerSkip = r; });
            NT_TRY_VERIFY(discMarkerSkip->has_value());
            NT_COMPARE(**discMarkerSkip, Result::Unavailable);
            NT_VERIFY(sessions.status(id).environmentActive);
            NT_COMPARE(tableCount("scrobbler_session_routes"), 0);
            NT_COMPARE(tableCount("scrobbler_session_disconnects"), 0);
            NT_VERIFY(execSql("DROP TRIGGER skip_disc_ins"));

            // Control: with no triggers, disconnect persists disconnected and suppresses env on restart.
            const auto discOk = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [discOk](Result r) { *discOk = r; });
            NT_TRY_VERIFY(discOk->has_value());
            NT_COMPARE(**discOk, Result::Ok);
            NT_VERIFY(!sessions.status(id).environmentActive);
            NT_COMPARE(persistedBackend(dbPath, id), std::string("disconnected"));
            NT_COMPARE(tableCount("scrobbler_session_disconnects"), 0);

            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto readAfter = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readAfter](Result r, std::string_view) { *readAfter = r; }, /*upload=*/true);
            NT_TRY_VERIFY(readAfter->has_value());
            NT_COMPARE(**readAfter, Result::Missing);
        }

        // 2. store() must reject BEFORE INSERT and BEFORE UPDATE RAISE(IGNORE) on
        // scrobbler_session_routes and preserve the prior active route on rotation failure.
        NT_VERIFY(execSql("DELETE FROM scrobbler_session_routes"));
        {
            ScrobbleSessions sessions(db, secrets, dbPathStd);
            NT_VERIFY(execSql("CREATE TRIGGER skip_store_route_ins BEFORE INSERT ON scrobbler_session_routes "
                              "BEGIN SELECT RAISE(IGNORE); END"));
            const auto storeInsFail = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::Passphrase, ScrobbleSessions::secret("token-v1"),
                           [storeInsFail](Result r) { *storeInsFail = r; });
            NT_TRY_VERIFY(storeInsFail->has_value());
            NT_COMPARE(**storeInsFail, Result::Unavailable);
            NT_COMPARE(tableCount("scrobbler_session_routes"), 0);
            NT_VERIFY(execSql("DROP TRIGGER skip_store_route_ins"));

            const auto storeV1 = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::Passphrase, ScrobbleSessions::secret("token-v1"),
                           [storeV1](Result r) { *storeV1 = r; });
            NT_TRY_VERIFY(storeV1->has_value());
            NT_COMPARE(**storeV1, Result::Ok);
            NT_COMPARE(persistedBackend(dbPath, id), std::string("passphrase"));

            NT_VERIFY(execSql("CREATE TRIGGER skip_store_route_upd BEFORE UPDATE ON scrobbler_session_routes "
                              "BEGIN SELECT RAISE(IGNORE); END"));
            const auto rotateFail = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::Passphrase, ScrobbleSessions::secret("token-v2"),
                           [rotateFail](Result r) { *rotateFail = r; });
            NT_TRY_VERIFY(rotateFail->has_value());
            NT_COMPARE(**rotateFail, Result::Unavailable);
            NT_VERIFY(execSql("DROP TRIGGER skip_store_route_upd"));

            // Original slot and token must stay intact after skipped rotation update.
            const auto readV1 = std::make_shared<std::optional<std::pair<Result, std::string>>>();
            sessions.read(id, [readV1](Result r, std::string_view bytes) {
                *readV1 = {r, std::string(bytes)};
            });
            NT_TRY_VERIFY(readV1->has_value());
            NT_COMPARE((*readV1)->first, Result::Ok);
            NT_COMPARE((*readV1)->second, std::string("token-v1"));

            // 3. disconnect() on an active backend must refuse BEFORE INSERT RAISE(IGNORE)
            // on scrobbler_session_disconnects before deleting the secret.
            NT_VERIFY(execSql("CREATE TRIGGER skip_mark_disc_ins BEFORE INSERT ON scrobbler_session_disconnects "
                              "BEGIN SELECT RAISE(IGNORE); END"));
            const auto discMarkSkip = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [discMarkSkip](Result r) { *discMarkSkip = r; });
            NT_TRY_VERIFY(discMarkSkip->has_value());
            NT_COMPARE(**discMarkSkip, Result::Unavailable);
            NT_COMPARE(tableCount("scrobbler_session_disconnects"), 0);
            NT_VERIFY(execSql("DROP TRIGGER skip_mark_disc_ins"));

            const auto readStillV1 = std::make_shared<std::optional<std::pair<Result, std::string>>>();
            sessions.read(id, [readStillV1](Result r, std::string_view bytes) {
                *readStillV1 = {r, std::string(bytes)};
            });
            NT_TRY_VERIFY(readStillV1->has_value());
            NT_COMPARE((*readStillV1)->first, Result::Ok);
            NT_COMPARE((*readStillV1)->second, std::string("token-v1"));

            // 4. disconnect() after backend delete must refuse BEFORE UPDATE RAISE(IGNORE)
            // on scrobbler_session_routes and keep the pending disconnect durable across
            // both read() and store() recovery until the trigger is lifted.
            NT_VERIFY(execSql("CREATE TRIGGER skip_disc_route_upd BEFORE UPDATE ON scrobbler_session_routes "
                              "BEGIN SELECT RAISE(IGNORE); END"));
            const auto discRouteUpdSkip = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [discRouteUpdSkip](Result r) { *discRouteUpdSkip = r; });
            NT_TRY_VERIFY(discRouteUpdSkip->has_value());
            NT_COMPARE(**discRouteUpdSkip, Result::Unavailable);
            NT_COMPARE(tableCount("scrobbler_session_disconnects"), 1);
            NT_COMPARE(persistedBackend(dbPath, id), std::string("passphrase"));
        }

        // Reopen with skip_disc_route_upd still installed: both read() and store() must fail.
        {
            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto readBlocked = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readBlocked](Result r, std::string_view) { *readBlocked = r; });
            NT_TRY_VERIFY(readBlocked->has_value());
            NT_COMPARE(**readBlocked, Result::Unavailable);
            NT_COMPARE(tableCount("scrobbler_session_disconnects"), 1);

            const auto storeBlocked = std::make_shared<std::optional<Result>>();
            reopened.store(id, Backend::Passphrase, ScrobbleSessions::secret("token-v3"),
                           [storeBlocked](Result r) { *storeBlocked = r; });
            NT_TRY_VERIFY(storeBlocked->has_value());
            NT_COMPARE(**storeBlocked, Result::Unavailable);
            NT_COMPARE(tableCount("scrobbler_session_disconnects"), 1);
        }
        NT_VERIFY(execSql("DROP TRIGGER skip_disc_route_upd"));

        // 5. BEFORE DELETE RAISE(IGNORE) on scrobbler_session_disconnects must prevent
        // retiring pending disconnect markers during both read() recovery and pre-delete recovery.
        NT_VERIFY(execSql("CREATE TRIGGER skip_disc_del BEFORE DELETE ON scrobbler_session_disconnects "
                          "BEGIN SELECT RAISE(IGNORE); END"));
        {
            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto readDelSkip = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readDelSkip](Result r, std::string_view) { *readDelSkip = r; });
            NT_TRY_VERIFY(readDelSkip->has_value());
            NT_COMPARE(**readDelSkip, Result::Unavailable);
            NT_COMPARE(tableCount("scrobbler_session_disconnects"), 1);
            NT_COMPARE(persistedBackend(dbPath, id), std::string("disconnected"));
        }
        NT_VERIFY(execSql("DROP TRIGGER skip_disc_del"));

        {
            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto readRecovered = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readRecovered](Result r, std::string_view) { *readRecovered = r; });
            NT_TRY_VERIFY(readRecovered->has_value());
            NT_COMPARE(**readRecovered, Result::Missing);
            NT_COMPARE(tableCount("scrobbler_session_disconnects"), 0);

            // Pre-delete crash recovery via read() must also fail when pending disconnect deletion is skipped.
            const auto storeV3 = std::make_shared<std::optional<Result>>();
            reopened.store(id, Backend::Passphrase, ScrobbleSessions::secret("token-v3"),
                           [storeV3](Result r) { *storeV3 = r; });
            NT_TRY_VERIFY(storeV3->has_value());
            NT_COMPARE(**storeV3, Result::Ok);
        }
        NT_VERIFY(execSql(
            "INSERT INTO scrobbler_session_disconnects(id, backend, slot, clear_legacy) "
            "SELECT id, backend, slot, 1 FROM scrobbler_session_routes WHERE id = '" + id + "'"));
        NT_VERIFY(execSql("CREATE TRIGGER skip_predelete_del BEFORE DELETE ON scrobbler_session_disconnects "
                          "BEGIN SELECT RAISE(IGNORE); END"));
        {
            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto readPreDelFail = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readPreDelFail](Result r, std::string_view) { *readPreDelFail = r; });
            NT_TRY_VERIFY(readPreDelFail->has_value());
            NT_COMPARE(**readPreDelFail, Result::Unavailable);
            NT_COMPARE(tableCount("scrobbler_session_disconnects"), 1);

            NT_VERIFY(execSql("DROP TRIGGER skip_predelete_del"));
            const auto readPreDelOk = std::make_shared<std::optional<std::pair<Result, std::string>>>();
            reopened.read(id, [readPreDelOk](Result r, std::string_view bytes) {
                *readPreDelOk = {r, std::string(bytes)};
            });
            NT_TRY_VERIFY(readPreDelOk->has_value());
            NT_COMPARE((*readPreDelOk)->first, Result::Ok);
            NT_COMPARE((*readPreDelOk)->second, std::string("token-v3"));
            NT_COMPARE(tableCount("scrobbler_session_disconnects"), 0);
        }
    }
};

NT_MAIN(ScrobbleSessionsTest)
