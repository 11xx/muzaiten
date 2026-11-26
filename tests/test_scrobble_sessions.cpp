#include "db/Database.h"
#include "db/SettingsMirror.h"
#include "extensions/ExtensionSecrets.h"
#include "scrobble/ScrobbleDestination.h"
#include "scrobble/ScrobbleSessions.h"

#include <QDir>
#include <QFile>
#include <QSqlDatabase>
#include <QSqlQuery>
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
        const QString conn = u"scrobble-sessions-lock-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
        bool acquired = false;
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
            db.setDatabaseName(path);
            db.setConnectOptions(u"QSQLITE_BUSY_TIMEOUT=5000"_s);
            if (db.open()) {
                QSqlQuery query(db);
                if (query.exec(u"BEGIN IMMEDIATE"_s)
                    && query.exec(u"INSERT INTO app_settings(key, value, updated_at) "
                                  "VALUES('lock.probe', '1', datetime('now')) "
                                  "ON CONFLICT(key) DO UPDATE SET value=excluded.value"_s)) {
                    acquired = true;
                    ok.store(true);
                    locked.store(true);
                    std::this_thread::sleep_for(std::chrono::milliseconds(holdMs));
                    query.exec(u"COMMIT"_s);
                }
                db.close();
            }
        }
        QSqlDatabase::removeDatabase(conn);
        if (!acquired) locked.store(true);
    });
}

