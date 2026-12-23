#include "db/Database.h"
#include "db/SettingsMirror.h"
#include "TestSqlUtilQt.h"
#include "extensions/ExtensionSecrets.h"
#include "scrobble/ScrobbleDestination.h"
#include "scrobble/ScrobbleSessions.h"

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

#include <atomic>
#include <chrono>
#include <optional>
#include <sys/stat.h>
#include <thread>

using namespace Qt::StringLiterals;

namespace {

using Backend = ExtensionSecretBackend;
using Result = ScrobbleSessions::Result;

// Holds a SQLite write transaction on `path` until `holdMs` elapses, signaling
// `locked` once BEGIN IMMEDIATE has acquired the write lock.
std::jthread holdWriteLock(const QString &path, int holdMs, std::atomic_bool &locked, std::atomic_bool &ok)
{
    return std::jthread([path, holdMs, &locked, &ok] {
        bool acquired = false;
        muzaiten::native::SqliteOpenOptions opts;
        opts.busyTimeoutMs = 5000;
        if (auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path), opts)) {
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

QString persistedBackend(const QString &path, const std::string &id)
{
    QString backend;
    muzaiten::native::SqliteOpenOptions opts;
    opts.readOnly = true;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.busyTimeoutMs = 5000;
    if (auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path), opts)) {
        if (auto query = db->prepare("SELECT backend FROM scrobbler_session_routes WHERE id = ?")) {
            query->bind(1, id);
            if (auto r = query->step(); r && *r) backend = QString::fromStdString(SqlUtil::columnString(*query, 0));
        }
    }
    return backend;
}

bool execSqlOn(const QString &dbPath, const QString &sql)
{
    auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath));
    return db.has_value() && db->exec(SqlUtil::toUtf8(sql)).has_value();
}

int tableCountOn(const QString &dbPath, const QString &table)
{
    int count = -1;
    if (auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath))) {
        if (auto q = db->prepare(SqlUtil::toUtf8(u"SELECT COUNT(*) FROM "_s + table))) {
            if (auto r = q->step(); r && *r) count = q->columnInt(0);
        }
    }
    return count;
}

std::optional<std::string> sqlLegacyValueOn(const QString &dbPath, const std::string &key)
{
    std::optional<std::string> found;
    if (auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath))) {
        if (auto q = db->prepare("SELECT value FROM app_settings WHERE key = ?")) {
            q->bind(1, key);
            if (auto r = q->step(); r && *r) found = q->columnText(0);
        }
    }
    return found;
}

} // namespace

class ScrobbleSessionsTest final : public QObject {
    Q_OBJECT

private slots:
    void openWaitsForConcurrentWriteLock()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(u"library.sqlite"_s);
        const std::string dbPathStd = dbPath.toStdString();
        Database db(("sessions-open-test-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString()));
        QVERIFY2(db.open(dbPathStd), db.lastError().c_str());
        ExtensionSecrets secrets({dir.path().toStdString()}, dir.filePath(u"state"_s).toStdString(), Backend::SessionMemory);

        std::atomic_bool locked{false};
        std::atomic_bool lockOk{false};
        auto holder = holdWriteLock(dbPath, 200, locked, lockOk);
        QTRY_VERIFY(locked.load());
        QVERIFY(lockOk.load());

        // ScrobbleSessions creates scrobbler_session_routes on first open; it
        // must wait through the brief concurrent write lock instead of failing
        // immediately with SQLITE_BUSY and staying permanently unready.
        ScrobbleSessions sessions(db, secrets, dbPathStd);
        holder.join();

        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        QCOMPARE(sessions.status(id).result, Result::Missing);

        const auto stored = std::make_shared<std::optional<Result>>();
        sessions.store(id, Backend::SessionMemory, ScrobbleSessions::secret("synthetic-token"),
                       [stored](Result r) { *stored = r; });
        QTRY_VERIFY(stored->has_value());
        QCOMPARE(**stored, Result::Ok);
        QCOMPARE(persistedBackend(dbPath, id), u"session-memory"_s);
    }

    void publishWaitsForConcurrentWriteLock()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(u"library.sqlite"_s);
        const std::string dbPathStd = dbPath.toStdString();
        Database db("sessions-publish-test-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
        QVERIFY2(db.open(dbPathStd), db.lastError().c_str());
        ExtensionSecrets secrets({dir.path().toStdString()}, dir.filePath(u"state"_s).toStdString(), Backend::SessionMemory);
        ScrobbleSessions sessions(db, secrets, dbPathStd);

        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        QCOMPARE(sessions.status(id).result, Result::Missing);

        {
            std::atomic_bool locked{false};
            std::atomic_bool lockOk{false};
            auto holder = holdWriteLock(dbPath, 200, locked, lockOk);
            QTRY_VERIFY(locked.load());
            QVERIFY(lockOk.load());

            const auto stored = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::SessionMemory, ScrobbleSessions::secret("synthetic-token-1"),
                           [stored](Result r) { *stored = r; });
            QTRY_VERIFY(stored->has_value());
            holder.join();
            QCOMPARE(**stored, Result::Ok);
            QCOMPARE(persistedBackend(dbPath, id), u"session-memory"_s);
        }

        {
            std::atomic_bool locked{false};
            std::atomic_bool lockOk{false};
            auto holder = holdWriteLock(dbPath, 200, locked, lockOk);
            QTRY_VERIFY(locked.load());
            QVERIFY(lockOk.load());

            const auto disconnected = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
            QTRY_VERIFY(disconnected->has_value());
            holder.join();
            QCOMPARE(**disconnected, Result::Ok);
            QCOMPARE(persistedBackend(dbPath, id), u"disconnected"_s);
        }
    }

    void emptyPathStaysUnavailable()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Database db("sessions-empty-path-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
        QVERIFY2(db.open(dir.filePath(u"library.sqlite"_s).toStdString()), db.lastError().c_str());
        ExtensionSecrets secrets({dir.path().toStdString()}, dir.filePath(u"state"_s).toStdString(), Backend::SessionMemory);
        ScrobbleSessions sessions(db, secrets, std::string());

        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        QCOMPARE(sessions.status(id).result, Result::Unavailable);
    }

