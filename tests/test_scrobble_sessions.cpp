#include "db/Database.h"
#include "extensions/ExtensionSecrets.h"
#include "scrobble/ScrobbleDestination.h"
#include "scrobble/ScrobbleSessions.h"

#include <QDir>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

#include <atomic>
#include <chrono>
#include <optional>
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
};

QTEST_GUILESS_MAIN(ScrobbleSessionsTest)
#include "test_scrobble_sessions.moc"