QString persistedBackend(const QString &path, const QString &id)
{
    const QString conn = u"scrobble-sessions-check-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
    QString backend;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
        db.setDatabaseName(path);
        db.setConnectOptions(u"QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=5000"_s);
        if (db.open()) {
            QSqlQuery query(db);
            if (query.prepare(u"SELECT backend FROM scrobbler_session_routes WHERE id = ?"_s)) {
                query.addBindValue(id);
                if (query.exec() && query.next()) backend = query.value(0).toString();
            }
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(conn);
    return backend;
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
        Database db(u"sessions-open-test-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
        QVERIFY2(db.open(dbPath), qPrintable(db.lastError()));
        ExtensionSecrets secrets({dir.path()}, dir.filePath(u"state"_s), Backend::SessionMemory);

        std::atomic_bool locked{false};
        std::atomic_bool lockOk{false};
        auto holder = holdWriteLock(dbPath, 200, locked, lockOk);
        QTRY_VERIFY(locked.load());
        QVERIFY(lockOk.load());

        // ScrobbleSessions creates scrobbler_session_routes on first open; it
        // must wait through the brief concurrent write lock instead of failing
        // immediately with SQLITE_BUSY and staying permanently unready.
        ScrobbleSessions sessions(db, secrets, dbPath);
        holder.join();

        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        QCOMPARE(sessions.status(id).result, Result::Missing);

        const auto stored = std::make_shared<std::optional<Result>>();
        sessions.store(id, Backend::SessionMemory, ScrobbleSessions::secret(u"synthetic-token"_s),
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
        Database db(u"sessions-publish-test-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
        QVERIFY2(db.open(dbPath), qPrintable(db.lastError()));
        ExtensionSecrets secrets({dir.path()}, dir.filePath(u"state"_s), Backend::SessionMemory);
        ScrobbleSessions sessions(db, secrets, dbPath);

        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        QCOMPARE(sessions.status(id).result, Result::Missing);

        {
            std::atomic_bool locked{false};
            std::atomic_bool lockOk{false};
            auto holder = holdWriteLock(dbPath, 200, locked, lockOk);
            QTRY_VERIFY(locked.load());
            QVERIFY(lockOk.load());

            const auto stored = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::SessionMemory, ScrobbleSessions::secret(u"synthetic-token-1"_s),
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
        Database db(u"sessions-empty-path-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
        QVERIFY2(db.open(dir.filePath(u"library.sqlite"_s)), qPrintable(db.lastError()));
        ExtensionSecrets secrets({dir.path()}, dir.filePath(u"state"_s), Backend::SessionMemory);
        ScrobbleSessions sessions(db, secrets, QString());

        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        QCOMPARE(sessions.status(id).result, Result::Unavailable);
    }

    void disconnectTimeoutPreservesSurvivingRouteAndCredential()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(u"library.sqlite"_s);
        Database db(u"sessions-timeout-test-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
        QVERIFY2(db.open(dbPath), qPrintable(db.lastError()));
        ExtensionSecrets secrets({dir.path()}, dir.filePath(u"state"_s), Backend::SessionMemory);
        ScrobbleSessions sessions(db, secrets, dbPath);

        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const auto stored = std::make_shared<std::optional<Result>>();
        sessions.store(id, Backend::SessionMemory, ScrobbleSessions::secret(u"surviving-session-token"_s),
                       [stored](Result r) { *stored = r; });
        QTRY_VERIFY(stored->has_value());
        QCOMPARE(**stored, Result::Ok);

        const auto readBefore = std::make_shared<std::optional<std::pair<Result, QByteArray>>>();
        sessions.read(id, [readBefore](Result r, QByteArrayView bytes) {
            *readBefore = {r, QByteArray(bytes.data(), bytes.size())};
        });
        QTRY_VERIFY(readBefore->has_value());
        QCOMPARE((*readBefore)->first, Result::Ok);
        QCOMPARE((*readBefore)->second, QByteArrayLiteral("surviving-session-token"));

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
        const auto readAfter = std::make_shared<std::optional<std::pair<Result, QByteArray>>>();
        sessions.read(id, [readAfter](Result r, QByteArrayView bytes) {
            *readAfter = {r, QByteArray(bytes.data(), bytes.size())};
        });
        QTRY_VERIFY(readAfter->has_value());
        QCOMPARE((*readAfter)->first, Result::Ok);
        QCOMPARE((*readAfter)->second, QByteArrayLiteral("surviving-session-token"));
    }

    void disconnectRecoversAcrossInterruptedTransitions()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(u"library.sqlite"_s);
        Database db(u"sessions-recover-test-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
        QVERIFY2(db.open(dbPath), qPrintable(db.lastError()));
        ExtensionSecrets secrets({dir.path()}, dir.filePath(u"state"_s), Backend::SessionMemory);
        const auto id = ScrobbleDestinationConfig::listenBrainzId();

        auto pendingDisconnectCount = [&] {
            const QString conn = u"sessions-pending-check-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
            int count = -1;
            {
                QSqlDatabase inspect = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                inspect.setDatabaseName(dbPath);
                if (inspect.open()) {
                    QSqlQuery q(inspect);
                    if (q.exec(u"SELECT COUNT(*) FROM scrobbler_session_disconnects"_s) && q.next()) {
                        count = q.value(0).toInt();
                    }
                    inspect.close();
                }
            }
            QSqlDatabase::removeDatabase(conn);
            return count;
        };

        // 1. Backend delete succeeds, then final route publication fails.
        {
            ScrobbleSessions sessions(db, secrets, dbPath);
            const auto stored = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::SessionMemory, ScrobbleSessions::secret(u"token-phase3-fail"_s),
                           [stored](Result r) { *stored = r; });
            QTRY_VERIFY(stored->has_value());
            QCOMPARE(**stored, Result::Ok);

            const QString trigConn = u"sessions-phase3-trigger"_s;
            {
                QSqlDatabase tdb = QSqlDatabase::addDatabase(u"QSQLITE"_s, trigConn);
                tdb.setDatabaseName(dbPath);
                QVERIFY(tdb.open());
                QSqlQuery q(tdb);
                QVERIFY(q.exec(u"CREATE TRIGGER reject_route_update BEFORE UPDATE ON scrobbler_session_routes "
                               "BEGIN SELECT RAISE(ABORT, 'blocked'); END"_s));
                tdb.close();
            }
            QSqlDatabase::removeDatabase(trigConn);

            const auto disconnected = std::make_shared<std::optional<Result>>();
            sessions.disconnect(id, [disconnected](Result r) { *disconnected = r; });
            QTRY_VERIFY(disconnected->has_value());
            QCOMPARE(**disconnected, Result::Unavailable);
            QCOMPARE(pendingDisconnectCount(), 1);

            {
                QSqlDatabase tdb = QSqlDatabase::addDatabase(u"QSQLITE"_s, trigConn);
                tdb.setDatabaseName(dbPath);
                QVERIFY(tdb.open());
                QSqlQuery q(tdb);
                QVERIFY(q.exec(u"DROP TRIGGER reject_route_update"_s));
                tdb.close();
            }
            QSqlDatabase::removeDatabase(trigConn);
        }

        // Reopening reconciles the pending disconnect against the missing secret
        // and durably transitions the route to disconnected.
        {
            ScrobbleSessions reopened(db, secrets, dbPath);
            const auto readReconciled = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readReconciled](Result r, QByteArrayView) { *readReconciled = r; });
            QTRY_VERIFY(readReconciled->has_value());
            QCOMPARE(**readReconciled, Result::Missing);
            QCOMPARE(persistedBackend(dbPath, id), u"disconnected"_s);
            QCOMPARE(pendingDisconnectCount(), 0);
        }

        // 2. Crash after recording intent, before backend delete ran: the secret
        // still exists, so recovery clears the abandoned intent and keeps the route active.
        {
            ScrobbleSessions sessions(db, secrets, dbPath);
            const auto stored = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::SessionMemory, ScrobbleSessions::secret(u"token-pre-delete-crash"_s),
                           [stored](Result r) { *stored = r; });
            QTRY_VERIFY(stored->has_value());
            QCOMPARE(**stored, Result::Ok);

            const QString seedConn = u"sessions-pre-delete-seed"_s;
            {
                QSqlDatabase sdb = QSqlDatabase::addDatabase(u"QSQLITE"_s, seedConn);
                sdb.setDatabaseName(dbPath);
                QVERIFY(sdb.open());
                QSqlQuery q(sdb);
                QVERIFY(q.prepare(u"INSERT INTO scrobbler_session_disconnects(id, backend, slot) "
                                  "SELECT id, backend, slot FROM scrobbler_session_routes WHERE id = ?"_s));
                q.addBindValue(id);
                QVERIFY(q.exec());
                sdb.close();
            }
            QSqlDatabase::removeDatabase(seedConn);
        }
        {
            ScrobbleSessions reopened(db, secrets, dbPath);
            const auto readRecovered = std::make_shared<std::optional<std::pair<Result, QByteArray>>>();
            reopened.read(id, [readRecovered](Result r, QByteArrayView bytes) {
                *readRecovered = {r, QByteArray(bytes.data(), bytes.size())};
            });
            QTRY_VERIFY(readRecovered->has_value());
            QCOMPARE((*readRecovered)->first, Result::Ok);
            QCOMPARE((*readRecovered)->second, QByteArrayLiteral("token-pre-delete-crash"));
            QCOMPARE(persistedBackend(dbPath, id), u"session-memory"_s);
            QCOMPARE(pendingDisconnectCount(), 0);
        }
    }

    void ordinaryDisconnectRecoveryRemovesAndFlushesLegacySetting()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath(u"library.sqlite"_s);
        const QString stateDir = dir.filePath(u"state"_s);
        QVERIFY(QDir().mkpath(stateDir));
        QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

        Database db(u"sessions-ordinary-recover-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
        QVERIFY2(db.open(dbPath), qPrintable(db.lastError()));
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const QString key = ScrobbleSessions::legacyKey(id);
        QVERIFY(db.setSetting(key, u"ordinary-legacy-secret-token"_s));
        {
            const auto flushed = std::make_shared<std::optional<bool>>();
            db.settingsMirror()->flush(this, [flushed](bool ok) { *flushed = ok; });
            QTRY_VERIFY(flushed->has_value() && **flushed);
        }

        const auto sqlLegacyValue = [&]() -> std::optional<QString> {
            const QString conn = u"sessions-legacy-sql-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
            std::optional<QString> found;
            {
                QSqlDatabase inspect = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                inspect.setDatabaseName(dbPath);
                if (inspect.open()) {
                    QSqlQuery q(inspect);
                    if (q.prepare(u"SELECT value FROM app_settings WHERE key = ?"_s)) {
                        q.addBindValue(key);
                        if (q.exec() && q.next()) found = q.value(0).toString();
                    }
                    inspect.close();
                }
            }
            QSqlDatabase::removeDatabase(conn);
            return found;
        };
        const auto pendingCount = [&]() {
            const QString conn = u"sessions-pending-ord-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
            int count = -1;
            {
                QSqlDatabase inspect = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                inspect.setDatabaseName(dbPath);
                if (inspect.open()) {
                    QSqlQuery q(inspect);
                    if (q.exec(u"SELECT COUNT(*) FROM scrobbler_session_disconnects"_s) && q.next()) {
                        count = q.value(0).toInt();
                    }
                    inspect.close();
                }
            }
            QSqlDatabase::removeDatabase(conn);
            return count;
        };
        const auto execSql = [&](const QString &sql) {
            const QString conn = u"sessions-exec-ord-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
            bool ok = false;
            {
                QSqlDatabase tdb = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                tdb.setDatabaseName(dbPath);
                if (tdb.open()) {
                    QSqlQuery q(tdb);
                    ok = q.exec(sql);
                    tdb.close();
                }
            }
            QSqlDatabase::removeDatabase(conn);
            return ok;
        };

        ExtensionSecrets secrets({dir.path()}, stateDir, Backend::Passphrase);
        secrets.openVault(true, ExtensionSecrets::passphrase(u"ordinary-test-passphrase"_s));
        QTRY_VERIFY(secrets.vaultState().unlocked);

        {
            ScrobbleSessions sessions(db, secrets, dbPath);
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
            QCOMPARE(sqlLegacyValue(), std::optional<QString>(u"ordinary-legacy-secret-token"_s));
            QVERIFY(execSql(u"DROP TRIGGER reject_ord_route_update"_s));
        }

        // Block app_settings deletion temporarily to verify the pending intent
        // stays alive until the writable legacy row is actually removed and flushed.
        QVERIFY(execSql(u"CREATE TRIGGER reject_ord_legacy_delete BEFORE DELETE ON app_settings "
                        "BEGIN SELECT RAISE(ABORT, 'legacy delete blocked'); END"_s));
        {
            ScrobbleSessions reopened(db, secrets, dbPath);
            const auto failedRecover = std::make_shared<std::optional<Result>>();
            reopened.read(id, [failedRecover](Result r, QByteArrayView) { *failedRecover = r; });
            QTRY_VERIFY(failedRecover->has_value());
            QCOMPARE(**failedRecover, Result::Unavailable);
            QCOMPARE(pendingCount(), 1);
            QCOMPARE(sqlLegacyValue(), std::optional<QString>(u"ordinary-legacy-secret-token"_s));

            QVERIFY(execSql(u"DROP TRIGGER reject_ord_legacy_delete"_s));

            const auto recovered = std::make_shared<std::optional<Result>>();
            reopened.read(id, [recovered](Result r, QByteArrayView) { *recovered = r; });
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
        const QString stateDir = dir.filePath(u"state"_s);
        QVERIFY(QDir().mkpath(stateDir));
        QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

        Database db(u"sessions-bridged-recover-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
        QVERIFY2(db.open(dbPath), qPrintable(db.lastError()));
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const QString key = ScrobbleSessions::legacyKey(id);
        QVERIFY(db.setSetting(key, u"retained-source-token"_s));
        {
            const auto flushed = std::make_shared<std::optional<bool>>();
            db.settingsMirror()->flush(this, [flushed](bool ok) { *flushed = ok; });
            QTRY_VERIFY(flushed->has_value() && **flushed);
        }

        const auto retainedReader = [key](const QString &k) {
            return k == key ? u"retained-source-token"_s : QString();
        };
        const auto execSql = [&](const QString &sql) {
            const QString conn = u"sessions-exec-br-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
            bool ok = false;
            {
                QSqlDatabase tdb = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                tdb.setDatabaseName(dbPath);
                if (tdb.open()) {
                    QSqlQuery q(tdb);
                    ok = q.exec(sql);
                    tdb.close();
                }
            }
            QSqlDatabase::removeDatabase(conn);
            return ok;
        };

        ExtensionSecrets secrets({dir.path()}, stateDir, Backend::Passphrase);
        secrets.openVault(true, ExtensionSecrets::passphrase(u"bridged-test-passphrase"_s));
        QTRY_VERIFY(secrets.vaultState().unlocked);

        {
            ScrobbleSessions sessions(db, secrets, dbPath, retainedReader);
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
            ScrobbleSessions reopened(db, secrets, dbPath, retainedReader);
            const auto recovered = std::make_shared<std::optional<Result>>();
            reopened.read(id, [recovered](Result r, QByteArrayView) { *recovered = r; });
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
        const QString checkConn = u"sessions-br-check-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
        QString persisted;
        {
            QSqlDatabase inspect = QSqlDatabase::addDatabase(u"QSQLITE"_s, checkConn);
            inspect.setDatabaseName(dbPath);
            QVERIFY(inspect.open());
            QSqlQuery q(inspect);
            QVERIFY(q.prepare(u"SELECT value FROM app_settings WHERE key = ?"_s));
            q.addBindValue(key);
            QVERIFY(q.exec() && q.next());
            persisted = q.value(0).toString();
            inspect.close();
        }
        QSqlDatabase::removeDatabase(checkConn);
        QCOMPARE(persisted, u"retained-source-token"_s);
    }

    void legacyThreeColumnPendingDisconnectUpgradeInfersAuthority()
    {
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const QString key = ScrobbleSessions::legacyKey(id);

        const auto runCase = [&](bool bridged) {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const QString dbPath = dir.filePath(u"library.sqlite"_s);
            const QString stateDir = dir.filePath(u"state"_s);
            QVERIFY(QDir().mkpath(stateDir));
            QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

            Database db(u"sessions-legacy-upgrade-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
            QVERIFY2(db.open(dbPath), qPrintable(db.lastError()));
            const QString initialToken = bridged ? u"retained-upgrade-token"_s : u"ordinary-upgrade-token"_s;
            QVERIFY(db.setSetting(key, initialToken));
            {
                const auto flushed = std::make_shared<std::optional<bool>>();
                db.settingsMirror()->flush(this, [flushed](bool ok) { *flushed = ok; });
                QTRY_VERIFY(flushed->has_value() && **flushed);
            }

            const auto execSql = [&](const QString &sql) {
                const QString conn = u"sessions-upg-exec-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
                bool ok = false;
                {
                    QSqlDatabase tdb = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                    tdb.setDatabaseName(dbPath);
                    if (tdb.open()) {
                        QSqlQuery q(tdb);
                        ok = q.exec(sql);
                        tdb.close();
                    }
                }
                QSqlDatabase::removeDatabase(conn);
                return ok;
            };
            const auto sqlLegacyValue = [&]() -> std::optional<QString> {
                const QString conn = u"sessions-upg-val-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
                std::optional<QString> found;
                {
                    QSqlDatabase inspect = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                    inspect.setDatabaseName(dbPath);
                    if (inspect.open()) {
                        QSqlQuery q(inspect);
                        if (q.prepare(u"SELECT value FROM app_settings WHERE key = ?"_s)) {
                            q.addBindValue(key);
                            if (q.exec() && q.next()) found = q.value(0).toString();
                        }
                        inspect.close();
                    }
                }
                QSqlDatabase::removeDatabase(conn);
                return found;
            };
            const auto pendingCount = [&]() {
                const QString conn = u"sessions-upg-cnt-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
                int count = -1;
                {
                    QSqlDatabase inspect = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                    inspect.setDatabaseName(dbPath);
                    if (inspect.open()) {
                        QSqlQuery q(inspect);
                        if (q.exec(u"SELECT COUNT(*) FROM scrobbler_session_disconnects"_s) && q.next()) {
                            count = q.value(0).toInt();
                        }
                        inspect.close();
                    }
                }
                QSqlDatabase::removeDatabase(conn);
                return count;
            };

            ScrobbleSessions::RetainedSettings retained;
            if (bridged) {
                retained = [key, initialToken](const QString &k) { return k == key ? initialToken : QString(); };
            }

            ExtensionSecrets secrets({dir.path()}, stateDir, Backend::Passphrase);
            secrets.openVault(true, ExtensionSecrets::passphrase(u"upgrade-test-passphrase"_s));
            QTRY_VERIFY(secrets.vaultState().unlocked);

            {
                ScrobbleSessions sessions(db, secrets, dbPath, retained);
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
                ScrobbleSessions reopened(db, secrets, dbPath, retained);
                const auto recovered = std::make_shared<std::optional<Result>>();
                reopened.read(id, [recovered](Result r, QByteArrayView) { *recovered = r; });
                QTRY_VERIFY(recovered->has_value());
                QCOMPARE(**recovered, Result::Missing);
                QCOMPARE(persistedBackend(dbPath, id), u"disconnected"_s);
                QCOMPARE(pendingCount(), 0);
                if (bridged) {
                    QCOMPARE(sqlLegacyValue(), std::optional<QString>(initialToken));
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
        const QString stateDir = dir.filePath(u"state"_s);
        QVERIFY(QDir().mkpath(stateDir));
        QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

        Database db(u"sessions-env-status-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
        QVERIFY2(db.open(dbPath), qPrintable(db.lastError()));
        ExtensionSecrets secrets({dir.path()}, stateDir, Backend::Passphrase);
        const auto id = ScrobbleDestinationConfig::listenBrainzId();

        // Bridged profiles never advertise an active environment fallback.
        {
            ScrobbleSessions bridged(db, secrets, dbPath, [](const QString &) { return QString(); });
            const auto view = bridged.status(id);
            QVERIFY(!view.environmentActive);
            QVERIFY(!view.legacyActive);
            QVERIFY(!view.backend.has_value());
        }

        // Ordinary profile with LISTENBRAINZ_TOKEN active: non-secret status
        // reports environmentActive until explicitly disconnected.
        {
            ScrobbleSessions ordinary(db, secrets, dbPath);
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
            ordinary.read(id, [&](Result r, QByteArrayView) { uploadRead = r; }, /*upload=*/true);
            QCOMPARE(uploadRead, std::optional<Result>(Result::Missing));
        }
    }

    void publishedDisconnectedPendingRowHonorsExplicitClearLegacyFlag()
    {
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const QString key = ScrobbleSessions::legacyKey(id);

        for (const bool viaStore : {false, true}) {
            for (const int clearLegacyFlag : {0, 1}) {
                QTemporaryDir dir;
                QVERIFY(dir.isValid());
                const QString dbPath = dir.filePath(u"library.sqlite"_s);
                const QString stateDir = dir.filePath(u"state"_s);
                QVERIFY(QDir().mkpath(stateDir));
                QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

                Database db(u"sessions-published-flag-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
                QVERIFY2(db.open(dbPath), qPrintable(db.lastError()));
                QVERIFY(db.setSetting(key, u"ordinary-legacy-token"_s));
                {
                    const auto flushed = std::make_shared<std::optional<bool>>();
                    db.settingsMirror()->flush(this, [flushed](bool ok) { *flushed = ok; });
                    QTRY_VERIFY(flushed->has_value() && **flushed);
                }

                ExtensionSecrets secrets({dir.path()}, stateDir, Backend::SessionMemory);
                {
                    ScrobbleSessions init(db, secrets, dbPath);
                    QCOMPARE(init.status(id).result, Result::Missing);
                }

                const auto execSql = [&](const QString &sql) {
                    const QString conn = u"sessions-pub-exec-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
                    bool ok = false;
                    {
                        QSqlDatabase tdb = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                        tdb.setDatabaseName(dbPath);
                        if (tdb.open()) {
                            QSqlQuery q(tdb);
                            ok = q.exec(sql);
                            tdb.close();
                        }
                    }
                    QSqlDatabase::removeDatabase(conn);
                    return ok;
                };
                const auto sqlLegacyValue = [&]() -> std::optional<QString> {
                    const QString conn = u"sessions-pub-val-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
                    std::optional<QString> found;
                    {
                        QSqlDatabase inspect = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                        inspect.setDatabaseName(dbPath);
                        if (inspect.open()) {
                            QSqlQuery q(inspect);
                            if (q.prepare(u"SELECT value FROM app_settings WHERE key = ?"_s)) {
                                q.addBindValue(key);
                                if (q.exec() && q.next()) found = q.value(0).toString();
                            }
                            inspect.close();
                        }
                    }
                    QSqlDatabase::removeDatabase(conn);
                    return found;
                };
                const auto pendingCount = [&]() {
                    const QString conn = u"sessions-pub-cnt-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
                    int count = -1;
                    {
                        QSqlDatabase inspect = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                        inspect.setDatabaseName(dbPath);
                        if (inspect.open()) {
                            QSqlQuery q(inspect);
                            if (q.exec(u"SELECT COUNT(*) FROM scrobbler_session_disconnects"_s) && q.next()) {
                                count = q.value(0).toInt();
                            }
                            inspect.close();
                        }
                    }
                    QSqlDatabase::removeDatabase(conn);
                    return count;
                };

                QVERIFY(execSql(QStringLiteral(
                    "INSERT INTO scrobbler_session_routes(id, backend, slot, account) "
                    "VALUES('%1', 'disconnected', 'initial', '')").arg(id)));
                QVERIFY(execSql(QStringLiteral(
                    "INSERT INTO scrobbler_session_disconnects(id, backend, slot, clear_legacy) "
                    "VALUES('%1', 'disconnected', 'initial', %2)").arg(id).arg(clearLegacyFlag)));

                ScrobbleSessions reopened(db, secrets, dbPath);
                if (!viaStore) {
                    const auto recovered = std::make_shared<std::optional<Result>>();
                    reopened.read(id, [recovered](Result r, QByteArrayView) { *recovered = r; });
                    QTRY_VERIFY(recovered->has_value());
                    QCOMPARE(**recovered, Result::Missing);
                } else {
                    const auto stored = std::make_shared<std::optional<Result>>();
                    reopened.store(id, Backend::SessionMemory, ScrobbleSessions::secret(u"fresh-session"_s),
                                   [stored](Result r) { *stored = r; });
                    QTRY_VERIFY(stored->has_value());
                    QCOMPARE(**stored, Result::Ok);
                }

                QCOMPARE(pendingCount(), 0);
                if (clearLegacyFlag == 0) {
                    QCOMPARE(sqlLegacyValue(), std::optional<QString>(u"ordinary-legacy-token"_s));
                } else {
                    QVERIFY(!sqlLegacyValue().has_value());
                }
            }
        }
    }

    void storeBeforeFirstReadReconcilesIndeterminatePendingDisconnect()
    {
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const QString key = ScrobbleSessions::legacyKey(id);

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
            const QString stateDir = dir.filePath(u"state"_s);
            QVERIFY(QDir().mkpath(stateDir));
            QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

            Database db(u"sessions-store-reconcile-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
            QVERIFY2(db.open(dbPath), qPrintable(db.lastError()));
            const QString initialToken = u"original-plaintext-token"_s;
            QVERIFY(db.setSetting(key, initialToken));
            {
                const auto flushed = std::make_shared<std::optional<bool>>();
                db.settingsMirror()->flush(this, [flushed](bool ok) { *flushed = ok; });
                QTRY_VERIFY(flushed->has_value() && **flushed);
            }

            const auto execSql = [&](const QString &sql) {
                const QString conn = u"sessions-sr-exec-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
                bool ok = false;
                {
                    QSqlDatabase tdb = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                    tdb.setDatabaseName(dbPath);
                    if (tdb.open()) {
                        QSqlQuery q(tdb);
                        ok = q.exec(sql);
                        tdb.close();
                    }
                }
                QSqlDatabase::removeDatabase(conn);
                return ok;
            };
            const auto sqlLegacyValue = [&]() -> std::optional<QString> {
                const QString conn = u"sessions-sr-val-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
                std::optional<QString> found;
                {
                    QSqlDatabase inspect = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                    inspect.setDatabaseName(dbPath);
                    if (inspect.open()) {
                        QSqlQuery q(inspect);
                        if (q.prepare(u"SELECT value FROM app_settings WHERE key = ?"_s)) {
                            q.addBindValue(key);
                            if (q.exec() && q.next()) found = q.value(0).toString();
                        }
                        inspect.close();
                    }
                }
                QSqlDatabase::removeDatabase(conn);
                return found;
            };
            const auto pendingCount = [&]() {
                const QString conn = u"sessions-sr-cnt-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
                int count = -1;
                {
                    QSqlDatabase inspect = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                    inspect.setDatabaseName(dbPath);
                    if (inspect.open()) {
                        QSqlQuery q(inspect);
                        if (q.exec(u"SELECT COUNT(*) FROM scrobbler_session_disconnects"_s) && q.next()) {
                            count = q.value(0).toInt();
                        }
                        inspect.close();
                    }
                }
                QSqlDatabase::removeDatabase(conn);
                return count;
            };

            const bool retainedProfile = kind == CaseKind::RetainedExplicitClear0
                || kind == CaseKind::RetainedUpgradedNull;
            const bool preDelete = kind == CaseKind::PreDeleteInterruptedDifferentBackend
                || kind == CaseKind::PreDeleteInterruptedSameBackend;
            ScrobbleSessions::RetainedSettings retained;
            if (retainedProfile) {
                retained = [key, initialToken](const QString &k) { return k == key ? initialToken : QString(); };
            }

            ExtensionSecrets secrets({dir.path()}, stateDir, Backend::Passphrase);
            secrets.openVault(true, ExtensionSecrets::passphrase(u"store-reconcile-passphrase"_s));
            QTRY_VERIFY(secrets.vaultState().unlocked);

            {
                ScrobbleSessions sessions(db, secrets, dbPath, retained);
                const auto adopted = std::make_shared<std::optional<Result>>();
                sessions.adopt(id, Backend::Passphrase, [adopted](Result r) { *adopted = r; });
                QTRY_VERIFY(adopted->has_value());
                QCOMPARE(**adopted, Result::Ok);

                if (preDelete) {
                    // Simulate a crash after persisting the disconnect intent
                    // and before the backend secret delete executed.
                    QVERIFY(execSql(QStringLiteral(
                        "INSERT INTO scrobbler_session_disconnects(id, backend, slot, clear_legacy) "
                        "SELECT id, backend, slot, 1 FROM scrobbler_session_routes WHERE id = '%1'").arg(id)));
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
                    "UPDATE scrobbler_session_disconnects SET clear_legacy = 0 WHERE id = '%1'").arg(id)));
            } else if (kind == CaseKind::OrdinaryUpgradedNull || kind == CaseKind::RetainedUpgradedNull) {
                QVERIFY(execSql(u"ALTER TABLE scrobbler_session_disconnects DROP COLUMN clear_legacy"_s));
            }

            // Reopen and call store() BEFORE any read().
            {
                ScrobbleSessions reopened(db, secrets, dbPath, retained);
                const Backend targetBackend = (kind == CaseKind::OrdinaryConfirmedDeleteDifferentBackend
                    || kind == CaseKind::PreDeleteInterruptedDifferentBackend)
                    ? Backend::SessionMemory : Backend::Passphrase;
                const auto stored = std::make_shared<std::optional<Result>>();
                reopened.store(id, targetBackend, ScrobbleSessions::secret(u"fresh-replacement-token"_s),
                               [stored](Result r) { *stored = r; });
                QTRY_VERIFY(stored->has_value());

                if (kind == CaseKind::PreDeleteInterruptedDifferentBackend) {
                    QCOMPARE(**stored, Result::Conflict);
                    QCOMPARE(pendingCount(), 0);
                    QCOMPARE(sqlLegacyValue(), std::optional<QString>(initialToken));
                    const auto readBack = std::make_shared<std::optional<std::pair<Result, QByteArray>>>();
                    reopened.read(id, [readBack](Result r, QByteArrayView bytes) {
                        *readBack = {r, QByteArray(bytes.data(), bytes.size())};
                    });
                    QTRY_VERIFY(readBack->has_value());
                    QCOMPARE((*readBack)->first, Result::Ok);
                    QCOMPARE((*readBack)->second, initialToken.toUtf8());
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
                    QCOMPARE(sqlLegacyValue(), std::optional<QString>(initialToken));
                }

                const auto readBack = std::make_shared<std::optional<std::pair<Result, QByteArray>>>();
                reopened.read(id, [readBack](Result r, QByteArrayView bytes) {
                    *readBack = {r, QByteArray(bytes.data(), bytes.size())};
                });
                QTRY_VERIFY(readBack->has_value());
                QCOMPARE((*readBack)->first, Result::Ok);
                QCOMPARE((*readBack)->second, QByteArrayLiteral("fresh-replacement-token"));
            }
        }
    }

    void storeAndReadRefuseToRetireLegacyCleanupWhenDeleteTriggerIgnores()
    {
        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const QString key = ScrobbleSessions::legacyKey(id);
        const QString initialToken = u"plaintext-cleanup-token"_s;

        for (const bool storeFirst : {true, false}) {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const QString dbPath = dir.filePath(u"library.sqlite"_s);
            const QString stateDir = dir.filePath(u"state"_s);
            QVERIFY(QDir().mkpath(stateDir));
            QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

            Database db(u"sessions-ignore-del-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
            QVERIFY2(db.open(dbPath), qPrintable(db.lastError()));
            QVERIFY(db.setSetting(key, initialToken));
            {
                const auto flushed = std::make_shared<std::optional<bool>>();
                db.settingsMirror()->flush(this, [flushed](bool ok) { *flushed = ok; });
                QTRY_VERIFY(flushed->has_value() && **flushed);
            }

            const auto execSql = [&](const QString &sql) {
                const QString conn = u"sessions-ign-exec-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
                bool ok = false;
                {
                    QSqlDatabase tdb = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                    tdb.setDatabaseName(dbPath);
                    if (tdb.open()) {
                        QSqlQuery q(tdb);
                        ok = q.exec(sql);
                        tdb.close();
                    }
                }
                QSqlDatabase::removeDatabase(conn);
                return ok;
            };
            const auto sqlLegacyValue = [&]() -> std::optional<QString> {
                const QString conn = u"sessions-ign-val-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
                std::optional<QString> found;
                {
                    QSqlDatabase inspect = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                    inspect.setDatabaseName(dbPath);
                    if (inspect.open()) {
                        QSqlQuery q(inspect);
                        if (q.prepare(u"SELECT value FROM app_settings WHERE key = ?"_s)) {
                            q.addBindValue(key);
                            if (q.exec() && q.next()) found = q.value(0).toString();
                        }
                        inspect.close();
                    }
                }
                QSqlDatabase::removeDatabase(conn);
                return found;
            };
            const auto pendingCount = [&]() {
                const QString conn = u"sessions-ign-cnt-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
                int count = -1;
                {
                    QSqlDatabase inspect = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                    inspect.setDatabaseName(dbPath);
                    if (inspect.open()) {
                        QSqlQuery q(inspect);
                        if (q.exec(u"SELECT COUNT(*) FROM scrobbler_session_disconnects"_s) && q.next()) {
                            count = q.value(0).toInt();
                        }
                        inspect.close();
                    }
                }
                QSqlDatabase::removeDatabase(conn);
                return count;
            };

            ExtensionSecrets secrets({dir.path()}, stateDir, Backend::Passphrase);
            secrets.openVault(true, ExtensionSecrets::passphrase(u"ignore-del-passphrase"_s));
            QTRY_VERIFY(secrets.vaultState().unlocked);

            // Adopt into Passphrase, complete backend Delete, and interrupt route publication.
            {
                ScrobbleSessions sessions(db, secrets, dbPath);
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
                QCOMPARE(sqlLegacyValue(), std::optional<QString>(initialToken));
            }

            // Suppress only app_settings DELETE silently via RAISE(IGNORE).
            QVERIFY(execSql(u"CREATE TRIGGER skip_app_settings_delete BEFORE DELETE ON app_settings "
                            "BEGIN SELECT RAISE(IGNORE); END"_s));

            {
                ScrobbleSessions reopened(db, secrets, dbPath);
                if (storeFirst) {
                    const auto stored = std::make_shared<std::optional<Result>>();
                    reopened.store(id, Backend::Passphrase, ScrobbleSessions::secret(u"replacement-token"_s),
                                   [stored](Result r) { *stored = r; });
                    QTRY_VERIFY(stored->has_value());
                    QCOMPARE(**stored, Result::Unavailable);
                    QCOMPARE(pendingCount(), 1);
                    QCOMPARE(sqlLegacyValue(), std::optional<QString>(initialToken));
                    QCOMPARE(persistedBackend(dbPath, id), u"disconnected"_s);

                    // read() must also refuse while the plaintext row persists on disk.
                    const auto readAttempt = std::make_shared<std::optional<Result>>();
                    reopened.read(id, [readAttempt](Result r, QByteArrayView) { *readAttempt = r; });
                    QTRY_VERIFY(readAttempt->has_value());
                    QCOMPARE(**readAttempt, Result::Unavailable);
                    QCOMPARE(pendingCount(), 1);
                    QCOMPARE(sqlLegacyValue(), std::optional<QString>(initialToken));
                } else {
                    const auto readAttempt = std::make_shared<std::optional<Result>>();
                    reopened.read(id, [readAttempt](Result r, QByteArrayView) { *readAttempt = r; });
                    QTRY_VERIFY(readAttempt->has_value());
                    QCOMPARE(**readAttempt, Result::Unavailable);
                    QCOMPARE(pendingCount(), 1);
                    QCOMPARE(sqlLegacyValue(), std::optional<QString>(initialToken));
                    QCOMPARE(persistedBackend(dbPath, id), u"disconnected"_s);

                    // store() must also refuse while the plaintext row persists on disk.
                    const auto stored = std::make_shared<std::optional<Result>>();
                    reopened.store(id, Backend::Passphrase, ScrobbleSessions::secret(u"replacement-token"_s),
                                   [stored](Result r) { *stored = r; });
                    QTRY_VERIFY(stored->has_value());
                    QCOMPARE(**stored, Result::Unavailable);
                    QCOMPARE(pendingCount(), 1);
                    QCOMPARE(sqlLegacyValue(), std::optional<QString>(initialToken));
                }

                // Lifting the trigger completes cleanup, retires the intent, and allows recovery.
                QVERIFY(execSql(u"DROP TRIGGER skip_app_settings_delete"_s));

                if (storeFirst) {
                    const auto stored = std::make_shared<std::optional<Result>>();
                    reopened.store(id, Backend::Passphrase, ScrobbleSessions::secret(u"replacement-token"_s),
                                   [stored](Result r) { *stored = r; });
                    QTRY_VERIFY(stored->has_value());
                    QCOMPARE(**stored, Result::Ok);
                    QCOMPARE(pendingCount(), 0);
                    QVERIFY(!sqlLegacyValue().has_value());
                    QCOMPARE(persistedBackend(dbPath, id), u"passphrase"_s);

                    const auto readBack = std::make_shared<std::optional<std::pair<Result, QByteArray>>>();
                    reopened.read(id, [readBack](Result r, QByteArrayView bytes) {
                        *readBack = {r, QByteArray(bytes.data(), bytes.size())};
                    });
                    QTRY_VERIFY(readBack->has_value());
                    QCOMPARE((*readBack)->first, Result::Ok);
                    QCOMPARE((*readBack)->second, QByteArrayLiteral("replacement-token"));
                } else {
                    const auto recovered = std::make_shared<std::optional<Result>>();
                    reopened.read(id, [recovered](Result r, QByteArrayView) { *recovered = r; });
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
        const QString stateDir = dir.filePath(u"state"_s);
        QVERIFY(QDir().mkpath(stateDir));
        QCOMPARE(::chmod(QFile::encodeName(stateDir).constData(), 0700), 0);

        Database db(u"sessions-raise-ignore-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces));
        QVERIFY2(db.open(dbPath), qPrintable(db.lastError()));
        ExtensionSecrets secrets({dir.path()}, stateDir, Backend::Passphrase);
        secrets.openVault(true, ExtensionSecrets::passphrase(u"raise-ignore-passphrase"_s));
        QTRY_VERIFY(secrets.vaultState().unlocked);

        const auto id = ScrobbleDestinationConfig::listenBrainzId();
        const auto execSql = [&](const QString &sql) {
            const QString conn = u"sessions-ri-exec-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
            bool ok = false;
            {
                QSqlDatabase tdb = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                tdb.setDatabaseName(dbPath);
                if (tdb.open()) {
                    QSqlQuery q(tdb);
                    ok = q.exec(sql);
                    tdb.close();
                }
            }
            QSqlDatabase::removeDatabase(conn);
            return ok;
        };
        const auto tableCount = [&](const QString &table) {
            const QString conn = u"sessions-ri-cnt-"_s + QUuid::createUuid().toString(QUuid::WithoutBraces);
            int count = -1;
            {
                QSqlDatabase inspect = QSqlDatabase::addDatabase(u"QSQLITE"_s, conn);
                inspect.setDatabaseName(dbPath);
                if (inspect.open()) {
                    QSqlQuery q(inspect);
                    if (q.exec(u"SELECT COUNT(*) FROM "_s + table) && q.next()) {
                        count = q.value(0).toInt();
                    }
                    inspect.close();
                }
            }
            QSqlDatabase::removeDatabase(conn);
            return count;
        };

        // 1. Ordinary profile using only LISTENBRAINZ_TOKEN: BEFORE INSERT RAISE(IGNORE)
        // on scrobbler_session_routes or scrobbler_session_disconnects must make
        // disconnect() fail atomically instead of claiming success and losing suppression.
        {
            ScrobbleSessions sessions(db, secrets, dbPath);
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
                ScrobbleSessions reopened(db, secrets, dbPath);
                const auto readEnv = std::make_shared<std::optional<std::pair<Result, QByteArray>>>();
                reopened.read(id, [readEnv](Result r, QByteArrayView bytes) {
                    *readEnv = {r, QByteArray(bytes.data(), bytes.size())};
                }, /*upload=*/true);
                QTRY_VERIFY(readEnv->has_value());
                QCOMPARE((*readEnv)->first, Result::Ok);
                QCOMPARE((*readEnv)->second, QByteArrayLiteral("synthetic-env-raise-ignore-token"));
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

            ScrobbleSessions reopened(db, secrets, dbPath);
            const auto readAfter = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readAfter](Result r, QByteArrayView) { *readAfter = r; }, /*upload=*/true);
            QTRY_VERIFY(readAfter->has_value());
            QCOMPARE(**readAfter, Result::Missing);
        }

        // 2. store() must reject BEFORE INSERT and BEFORE UPDATE RAISE(IGNORE) on
        // scrobbler_session_routes and preserve the prior active route on rotation failure.
        QVERIFY(execSql(u"DELETE FROM scrobbler_session_routes"_s));
        {
            ScrobbleSessions sessions(db, secrets, dbPath);
            QVERIFY(execSql(u"CREATE TRIGGER skip_store_route_ins BEFORE INSERT ON scrobbler_session_routes "
                            "BEGIN SELECT RAISE(IGNORE); END"_s));
            const auto storeInsFail = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::Passphrase, ScrobbleSessions::secret(u"token-v1"_s),
                           [storeInsFail](Result r) { *storeInsFail = r; });
            QTRY_VERIFY(storeInsFail->has_value());
            QCOMPARE(**storeInsFail, Result::Unavailable);
            QCOMPARE(tableCount(u"scrobbler_session_routes"_s), 0);
            QVERIFY(execSql(u"DROP TRIGGER skip_store_route_ins"_s));

            const auto storeV1 = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::Passphrase, ScrobbleSessions::secret(u"token-v1"_s),
                           [storeV1](Result r) { *storeV1 = r; });
            QTRY_VERIFY(storeV1->has_value());
            QCOMPARE(**storeV1, Result::Ok);
            QCOMPARE(persistedBackend(dbPath, id), u"passphrase"_s);

            QVERIFY(execSql(u"CREATE TRIGGER skip_store_route_upd BEFORE UPDATE ON scrobbler_session_routes "
                            "BEGIN SELECT RAISE(IGNORE); END"_s));
            const auto rotateFail = std::make_shared<std::optional<Result>>();
            sessions.store(id, Backend::Passphrase, ScrobbleSessions::secret(u"token-v2"_s),
                           [rotateFail](Result r) { *rotateFail = r; });
            QTRY_VERIFY(rotateFail->has_value());
            QCOMPARE(**rotateFail, Result::Unavailable);
            QVERIFY(execSql(u"DROP TRIGGER skip_store_route_upd"_s));

            // Original slot and token must stay intact after skipped rotation update.
            const auto readV1 = std::make_shared<std::optional<std::pair<Result, QByteArray>>>();
            sessions.read(id, [readV1](Result r, QByteArrayView bytes) {
                *readV1 = {r, QByteArray(bytes.data(), bytes.size())};
            });
            QTRY_VERIFY(readV1->has_value());
            QCOMPARE((*readV1)->first, Result::Ok);
            QCOMPARE((*readV1)->second, QByteArrayLiteral("token-v1"));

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

            const auto readStillV1 = std::make_shared<std::optional<std::pair<Result, QByteArray>>>();
            sessions.read(id, [readStillV1](Result r, QByteArrayView bytes) {
                *readStillV1 = {r, QByteArray(bytes.data(), bytes.size())};
            });
            QTRY_VERIFY(readStillV1->has_value());
            QCOMPARE((*readStillV1)->first, Result::Ok);
            QCOMPARE((*readStillV1)->second, QByteArrayLiteral("token-v1"));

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
            ScrobbleSessions reopened(db, secrets, dbPath);
            const auto readBlocked = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readBlocked](Result r, QByteArrayView) { *readBlocked = r; });
            QTRY_VERIFY(readBlocked->has_value());
            QCOMPARE(**readBlocked, Result::Unavailable);
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 1);

            const auto storeBlocked = std::make_shared<std::optional<Result>>();
            reopened.store(id, Backend::Passphrase, ScrobbleSessions::secret(u"token-v3"_s),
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
            ScrobbleSessions reopened(db, secrets, dbPath);
            const auto readDelSkip = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readDelSkip](Result r, QByteArrayView) { *readDelSkip = r; });
            QTRY_VERIFY(readDelSkip->has_value());
            QCOMPARE(**readDelSkip, Result::Unavailable);
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 1);
            QCOMPARE(persistedBackend(dbPath, id), u"disconnected"_s);
        }
        QVERIFY(execSql(u"DROP TRIGGER skip_disc_del"_s));

        {
            ScrobbleSessions reopened(db, secrets, dbPath);
            const auto readRecovered = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readRecovered](Result r, QByteArrayView) { *readRecovered = r; });
            QTRY_VERIFY(readRecovered->has_value());
            QCOMPARE(**readRecovered, Result::Missing);
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 0);

            // Pre-delete crash recovery via read() must also fail when pending disconnect deletion is skipped.
            const auto storeV3 = std::make_shared<std::optional<Result>>();
            reopened.store(id, Backend::Passphrase, ScrobbleSessions::secret(u"token-v3"_s),
                           [storeV3](Result r) { *storeV3 = r; });
            QTRY_VERIFY(storeV3->has_value());
            QCOMPARE(**storeV3, Result::Ok);
        }
        QVERIFY(execSql(QStringLiteral(
            "INSERT INTO scrobbler_session_disconnects(id, backend, slot, clear_legacy) "
            "SELECT id, backend, slot, 1 FROM scrobbler_session_routes WHERE id = '%1'").arg(id)));
        QVERIFY(execSql(u"CREATE TRIGGER skip_predelete_del BEFORE DELETE ON scrobbler_session_disconnects "
                        "BEGIN SELECT RAISE(IGNORE); END"_s));
        {
            ScrobbleSessions reopened(db, secrets, dbPath);
            const auto readPreDelFail = std::make_shared<std::optional<Result>>();
            reopened.read(id, [readPreDelFail](Result r, QByteArrayView) { *readPreDelFail = r; });
            QTRY_VERIFY(readPreDelFail->has_value());
            QCOMPARE(**readPreDelFail, Result::Unavailable);
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 1);

            QVERIFY(execSql(u"DROP TRIGGER skip_predelete_del"_s));
            const auto readPreDelOk = std::make_shared<std::optional<std::pair<Result, QByteArray>>>();
            reopened.read(id, [readPreDelOk](Result r, QByteArrayView bytes) {
                *readPreDelOk = {r, QByteArray(bytes.data(), bytes.size())};
            });
            QTRY_VERIFY(readPreDelOk->has_value());
            QCOMPARE((*readPreDelOk)->first, Result::Ok);
            QCOMPARE((*readPreDelOk)->second, QByteArrayLiteral("token-v3"));
            QCOMPARE(tableCount(u"scrobbler_session_disconnects"_s), 0);
        }
    }
};

QTEST_GUILESS_MAIN(ScrobbleSessionsTest)
#include "test_scrobble_sessions.moc"