    void disconnectTimeoutPreservesSurvivingRouteAndCredential()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(u"library.sqlite"_s);
        const std::string dbPathStd = dbPath.toStdString();
        Database db("sessions-timeout-test-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
        QVERIFY2(db.open(dbPathStd), db.lastError().c_str());
        ExtensionSecrets secrets({dir.path().toStdString()}, dir.filePath(u"state"_s).toStdString(), Backend::SessionMemory);
        ScrobbleSessions sessions(db, secrets, dbPathStd);

        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const auto stored = std::make_shared<std::optional<Result>>();
        sessions.store(id, Backend::SessionMemory, ScrobbleSessions::secret("surviving-session-token"),
                       [stored](Result r) { *stored = r; });
        QTRY_VERIFY(stored->has_value());
        QCOMPARE(**stored, Result::Ok);

        const auto readBefore = std::make_shared<std::optional<std::pair<Result, std::string>>>();
        sessions.read(id, [readBefore](Result r, std::string_view bytes) {
            *readBefore = {r, std::string(bytes)};
        });
        QTRY_VERIFY(readBefore->has_value());
        QCOMPARE((*readBefore)->first, Result::Ok);
        QCOMPARE((*readBefore)->second, std::string("surviving-session-token"));

        // Hold BEGIN IMMEDIATE past the 5000 ms busy timeout so disconnect
        // aborts during Phase 1 before touching the secret backend.
        std::atomic_bool locked{false};
        std::atomic_bool lockOk{false};
        auto holder = holdWriteLock(dbPath, 5500, locked, lockOk);
        QTRY_VERIFY(locked.load());
        QVERIFY(lockOk.load());

        const auto disconnected = std::make_shared<std::optional<Result>>();
        sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
        QTRY_VERIFY_WITH_TIMEOUT(disconnected->has_value(), 10000);
        holder.join();
        QCOMPARE(**disconnected, Result::Unavailable);

        // Surviving route and secret must both stay intact and readable.
        QCOMPARE(persistedBackend(dbPath, id), u"session-memory"_s);
        const auto readAfter = std::make_shared<std::optional<std::pair<Result, std::string>>>();
        sessions.read(id, [readAfter](Result r, std::string_view bytes) {
            *readAfter = {r, std::string(bytes)};
        });
        QTRY_VERIFY(readAfter->has_value());
        QCOMPARE((*readAfter)->first, Result::Ok);
        QCOMPARE((*readAfter)->second, std::string("surviving-session-token"));
    }

    void disconnectRecoversAcrossInterruptedTransitions()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(u"library.sqlite"_s);
        const std::string dbPathStd = dbPath.toStdString();
        Database db("sessions-recover-test-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
        QVERIFY2(db.open(dbPathStd), db.lastError().c_str());
        ExtensionSecrets secrets({dir.path().toStdString()}, dir.filePath(u"state"_s).toStdString(), Backend::SessionMemory);
        const auto id = ScrobbleDestinationConfig::listenBrainzId();

        auto pendingDisconnectCount = [&] {
            return tableCountOn(dbPath, u"scrobbler_session_disconnects"_s);
        };

        // 1. Backend delete succeeds, then final route publication fails.
        {
            ScrobbleSessions sessions(db, secrets, dbPathStd);
            const auto stored = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::SessionMemory, ScrobbleSessions::secret("token-phase3-fail"),
                           [stored](Result r) { *stored = r; });
            QTRY_VERIFY(stored->has_value());
            QCOMPARE(**stored, Result::Ok);

            QVERIFY(execSqlOn(dbPath, u"CREATE TRIGGER reject_route_update BEFORE UPDATE ON scrobbler_session_routes "
                                      "BEGIN SELECT RAISE(ABORT, 'blocked'); END"_s));

            const auto disconnected = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
            QTRY_VERIFY(disconnected->has_value());
            QCOMPARE(**disconnected, Result::Unavailable);
            QCOMPARE(pendingDisconnectCount(), 1);

            QVERIFY(execSqlOn(dbPath, u"DROP TRIGGER reject_route_update"_s));
        }

        // Reopening reconciles the pending disconnect against the missing secret
        // and durably transitions the route to disconnected.
        {
            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto readReconciled = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readReconciled](Result r, std::string_view) { *readReconciled = r; });
            QTRY_VERIFY(readReconciled->has_value());
            QCOMPARE(**readReconciled, Result::Missing);
            QCOMPARE(persistedBackend(dbPath, id), u"disconnected"_s);
            QCOMPARE(pendingDisconnectCount(), 0);
        }

        // 2. Crash after recording intent, before backend delete ran: the secret
        // still exists, so recovery clears the abandoned intent and keeps the route active.
        {
            ScrobbleSessions sessions(db, secrets, dbPathStd);
            const auto stored = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::SessionMemory, ScrobbleSessions::secret("token-pre-delete-crash"),
                           [stored](Result r) { *stored = r; });
            QTRY_VERIFY(stored->has_value());
            QCOMPARE(**stored, Result::Ok);

            auto sdb = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath));
            QVERIFY(sdb.has_value());
            auto q = sdb->prepare("INSERT INTO scrobbler_session_disconnects(id, backend, slot) "
                                  "SELECT id, backend, slot FROM scrobbler_session_routes WHERE id = ?");
            QVERIFY(q.has_value());
            q->bind(1, id);
            QVERIFY(q->exec().has_value());
        }
        {
            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto readRecovered = std::make_shared<std::optional<std::pair<Result, std::string>>>();
            reopened.read(id, [readRecovered](Result r, std::string_view bytes) {
                *readRecovered = {r, std::string(bytes)};
            });
            QTRY_VERIFY(readRecovered->has_value());
            QCOMPARE((*readRecovered)->first, Result::Ok);
            QCOMPARE((*readRecovered)->second, std::string("token-pre-delete-crash"));
            QCOMPARE(persistedBackend(dbPath, id), u"session-memory"_s);
            QCOMPARE(pendingDisconnectCount(), 0);
        }
    }

    void ordinaryDisconnectRecoveryRemovesAndFlushesLegacySetting()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(u"library.sqlite"_s);
        const std::string dbPathStd = dbPath.toStdString();
        const QString stateDir = dir.filePath(u"state"_s);
        QVERIFY(QDir().mkpath(stateDir));
        QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

        Database db("sessions-ordinary-recover-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
        QVERIFY2(db.open(dbPathStd), db.lastError().c_str());
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const std::string key = ScrobbleSessions::legacyKey(id);
        QVERIFY(db.setSetting(key, "ordinary-legacy-secret-token"));
        {
            const auto flushed = std::make_shared<std::optional<bool>>();
            db.settingsMirror()->flush({}, [flushed](bool ok) { *flushed = ok; });
            QTRY_VERIFY(flushed->has_value() && **flushed);
        }

        const auto sqlLegacyValue = [&]() { return sqlLegacyValueOn(dbPath, key); };
        const auto pendingCount = [&]() { return tableCountOn(dbPath, u"scrobbler_session_disconnects"_s); };
        const auto execSql = [&](const QString &sql) { return execSqlOn(dbPath, sql); };

        ExtensionSecrets secrets({dir.path().toStdString()}, stateDir.toStdString(), Backend::Passphrase);
        secrets.openVault(true, ExtensionSecrets::passphrase("ordinary-test-passphrase"));
        QTRY_VERIFY(secrets.vaultState().unlocked);

        {
            ScrobbleSessions sessions(db, secrets, dbPathStd);
            const auto adopted = std::make_shared<std::optional<Result>>();
            sessions.adopt(id, Backend::Passphrase, [adopted](Result r) { *adopted = r; });
            QTRY_VERIFY(adopted->has_value());
            QCOMPARE(**adopted, Result::Ok);

            QVERIFY(execSql(u"CREATE TRIGGER reject_ord_route_update BEFORE UPDATE ON scrobbler_session_routes "
                            "BEGIN SELECT RAISE(ABORT, 'route update blocked'); END"_s));
            const auto disconnected = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
            QTRY_VERIFY(disconnected->has_value());
            QCOMPARE(**disconnected, Result::Unavailable);
            QCOMPARE(pendingCount(), 1);
            QCOMPARE(sqlLegacyValue(), std::optional<std::string>("ordinary-legacy-secret-token"));
            QVERIFY(execSql(u"DROP TRIGGER reject_ord_route_update"_s));
        }

        // Block app_settings deletion temporarily to verify the pending intent
        // stays alive until the writable legacy row is actually removed and flushed.
        QVERIFY(execSql(u"CREATE TRIGGER reject_ord_legacy_delete BEFORE DELETE ON app_settings "
                        "BEGIN SELECT RAISE(ABORT, 'legacy delete blocked'); END"_s));
        {
            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto failedRecover = std::make_shared<std::optional<Result>>();
            reopened.read(id, [failedRecover](Result r, std::string_view) { *failedRecover = r; });
            QTRY_VERIFY(failedRecover->has_value());
            QCOMPARE(**failedRecover, Result::Unavailable);
            QCOMPARE(pendingCount(), 1);
            QCOMPARE(sqlLegacyValue(), std::optional<std::string>("ordinary-legacy-secret-token"));

            QVERIFY(execSql(u"DROP TRIGGER reject_ord_legacy_delete"_s));

            const auto recovered = std::make_shared<std::optional<Result>>();
            reopened.read(id, [recovered](Result r, std::string_view) { *recovered = r; });
            QTRY_VERIFY(recovered->has_value());
            QCOMPARE(**recovered, Result::Missing);
            QCOMPARE(persistedBackend(dbPath, id), u"disconnected"_s);
            QCOMPARE(pendingCount(), 0);
            QVERIFY(!sqlLegacyValue().has_value());

            const auto view = reopened.status(id);
            QVERIFY(!view.backend.has_value());
            QVERIFY(!view.legacy);
            QVERIFY(!view.legacyActive);
            QVERIFY(!view.legacyRetained);
        }
    }

    void bridgedDisconnectRecoveryPreservesRetainedLegacySetting()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(u"library.sqlite"_s);
        const std::string dbPathStd = dbPath.toStdString();
        const QString stateDir = dir.filePath(u"state"_s);
        QVERIFY(QDir().mkpath(stateDir));
        QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

        Database db("sessions-bridged-recover-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
        QVERIFY2(db.open(dbPathStd), db.lastError().c_str());
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const std::string key = ScrobbleSessions::legacyKey(id);
        QVERIFY(db.setSetting(key, "retained-source-token"));
        {
            const auto flushed = std::make_shared<std::optional<bool>>();
            db.settingsMirror()->flush({}, [flushed](bool ok) { *flushed = ok; });
            QTRY_VERIFY(flushed->has_value() && **flushed);
        }

        const auto retainedReader = [key](const std::string &k) {
            return k == key ? std::string("retained-source-token") : std::string();
        };
        const auto execSql = [&](const QString &sql) { return execSqlOn(dbPath, sql); };

        ExtensionSecrets secrets({dir.path().toStdString()}, stateDir.toStdString(), Backend::Passphrase);
        secrets.openVault(true, ExtensionSecrets::passphrase("bridged-test-passphrase"));
        QTRY_VERIFY(secrets.vaultState().unlocked);

        {
            ScrobbleSessions sessions(db, secrets, dbPathStd, retainedReader);
            const auto adopted = std::make_shared<std::optional<Result>>();
            sessions.adopt(id, Backend::Passphrase, [adopted](Result r) { *adopted = r; });
            QTRY_VERIFY(adopted->has_value());
            QCOMPARE(**adopted, Result::Ok);

            QVERIFY(execSql(u"CREATE TRIGGER reject_br_route_update BEFORE UPDATE ON scrobbler_session_routes "
                            "BEGIN SELECT RAISE(ABORT, 'route update blocked'); END"_s));
            const auto disconnected = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
            QTRY_VERIFY(disconnected->has_value());
            QCOMPARE(**disconnected, Result::Unavailable);
            QVERIFY(execSql(u"DROP TRIGGER reject_br_route_update"_s));
        }

        {
            ScrobbleSessions reopened(db, secrets, dbPathStd, retainedReader);
            const auto recovered = std::make_shared<std::optional<Result>>();
            reopened.read(id, [recovered](Result r, std::string_view) { *recovered = r; });
            QTRY_VERIFY(recovered->has_value());
            QCOMPARE(**recovered, Result::Missing);
            QCOMPARE(persistedBackend(dbPath, id), u"disconnected"_s);
            const auto view = reopened.status(id);
            QVERIFY(!view.backend.has_value());
            QVERIFY(view.legacy);
            QVERIFY(!view.legacyActive);
            QVERIFY(view.legacyRetained);
        }

        // The bridged source setting in SQLite must remain untouched.
        const auto persisted = sqlLegacyValueOn(dbPath, key);
        QVERIFY(persisted.has_value());
        QCOMPARE(*persisted, std::string("retained-source-token"));
    }

    void legacyThreeColumnPendingDisconnectUpgradeInfersAuthority()
    {
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const std::string key = ScrobbleSessions::legacyKey(id);

        const auto runCase = [&](bool bridged) {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const QString dbPath = dir.filePath(u"library.sqlite"_s);
            const std::string dbPathStd = dbPath.toStdString();
            const QString stateDir = dir.filePath(u"state"_s);
            QVERIFY(QDir().mkpath(stateDir));
            QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

            Database db("sessions-legacy-upgrade-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
            QVERIFY2(db.open(dbPathStd), db.lastError().c_str());
            const std::string initialToken = bridged ? "retained-upgrade-token" : "ordinary-upgrade-token";
            QVERIFY(db.setSetting(key, initialToken));
            {
                const auto flushed = std::make_shared<std::optional<bool>>();
                db.settingsMirror()->flush({}, [flushed](bool ok) { *flushed = ok; });
                QTRY_VERIFY(flushed->has_value() && **flushed);
            }

            const auto execSql = [&](const QString &sql) { return execSqlOn(dbPath, sql); };
            const auto sqlLegacyValue = [&]() { return sqlLegacyValueOn(dbPath, key); };
            const auto pendingCount = [&]() { return tableCountOn(dbPath, u"scrobbler_session_disconnects"_s); };

            ScrobbleSessions::RetainedSettings retained;
            if (bridged) {
                retained = [key, initialToken](const std::string &k) { return k == key ? initialToken : std::string(); };
            }

            ExtensionSecrets secrets({dir.path().toStdString()}, stateDir.toStdString(), Backend::Passphrase);
            secrets.openVault(true, ExtensionSecrets::passphrase("upgrade-test-passphrase"));
            QTRY_VERIFY(secrets.vaultState().unlocked);

            {
                ScrobbleSessions sessions(db, secrets, dbPathStd, retained);
                const auto adopted = std::make_shared<std::optional<Result>>();
                sessions.adopt(id, Backend::Passphrase, [adopted](Result r) { *adopted = r; });
                QTRY_VERIFY(adopted->has_value());
                QCOMPARE(**adopted, Result::Ok);

                QVERIFY(execSql(u"CREATE TRIGGER reject_upg_route_update BEFORE UPDATE ON scrobbler_session_routes "
                                "BEGIN SELECT RAISE(ABORT, 'route update blocked'); END"_s));
                const auto disconnected = std::make_shared<std::optional<Result>>();
                sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
                QTRY_VERIFY(disconnected->has_value());
                QCOMPARE(**disconnected, Result::Unavailable);
                QCOMPARE(pendingCount(), 1);
                QVERIFY(execSql(u"DROP TRIGGER reject_upg_route_update"_s));
            }

            // Downgrade pending disconnect table to the 3-column schema to
            // exercise upgrading an interrupted disconnect.
            QVERIFY(execSql(u"ALTER TABLE scrobbler_session_disconnects DROP COLUMN clear_legacy"_s));

            {
                ScrobbleSessions reopened(db, secrets, dbPathStd, retained);
                const auto recovered = std::make_shared<std::optional<Result>>();
                reopened.read(id, [recovered](Result r, std::string_view) { *recovered = r; });
                QTRY_VERIFY(recovered->has_value());
                QCOMPARE(**recovered, Result::Missing);
                QCOMPARE(persistedBackend(dbPath, id), u"disconnected"_s);
                QCOMPARE(pendingCount(), 0);
                if (bridged) {
                    QCOMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
                } else {
                    QVERIFY(!sqlLegacyValue().has_value());
                }
            }
        };

        runCase(/*bridged=*/false);
        runCase(/*bridged=*/true);
    }

    void environmentOnlyStatusReflectsAuthorityAndSuppression()
    {
        const QByteArray savedEnv = qgetenv("LISTENBRAINZ_TOKEN");
        const auto restoreEnv = qScopeGuard([&] {
            if (savedEnv.isNull()) qunsetenv("LISTENBRAINZ_TOKEN");
            else qputenv("LISTENBRAINZ_TOKEN", savedEnv);
        });
        qputenv("LISTENBRAINZ_TOKEN", "synthetic-env-session-status");

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(u"library.sqlite"_s);
        const std::string dbPathStd = dbPath.toStdString();
        const QString stateDir = dir.filePath(u"state"_s);
        QVERIFY(QDir().mkpath(stateDir));
        QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

        Database db("sessions-env-status-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
        QVERIFY2(db.open(dbPathStd), db.lastError().c_str());
        ExtensionSecrets secrets({dir.path().toStdString()}, stateDir.toStdString(), Backend::Passphrase);
        const auto id = ScrobbleDestinationConfig::listenBrainzId();

        // Bridged profiles never advertise an active environment fallback.
        {
            ScrobbleSessions bridged(db, secrets, dbPathStd, [](const std::string &) { return std::string(); });
            const auto view = bridged.status(id);
            QVERIFY(!view.environmentActive);
            QVERIFY(!view.legacyActive);
            QVERIFY(!view.backend.has_value());
        }

        // Ordinary profile with LISTENBRAINZ_TOKEN active: non-secret status
        // reports environmentActive until explicitly disconnected.
        {
            ScrobbleSessions ordinary(db, secrets, dbPathStd);
            const auto before = ordinary.status(id);
            QVERIFY(before.environmentActive);
            QVERIFY(!before.legacyActive);
            QVERIFY(!before.backend.has_value());

            const auto disconnected = std::make_shared<std::optional<Result>>();
            ordinary.disconnect(id, [disconnected](Result r) { *disconnected = r; });
            QTRY_VERIFY(disconnected->has_value());
            QCOMPARE(**disconnected, Result::Ok);

            const auto after = ordinary.status(id);
            QVERIFY(!after.environmentActive);
            QVERIFY(!after.legacyActive);
            QVERIFY(!after.backend.has_value());

            std::optional<Result> uploadRead;
            ordinary.read(id, [&](Result r, std::string_view) { uploadRead = r; }, /*upload=*/true);
            QCOMPARE(uploadRead, std::optional<Result>(Result::Missing));
        }
    }

    void publishedDisconnectedPendingRowHonorsExplicitClearLegacyFlag()
    {
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const QString idQ = QString::fromStdString(id);
        const std::string key = ScrobbleSessions::legacyKey(id);

        for (const bool viaStore : {false, true}) {
            for (const int clearLegacyFlag : {0, 1}) {
                QTemporaryDir dir;
                QVERIFY(dir.isValid());
                const QString dbPath = dir.filePath(u"library.sqlite"_s);
                const std::string dbPathStd = dbPath.toStdString();
                const QString stateDir = dir.filePath(u"state"_s);
                QVERIFY(QDir().mkpath(stateDir));
                QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

                Database db("sessions-published-flag-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
                QVERIFY2(db.open(dbPathStd), db.lastError().c_str());
                QVERIFY(db.setSetting(key, "ordinary-legacy-token"));
                {
                    const auto flushed = std::make_shared<std::optional<bool>>();
                    db.settingsMirror()->flush({}, [flushed](bool ok) { *flushed = ok; });
                    QTRY_VERIFY(flushed->has_value() && **flushed);
                }

                ExtensionSecrets secrets({dir.path().toStdString()}, stateDir.toStdString(), Backend::SessionMemory);
                {
                    ScrobbleSessions init(db, secrets, dbPathStd);
                    QCOMPARE(init.status(id).result, Result::Missing);
                }

                const auto execSql = [&](const QString &sql) { return execSqlOn(dbPath, sql); };
                const auto sqlLegacyValue = [&]() { return sqlLegacyValueOn(dbPath, key); };
                const auto pendingCount = [&]() { return tableCountOn(dbPath, u"scrobbler_session_disconnects"_s); };

                QVERIFY(execSql(QStringLiteral(
                    "INSERT INTO scrobbler_session_routes(id, backend, slot, account) "
                    "VALUES('%1', 'disconnected', 'initial', '')").arg(idQ)));
                QVERIFY(execSql(QStringLiteral(
                    "INSERT INTO scrobbler_session_disconnects(id, backend, slot, clear_legacy) "
                    "VALUES('%1', 'disconnected', 'initial', %2)").arg(idQ).arg(clearLegacyFlag)));

                ScrobbleSessions reopened(db, secrets, dbPathStd);
                if (!viaStore) {
                    const auto recovered = std::make_shared<std::optional<Result>>();
                    reopened.read(id, [recovered](Result r, std::string_view) { *recovered = r; });
                    QTRY_VERIFY(recovered->has_value());
                    QCOMPARE(**recovered, Result::Missing);
                } else {
                    const auto stored = std::make_shared<std::optional<Result>>();
                    reopened.store(id, Backend::SessionMemory, ScrobbleSessions::secret("fresh-session"),
                                   [stored](Result r) { *stored = r; });
                    QTRY_VERIFY(stored->has_value());
                    QCOMPARE(**stored, Result::Ok);
                }

                QCOMPARE(pendingCount(), 0);
                if (clearLegacyFlag == 0) {
                    QCOMPARE(sqlLegacyValue(), std::optional<std::string>("ordinary-legacy-token"));
                } else {
                    QVERIFY(!sqlLegacyValue().has_value());
                }
            }
        }
    }

    void storeBeforeFirstReadReconcilesIndeterminatePendingDisconnect()
    {
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const QString idQ = QString::fromStdString(id);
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
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const QString dbPath = dir.filePath(u"library.sqlite"_s);
            const std::string dbPathStd = dbPath.toStdString();
            const QString stateDir = dir.filePath(u"state"_s);
            QVERIFY(QDir().mkpath(stateDir));
            QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

            Database db("sessions-store-reconcile-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
            QVERIFY2(db.open(dbPathStd), db.lastError().c_str());
            const std::string initialToken = "original-plaintext-token";
            QVERIFY(db.setSetting(key, initialToken));
            {
                const auto flushed = std::make_shared<std::optional<bool>>();
                db.settingsMirror()->flush({}, [flushed](bool ok) { *flushed = ok; });
                QTRY_VERIFY(flushed->has_value() && **flushed);
            }

            const auto execSql = [&](const QString &sql) { return execSqlOn(dbPath, sql); };
            const auto sqlLegacyValue = [&]() { return sqlLegacyValueOn(dbPath, key); };
            const auto pendingCount = [&]() { return tableCountOn(dbPath, u"scrobbler_session_disconnects"_s); };

            const bool retainedProfile = kind == CaseKind::RetainedExplicitClear0
                || kind == CaseKind::RetainedUpgradedNull;
            const bool preDelete = kind == CaseKind::PreDeleteInterruptedDifferentBackend
                || kind == CaseKind::PreDeleteInterruptedSameBackend;
            ScrobbleSessions::RetainedSettings retained;
            if (retainedProfile) {
                retained = [key, initialToken](const std::string &k) { return k == key ? initialToken : std::string(); };
            }

            ExtensionSecrets secrets({dir.path().toStdString()}, stateDir.toStdString(), Backend::Passphrase);
            secrets.openVault(true, ExtensionSecrets::passphrase("store-reconcile-passphrase"));
            QTRY_VERIFY(secrets.vaultState().unlocked);

            {
                ScrobbleSessions sessions(db, secrets, dbPathStd, retained);
                const auto adopted = std::make_shared<std::optional<Result>>();
                sessions.adopt(id, Backend::Passphrase, [adopted](Result r) { *adopted = r; });
                QTRY_VERIFY(adopted->has_value());
                QCOMPARE(**adopted, Result::Ok);

                if (preDelete) {
                    // Simulate a crash after persisting the disconnect intent
                    // and before the backend secret delete executed.
                    QVERIFY(execSql(QStringLiteral(
                        "INSERT INTO scrobbler_session_disconnects(id, backend, slot, clear_legacy) "
                        "SELECT id, backend, slot, 1 FROM scrobbler_session_routes WHERE id = '%1'").arg(idQ)));
                } else {
                    QVERIFY(execSql(u"CREATE TRIGGER reject_sr_route_update BEFORE UPDATE ON scrobbler_session_routes "
                                    "BEGIN SELECT RAISE(ABORT, 'route update blocked'); END"_s));
                    const auto disconnected = std::make_shared<std::optional<Result>>();
                    sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
                    QTRY_VERIFY(disconnected->has_value());
                    QCOMPARE(**disconnected, Result::Unavailable);
                    QVERIFY(execSql(u"DROP TRIGGER reject_sr_route_update"_s));
                }
                QCOMPARE(pendingCount(), 1);
            }

            if (kind == CaseKind::OrdinaryExplicitClear0) {
                QVERIFY(execSql(QStringLiteral(
                    "UPDATE scrobbler_session_disconnects SET clear_legacy = 0 WHERE id = '%1'").arg(idQ)));
            } else if (kind == CaseKind::OrdinaryUpgradedNull || kind == CaseKind::RetainedUpgradedNull) {
                QVERIFY(execSql(u"ALTER TABLE scrobbler_session_disconnects DROP COLUMN clear_legacy"_s));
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
                QTRY_VERIFY(stored->has_value());

                if (kind == CaseKind::PreDeleteInterruptedDifferentBackend) {
                    QCOMPARE(**stored, Result::Conflict);
                    QCOMPARE(pendingCount(), 0);
                    QCOMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
                    const auto readBack = std::make_shared<std::optional<std::pair<Result, std::string>>>();
                    reopened.read(id, [readBack](Result r, std::string_view bytes) {
                        *readBack = {r, std::string(bytes)};
                    });
                    QTRY_VERIFY(readBack->has_value());
                    QCOMPARE((*readBack)->first, Result::Ok);
                    QCOMPARE((*readBack)->second, initialToken);
                    continue;
                }

                QCOMPARE(**stored, Result::Ok);
                QCOMPARE(pendingCount(), 0);

                const bool expectLegacyCleared = kind == CaseKind::OrdinaryExplicitClear1
                    || kind == CaseKind::OrdinaryUpgradedNull
                    || kind == CaseKind::OrdinaryConfirmedDeleteDifferentBackend;
                if (expectLegacyCleared) {
                    QVERIFY(!sqlLegacyValue().has_value());
                } else {
                    QCOMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
                }

                const auto readBack = std::make_shared<std::optional<std::pair<Result, std::string>>>();
                reopened.read(id, [readBack](Result r, std::string_view bytes) {
                    *readBack = {r, std::string(bytes)};
                });
                QTRY_VERIFY(readBack->has_value());
                QCOMPARE((*readBack)->first, Result::Ok);
                QCOMPARE((*readBack)->second, std::string("fresh-replacement-token"));
            }
        }
    }

    void storeAndReadRefuseToRetireLegacyCleanupWhenDeleteTriggerIgnores()
    {
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const std::string key = ScrobbleSessions::legacyKey(id);
        const std::string initialToken = "plaintext-cleanup-token";

        for (const bool storeFirst : {true, false}) {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const QString dbPath = dir.filePath(u"library.sqlite"_s);
            const std::string dbPathStd = dbPath.toStdString();
            const QString stateDir = dir.filePath(u"state"_s);
            QVERIFY(QDir().mkpath(stateDir));
            QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

            Database db("sessions-ignore-del-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
            QVERIFY2(db.open(dbPathStd), db.lastError().c_str());
            QVERIFY(db.setSetting(key, initialToken));
            {
                const auto flushed = std::make_shared<std::optional<bool>>();
                db.settingsMirror()->flush({}, [flushed](bool ok) { *flushed = ok; });
                QTRY_VERIFY(flushed->has_value() && **flushed);
            }

            const auto execSql = [&](const QString &sql) { return execSqlOn(dbPath, sql); };
            const auto sqlLegacyValue = [&]() { return sqlLegacyValueOn(dbPath, key); };
            const auto pendingCount = [&]() { return tableCountOn(dbPath, u"scrobbler_session_disconnects"_s); };

            ExtensionSecrets secrets({dir.path().toStdString()}, stateDir.toStdString(), Backend::Passphrase);
            secrets.openVault(true, ExtensionSecrets::passphrase("ignore-del-passphrase"));
            QTRY_VERIFY(secrets.vaultState().unlocked);

            // Adopt into Passphrase, complete backend Delete, and interrupt route publication.
            {
                ScrobbleSessions sessions(db, secrets, dbPathStd);
                const auto adopted = std::make_shared<std::optional<Result>>();
                sessions.adopt(id, Backend::Passphrase, [adopted](Result r) { *adopted = r; });
                QTRY_VERIFY(adopted->has_value());
                QCOMPARE(**adopted, Result::Ok);

                QVERIFY(execSql(u"CREATE TRIGGER reject_ign_route_update BEFORE UPDATE ON scrobbler_session_routes "
                                "BEGIN SELECT RAISE(ABORT, 'route update blocked'); END"_s));
                const auto disconnected = std::make_shared<std::optional<Result>>();
                sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
                QTRY_VERIFY(disconnected->has_value());
                QCOMPARE(**disconnected, Result::Unavailable);
                QVERIFY(execSql(u"DROP TRIGGER reject_ign_route_update"_s));
                QCOMPARE(pendingCount(), 1);
                QCOMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
            }

            // Suppress only app_settings DELETE silently via RAISE(IGNORE).
            QVERIFY(execSql(u"CREATE TRIGGER skip_app_settings_delete BEFORE DELETE ON app_settings "
                            "BEGIN SELECT RAISE(IGNORE); END"_s));

            {
                ScrobbleSessions reopened(db, secrets, dbPathStd);
                if (storeFirst) {
                    const auto stored = std::make_shared<std::optional<Result>>();
                    reopened.store(id, Backend::Passphrase, ScrobbleSessions::secret("replacement-token"),
                                   [stored](Result r) { *stored = r; });
                    QTRY_VERIFY(stored->has_value());
                    QCOMPARE(**stored, Result::Unavailable);
                    QCOMPARE(pendingCount(), 1);
                    QCOMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
                    QCOMPARE(persistedBackend(dbPath, id), u"disconnected"_s);

                    // read() must also refuse while the plaintext row persists on disk.
                    const auto readAttempt = std::make_shared<std::optional<Result>>();
                    reopened.read(id, [readAttempt](Result r, std::string_view) { *readAttempt = r; });
                    QTRY_VERIFY(readAttempt->has_value());
                    QCOMPARE(**readAttempt, Result::Unavailable);
                    QCOMPARE(pendingCount(), 1);
                    QCOMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
                } else {
                    const auto readAttempt = std::make_shared<std::optional<Result>>();
                    reopened.read(id, [readAttempt](Result r, std::string_view) { *readAttempt = r; });
                    QTRY_VERIFY(readAttempt->has_value());
                    QCOMPARE(**readAttempt, Result::Unavailable);
                    QCOMPARE(pendingCount(), 1);
                    QCOMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
                    QCOMPARE(persistedBackend(dbPath, id), u"disconnected"_s);

                    // store() must also refuse while the plaintext row persists on disk.
                    const auto stored = std::make_shared<std::optional<Result>>();
                    reopened.store(id, Backend::Passphrase, ScrobbleSessions::secret("replacement-token"),
                                   [stored](Result r) { *stored = r; });
                    QTRY_VERIFY(stored->has_value());
                    QCOMPARE(**stored, Result::Unavailable);
                    QCOMPARE(pendingCount(), 1);
                    QCOMPARE(sqlLegacyValue(), std::optional<std::string>(initialToken));
                }

                // Lifting the trigger completes cleanup, retires the intent, and allows recovery.
                QVERIFY(execSql(u"DROP TRIGGER skip_app_settings_delete"_s));

                if (storeFirst) {
                    const auto stored = std::make_shared<std::optional<Result>>();
                    reopened.store(id, Backend::Passphrase, ScrobbleSessions::secret("replacement-token"),
                                   [stored](Result r) { *stored = r; });
                    QTRY_VERIFY(stored->has_value());
                    QCOMPARE(**stored, Result::Ok);
                    QCOMPARE(pendingCount(), 0);
                    QVERIFY(!sqlLegacyValue().has_value());
                    QCOMPARE(persistedBackend(dbPath, id), u"passphrase"_s);

                    const auto readBack = std::make_shared<std::optional<std::pair<Result, std::string>>>();
                    reopened.read(id, [readBack](Result r, std::string_view bytes) {
                        *readBack = {r, std::string(bytes)};
                    });
                    QTRY_VERIFY(readBack->has_value());
                    QCOMPARE((*readBack)->first, Result::Ok);
                    QCOMPARE((*readBack)->second, std::string("replacement-token"));
                } else {
                    const auto recovered = std::make_shared<std::optional<Result>>();
                    reopened.read(id, [recovered](Result r, std::string_view) { *recovered = r; });
                    QTRY_VERIFY(recovered->has_value());
                    QCOMPARE(**recovered, Result::Missing);
                    QCOMPARE(pendingCount(), 0);
                    QVERIFY(!sqlLegacyValue().has_value());
                    QCOMPARE(persistedBackend(dbPath, id), u"disconnected"_s);
                }
            }
        }
    }

    void routeAndDisconnectWriteVerificationRejectsRaiseIgnoreTriggers()
    {
        const QByteArray savedEnv = qgetenv("LISTENBRAINZ_TOKEN");
        const auto restoreEnv = qScopeGuard([&] {
            if (savedEnv.isNull()) qunsetenv("LISTENBRAINZ_TOKEN");
            else qputenv("LISTENBRAINZ_TOKEN", savedEnv);
        });
        qputenv("LISTENBRAINZ_TOKEN", "synthetic-env-raise-ignore-token");

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(u"library.sqlite"_s);
        const std::string dbPathStd = dbPath.toStdString();
        const QString stateDir = dir.filePath(u"state"_s);
        QVERIFY(QDir().mkpath(stateDir));
        QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

        Database db("sessions-raise-ignore-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
        QVERIFY2(db.open(dbPathStd), db.lastError().c_str());
        ExtensionSecrets secrets({dir.path().toStdString()}, stateDir.toStdString(), Backend::Passphrase);
        secrets.openVault(true, ExtensionSecrets::passphrase("raise-ignore-passphrase"));
        QTRY_VERIFY(secrets.vaultState().unlocked);

        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const QString idQ = QString::fromStdString(id);
        const auto execSql = [&](const QString &sql) { return execSqlOn(dbPath, sql); };
        const auto tableCount = [&](const QString &table) { return tableCountOn(dbPath, table); };

        // 1. Ordinary profile using only LISTENBRAINZ_TOKEN: BEFORE INSERT RAISE(IGNORE)
        // on scrobbler_session_routes or scrobbler_session_disconnects must make
        // disconnect() fail atomically instead of claiming success and losing suppression.
        {
            ScrobbleSessions sessions(db, secrets, dbPathStd);
            QVERIFY(sessions.status(id).environmentActive);

            QVERIFY(execSql(u"CREATE TRIGGER skip_route_ins BEFORE INSERT ON scrobbler_session_routes "
                            "BEGIN SELECT RAISE(IGNORE); END"_s));
            const auto discRouteSkip = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [discRouteSkip](Result r) { *discRouteSkip = r; });
            QTRY_VERIFY(discRouteSkip->has_value());
            QCOMPARE(**discRouteSkip, Result::Unavailable);
            QVERIFY(sessions.status(id).environmentActive);
            QCOMPARE(tableCount(u"scrobbler_session_routes"_s), 0);
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 0);
            QVERIFY(execSql(u"DROP TRIGGER skip_route_ins"_s));

            // Reopening still reflects the environment token because disconnect did not commit.
            {
                ScrobbleSessions reopened(db, secrets, dbPathStd);
                const auto readEnv = std::make_shared<std::optional<std::pair<Result, std::string>>>();
                reopened.read(id, [readEnv](Result r, std::string_view bytes) {
                    *readEnv = {r, std::string(bytes)};
                }, /*upload=*/true);
                QTRY_VERIFY(readEnv->has_value());
                QCOMPARE((*readEnv)->first, Result::Ok);
                QCOMPARE((*readEnv)->second, std::string("synthetic-env-raise-ignore-token"));
            }

            // Suppressing scrobbler_session_disconnects INSERT inside publish() must roll back
            // the entire publication transaction so no route row leaks without its pending marker.
            QVERIFY(execSql(u"CREATE TRIGGER skip_disc_ins BEFORE INSERT ON scrobbler_session_disconnects "
                            "BEGIN SELECT RAISE(IGNORE); END"_s));
            const auto discMarkerSkip = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [discMarkerSkip](Result r) { *discMarkerSkip = r; });
            QTRY_VERIFY(discMarkerSkip->has_value());
            QCOMPARE(**discMarkerSkip, Result::Unavailable);
            QVERIFY(sessions.status(id).environmentActive);
            QCOMPARE(tableCount(u"scrobbler_session_routes"_s), 0);
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 0);
            QVERIFY(execSql(u"DROP TRIGGER skip_disc_ins"_s));

            // Control: with no triggers, disconnect persists disconnected and suppresses env on restart.
            const auto discOk = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [discOk](Result r) { *discOk = r; });
            QTRY_VERIFY(discOk->has_value());
            QCOMPARE(**discOk, Result::Ok);
            QVERIFY(!sessions.status(id).environmentActive);
            QCOMPARE(persistedBackend(dbPath, id), u"disconnected"_s);
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 0);

            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto readAfter = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readAfter](Result r, std::string_view) { *readAfter = r; }, /*upload=*/true);
            QTRY_VERIFY(readAfter->has_value());
            QCOMPARE(**readAfter, Result::Missing);
        }

        // 2. store() must reject BEFORE INSERT and BEFORE UPDATE RAISE(IGNORE) on
        // scrobbler_session_routes and preserve the prior active route on rotation failure.
        QVERIFY(execSql(u"DELETE FROM scrobbler_session_routes"_s));
        {
            ScrobbleSessions sessions(db, secrets, dbPathStd);
            QVERIFY(execSql(u"CREATE TRIGGER skip_store_route_ins BEFORE INSERT ON scrobbler_session_routes "
                            "BEGIN SELECT RAISE(IGNORE); END"_s));
            const auto storeInsFail = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::Passphrase, ScrobbleSessions::secret("token-v1"),
                           [storeInsFail](Result r) { *storeInsFail = r; });
            QTRY_VERIFY(storeInsFail->has_value());
            QCOMPARE(**storeInsFail, Result::Unavailable);
            QCOMPARE(tableCount(u"scrobbler_session_routes"_s), 0);
            QVERIFY(execSql(u"DROP TRIGGER skip_store_route_ins"_s));

            const auto storeV1 = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::Passphrase, ScrobbleSessions::secret("token-v1"),
                           [storeV1](Result r) { *storeV1 = r; });
            QTRY_VERIFY(storeV1->has_value());
            QCOMPARE(**storeV1, Result::Ok);
            QCOMPARE(persistedBackend(dbPath, id), u"passphrase"_s);

            QVERIFY(execSql(u"CREATE TRIGGER skip_store_route_upd BEFORE UPDATE ON scrobbler_session_routes "
                            "BEGIN SELECT RAISE(IGNORE); END"_s));
            const auto rotateFail = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::Passphrase, ScrobbleSessions::secret("token-v2"),
                           [rotateFail](Result r) { *rotateFail = r; });
            QTRY_VERIFY(rotateFail->has_value());
            QCOMPARE(**rotateFail, Result::Unavailable);
            QVERIFY(execSql(u"DROP TRIGGER skip_store_route_upd"_s));

            // Original slot and token must stay intact after skipped rotation update.
            const auto readV1 = std::make_shared<std::optional<std::pair<Result, std::string>>>();
            sessions.read(id, [readV1](Result r, std::string_view bytes) {
                *readV1 = {r, std::string(bytes)};
            });
            QTRY_VERIFY(readV1->has_value());
            QCOMPARE((*readV1)->first, Result::Ok);
            QCOMPARE((*readV1)->second, std::string("token-v1"));

            // 3. disconnect() on an active backend must refuse BEFORE INSERT RAISE(IGNORE)
            // on scrobbler_session_disconnects before deleting the secret.
            QVERIFY(execSql(u"CREATE TRIGGER skip_mark_disc_ins BEFORE INSERT ON scrobbler_session_disconnects "
                            "BEGIN SELECT RAISE(IGNORE); END"_s));
            const auto discMarkSkip = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [discMarkSkip](Result r) { *discMarkSkip = r; });
            QTRY_VERIFY(discMarkSkip->has_value());
            QCOMPARE(**discMarkSkip, Result::Unavailable);
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 0);
            QVERIFY(execSql(u"DROP TRIGGER skip_mark_disc_ins"_s));

            const auto readStillV1 = std::make_shared<std::optional<std::pair<Result, std::string>>>();
            sessions.read(id, [readStillV1](Result r, std::string_view bytes) {
                *readStillV1 = {r, std::string(bytes)};
            });
            QTRY_VERIFY(readStillV1->has_value());
            QCOMPARE((*readStillV1)->first, Result::Ok);
            QCOMPARE((*readStillV1)->second, std::string("token-v1"));

            // 4. disconnect() after backend delete must refuse BEFORE UPDATE RAISE(IGNORE)
            // on scrobbler_session_routes and keep the pending disconnect durable across
            // both read() and store() recovery until the trigger is lifted.
            QVERIFY(execSql(u"CREATE TRIGGER skip_disc_route_upd BEFORE UPDATE ON scrobbler_session_routes "
                            "BEGIN SELECT RAISE(IGNORE); END"_s));
            const auto discRouteUpdSkip = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [discRouteUpdSkip](Result r) { *discRouteUpdSkip = r; });
            QTRY_VERIFY(discRouteUpdSkip->has_value());
            QCOMPARE(**discRouteUpdSkip, Result::Unavailable);
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 1);
            QCOMPARE(persistedBackend(dbPath, id), u"passphrase"_s);
        }

        // Reopen with skip_disc_route_upd still installed: both read() and store() must fail.
        {
            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto readBlocked = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readBlocked](Result r, std::string_view) { *readBlocked = r; });
            QTRY_VERIFY(readBlocked->has_value());
            QCOMPARE(**readBlocked, Result::Unavailable);
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 1);

            const auto storeBlocked = std::make_shared<std::optional<Result>>();
            reopened.store(id, Backend::Passphrase, ScrobbleSessions::secret("token-v3"),
                           [storeBlocked](Result r) { *storeBlocked = r; });
            QTRY_VERIFY(storeBlocked->has_value());
            QCOMPARE(**storeBlocked, Result::Unavailable);
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 1);
        }
        QVERIFY(execSql(u"DROP TRIGGER skip_disc_route_upd"_s));

        // 5. BEFORE DELETE RAISE(IGNORE) on scrobbler_session_disconnects must prevent
        // retiring pending disconnect markers during both read() recovery and pre-delete recovery.
        QVERIFY(execSql(u"CREATE TRIGGER skip_disc_del BEFORE DELETE ON scrobbler_session_disconnects "
                        "BEGIN SELECT RAISE(IGNORE); END"_s));
        {
            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto readDelSkip = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readDelSkip](Result r, std::string_view) { *readDelSkip = r; });
            QTRY_VERIFY(readDelSkip->has_value());
            QCOMPARE(**readDelSkip, Result::Unavailable);
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 1);
            QCOMPARE(persistedBackend(dbPath, id), u"disconnected"_s);
        }
        QVERIFY(execSql(u"DROP TRIGGER skip_disc_del"_s));

        {
            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto readRecovered = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readRecovered](Result r, std::string_view) { *readRecovered = r; });
            QTRY_VERIFY(readRecovered->has_value());
            QCOMPARE(**readRecovered, Result::Missing);
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 0);

            // Pre-delete crash recovery via read() must also fail when pending disconnect deletion is skipped.
            const auto storeV3 = std::make_shared<std::optional<Result>>();
            reopened.store(id, Backend::Passphrase, ScrobbleSessions::secret("token-v3"),
                           [storeV3](Result r) { *storeV3 = r; });
            QTRY_VERIFY(storeV3->has_value());
            QCOMPARE(**storeV3, Result::Ok);
        }
        QVERIFY(execSql(QStringLiteral(
            "INSERT INTO scrobbler_session_disconnects(id, backend, slot, clear_legacy) "
            "SELECT id, backend, slot, 1 FROM scrobbler_session_routes WHERE id = '%1'").arg(idQ)));
        QVERIFY(execSql(u"CREATE TRIGGER skip_predelete_del BEFORE DELETE ON scrobbler_session_disconnects "
                        "BEGIN SELECT RAISE(IGNORE); END"_s));
        {
            ScrobbleSessions reopened(db, secrets, dbPathStd);
            const auto readPreDelFail = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readPreDelFail](Result r, std::string_view) { *readPreDelFail = r; });
            QTRY_VERIFY(readPreDelFail->has_value());
            QCOMPARE(**readPreDelFail, Result::Unavailable);
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 1);

            QVERIFY(execSql(u"DROP TRIGGER skip_predelete_del"_s));
            const auto readPreDelOk = std::make_shared<std::optional<std::pair<Result, std::string>>>();
            reopened.read(id, [readPreDelOk](Result r, std::string_view bytes) {
                *readPreDelOk = {r, std::string(bytes)};
            });
            QTRY_VERIFY(readPreDelOk->has_value());
            QCOMPARE((*readPreDelOk)->first, Result::Ok);
            QCOMPARE((*readPreDelOk)->second, std::string("token-v3"));
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 0);
        }
    }
};

QTEST_GUILESS_MAIN(ScrobbleSessionsTest)
#include "test_scrobble_sessions.moc"
