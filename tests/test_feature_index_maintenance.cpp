#include <QApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QScopeGuard>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <sstream>

// The tests read the launch's maintenance state and the store's connection.
#define private public
#include "app/AppCore.h"
#include "features/FeatureStore.h"
#undef private
#include "RuntimeFixture.h"
#include "runtime/AnalysisService.h"

namespace {

constexpr auto kIndex = "idx_files_content_group";

bool writeFile(const QString &path, const QByteArray &bytes)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write(bytes) == bytes.size();
}

// Runs statements against a store on a connection of its own, closed on return.
bool execAll(const QString &path, const QStringList &statements)
{
    const QString name = QUuid::createUuid().toString(QUuid::WithoutBraces);
    bool ok = true;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(path);
        ok = db.open();
        QSqlQuery query(db);
        for (const QString &statement : statements) {
            ok = ok && query.exec(statement);
        }
        db.close();
    }
    QSqlDatabase::removeDatabase(name);
    return ok;
}

bool hasIndex(const QString &path)
{
    const QString name = QUuid::createUuid().toString(QUuid::WithoutBraces);
    bool found = false;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(path);
        db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY"));
        if (db.open()) {
            QSqlQuery query(db);
            found = query.exec(QStringLiteral("SELECT 1 FROM sqlite_master WHERE type = 'index' AND name = '%1'")
                                   .arg(QLatin1String(kIndex)))
                && query.next();
        }
        db.close();
    }
    QSqlDatabase::removeDatabase(name);
    return found;
}

// The schema the app reads, as a store last written before the index shipped.
bool writeStoreWithoutIndex(const QString &path)
{
    return QDir().mkpath(QFileInfo(path).absolutePath())
        && execAll(path, {
            QStringLiteral("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)"),
            QStringLiteral("INSERT INTO meta VALUES('schema_version', '5')"),
            QStringLiteral("CREATE TABLE files(path TEXT PRIMARY KEY, mtime INTEGER NOT NULL, size INTEGER NOT NULL,"
                           " duration_ms INTEGER, decode_hash TEXT, chromaprint_fp BLOB, content_group_id INTEGER,"
                           " analyzed_at INTEGER NOT NULL, status TEXT NOT NULL DEFAULT 'ok')"),
        });
}

// A stand-in for muzaiten on PATH. Each run appends its arguments to
// calls.log, then waits while `<command>.gate` exists. A refresh ends with an
// empty terminal result.
class FakeFeaturesHelper final {
public:
    FakeFeaturesHelper()
        : root(QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT")).filePath(QStringLiteral("helper")))
        , savedPath(qgetenv("PATH"))
    {
    }
    ~FakeFeaturesHelper() { qputenv("PATH", savedPath); }

    bool install()
    {
        const QString binary = QDir(root).filePath(QStringLiteral("muzaiten"));
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json
import pathlib
import sys
import time

root = pathlib.Path(__file__).resolve().parent
args = sys.argv[1:]
with open(root / "calls.log", "a") as log:
    log.write(json.dumps(args) + "\n")
while (root / (args[1] + ".gate")).exists():
    time.sleep(0.01)
if args[1] == "refresh":
    print(json.dumps({"event": "result", "result": {"scanned": 0}}), flush=True)
)PY";
        if (!QDir().mkpath(root) || !writeFile(binary, script)
            || !QFile::setPermissions(binary, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) {
            return false;
        }
        qputenv("PATH", root.toUtf8() + ':' + savedPath);
        return true;
    }

    bool hold(const QString &command) const
    {
        return writeFile(QDir(root).filePath(command + QStringLiteral(".gate")), {});
    }
    bool release(const QString &command) const
    {
        return QFile::remove(QDir(root).filePath(command + QStringLiteral(".gate")));
    }

    QList<QStringList> calls() const
    {
        QList<QStringList> result;
        QFile log(QDir(root).filePath(QStringLiteral("calls.log")));
        if (log.open(QIODevice::ReadOnly)) {
            for (const QByteArray &line : log.readAll().split('\n')) {
                if (line.trimmed().isEmpty()) {
                    continue;
                }
                QStringList args;
                for (const QJsonValue &value : QJsonDocument::fromJson(line).array()) {
                    args << value.toString();
                }
                result << args;
            }
        }
        return result;
    }

    int count(const QString &command) const
    {
        int total = 0;
        for (const QStringList &args : calls()) {
            total += args.size() > 1 && args.first() == QStringLiteral("features") && args.at(1) == command;
        }
        return total;
    }

    const QString root;
    const QByteArray savedPath;
};

// Spins the event loop long enough for queued startup work to run.
void settle(RuntimeFixture &runtime)
{
    if (!runtime.drain()) QTest::qFail("Runtime barrier did not settle", __FILE__, __LINE__);
    QTest::qWait(100);
    if (!runtime.drain()) QTest::qFail("Runtime barrier did not settle", __FILE__, __LINE__);
}

} // namespace

// The app adds a store's missing indexes once per launch, in the background,
// through `muzaiten features indexes`, unless an analysis run (which creates
// them itself) is active.
class FeatureIndexMaintenanceTest final : public QObject {
    Q_OBJECT

private slots:
    void init()
    {
        QVERIFY(m_stateRoot.isValid());
        const QString testRoot = m_stateRoot.filePath(QString::fromLatin1(QTest::currentTestFunction()));
        QVERIFY(QDir().mkpath(testRoot));
        qputenv("MUZAITEN_STATE_ROOT", testRoot.toUtf8());
        qputenv("MUZAITEN_DEMO_SILENT_AUDIO", "1");
    }

    void cleanup()
    {
        qunsetenv("MUZAITEN_STATE_ROOT");
        qunsetenv("MUZAITEN_DEMO_SILENT_AUDIO");
    }

    // Rejects a launch that leaves a store without the index on the slow path,
    // and one that starts the run again within the same launch.
    void missingIndexStartsExactlyOneRun()
    {
        FakeFeaturesHelper helper;
        QVERIFY(helper.install());
        QVERIFY(writeStoreWithoutIndex(QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT"))
                                           .filePath(QStringLiteral("data/features.sqlite"))));
        RuntimeFixture runtime;
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        QTRY_COMPARE(helper.count(QStringLiteral("indexes")), 1);
        QCOMPARE(helper.calls().first(),
                 (QStringList{QStringLiteral("features"), QStringLiteral("indexes"), QStringLiteral("--features"), core.featuresPath()}));
        QTRY_VERIFY(!core.featureIndexMaintenanceRunning());

        core.maintainFeatureIndexes();
        settle(runtime);
        QCOMPARE(helper.count(QStringLiteral("indexes")), 1);
        QVERIFY(!core.featureIndexMaintenanceRunning());
    }

    // Rejects a run against a store that needs none.
    void storeWithIndexStartsNoRun()
    {
        FakeFeaturesHelper helper;
        QVERIFY(helper.install());
        const QString store = QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT"))
                                  .filePath(QStringLiteral("data/features.sqlite"));
        QVERIFY(writeStoreWithoutIndex(store));
        QVERIFY(execAll(store, {QStringLiteral("CREATE INDEX %1 ON files(content_group_id)").arg(QLatin1String(kIndex))}));
        RuntimeFixture runtime;
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        // Past the launch delay a store without the index waits out.
        QTest::qWait(3000);
        QVERIFY(!core.m_featureIndexMaintenanceTried);
        QCOMPARE(helper.calls().size(), 0);
    }

    // Rejects a run that would contend with an active analysis for the lock.
    void activeAnalysisSuppressesTheRun()
    {
        FakeFeaturesHelper helper;
        QVERIFY(helper.install());
        QVERIFY(helper.hold(QStringLiteral("refresh")));
        QVERIFY(writeStoreWithoutIndex(QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT"))
                                           .filePath(QStringLiteral("data/features.sqlite"))));
        RuntimeFixture runtime;
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        runtime.client().post([](AppCore &value) { value.analysisService()->start(AppCore::featuresBinary()); });
        QVERIFY(runtime.drain());
        QVERIFY(core.analysisService()->status().running);
        QTRY_COMPARE(helper.count(QStringLiteral("refresh")), 1);
        QTRY_VERIFY(core.m_featureIndexMaintenanceTried);
        settle(runtime);
        QCOMPARE(helper.count(QStringLiteral("indexes")), 0);

        QVERIFY(helper.release(QStringLiteral("refresh")));
        QTRY_VERIFY(!core.analysisService()->status().running);
        settle(runtime);
        QCOMPARE(helper.count(QStringLiteral("indexes")), 0);
    }

    // Rejects a refresh started while the index run holds the writer lock,
    // which would fail as busy.
    void analysisWaitsForTheRun()
    {
        FakeFeaturesHelper helper;
        QVERIFY(helper.install());
        QVERIFY(helper.hold(QStringLiteral("indexes")));
        QVERIFY(helper.hold(QStringLiteral("refresh")));
        QVERIFY(writeStoreWithoutIndex(QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT"))
                                           .filePath(QStringLiteral("data/features.sqlite"))));
        RuntimeFixture runtime;
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        QTRY_COMPARE(helper.count(QStringLiteral("indexes")), 1);
        QVERIFY(core.featureIndexMaintenanceRunning());

        runtime.client().post([](AppCore &value) { value.analysisService()->start(AppCore::featuresBinary()); });
        QVERIFY(runtime.drain());
        runtime.client().post([](AppCore &value) { value.analysisService()->start(AppCore::featuresBinary()); });
        QVERIFY(runtime.drain());
        settle(runtime);
        QVERIFY(core.analysisService()->status().running);
        QCOMPARE(core.analysisService()->status().phase, QStringLiteral("waiting"));
        QCOMPARE(helper.count(QStringLiteral("refresh")), 0);

        QVERIFY(helper.release(QStringLiteral("indexes")));
        QTRY_COMPARE(helper.count(QStringLiteral("refresh")), 1);
        QVERIFY(core.analysisService()->status().running);
        QVERIFY(helper.release(QStringLiteral("refresh")));
        QTRY_VERIFY(!core.analysisService()->status().running);
        settle(runtime);
        QCOMPARE(helper.count(QStringLiteral("refresh")), 1);
    }

    // With the real helper: the store gains the index, and the read-only
    // connection the app opened before it existed plans group lookups with it.
    // Rejects a connection that keeps scanning `files` until the next launch.
    void realHelperIndexesTheOpenConnection()
    {
        const QString root = QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT")).filePath(QStringLiteral("real-helper"));
        const QString helper = QDir(root).filePath(QStringLiteral("muzaiten"));
        QVERIFY(QDir().mkpath(root));
        const QString featuresBinary = qEnvironmentVariable("MUZAITEN_BINARY");
        QVERIFY2(QFileInfo(featuresBinary).isExecutable(), "Set MUZAITEN_BINARY to the built native helper");
        QVERIFY(QFile::link(featuresBinary, helper));
        const QByteArray savedPath = qgetenv("PATH");
        qputenv("PATH", root.toUtf8() + ':' + savedPath);
        const auto restore = qScopeGuard([&savedPath]() { qputenv("PATH", savedPath); });

        const QString store = QDir(qEnvironmentVariable("MUZAITEN_STATE_ROOT"))
                                  .filePath(QStringLiteral("data/features.sqlite"));
        const QString library = QDir(root).filePath(QStringLiteral("library.sqlite"));
        QVERIFY(execAll(library, {QStringLiteral("CREATE TABLE tracks(path TEXT, file_mtime INTEGER,"
                                                 " file_size INTEGER, missing INTEGER, scan_error TEXT)")}));
        QVERIFY(QDir().mkpath(QFileInfo(store).absolutePath()));
        QProcess refresh;
        refresh.start(helper, {QStringLiteral("features"), QStringLiteral("refresh"), QStringLiteral("--library"), library,
                               QStringLiteral("--features"), store, QStringLiteral("--no-semantic")});
        QVERIFY(refresh.waitForFinished(60000));
        QCOMPARE(refresh.exitCode(), 0);
        QVERIFY(execAll(store, {QStringLiteral("DROP INDEX %1").arg(QLatin1String(kIndex))}));

        RuntimeFixture runtime;
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        QVERIFY(core.features()->isOpen());
        QCOMPARE(core.features()->missingIndexes(), QStringList{QString::fromLatin1(kIndex)});
        QTRY_VERIFY(core.m_featureIndexMaintenanceTried);
        QTRY_VERIFY_WITH_TIMEOUT(!core.featureIndexMaintenanceRunning(), 30000);
        QVERIFY(hasIndex(store));

        QVERIFY(core.features()->missingIndexes().isEmpty());
        QSqlQuery plan(core.features()->m_db);
        QVERIFY(plan.exec(QStringLiteral("EXPLAIN QUERY PLAN SELECT path FROM files WHERE content_group_id = 1")));
        QString detail;
        while (plan.next()) {
            detail += plan.value(3).toString() + QLatin1Char(' ');
        }
        QVERIFY2(detail.contains(QLatin1String(kIndex)), qPrintable(detail));
    }

private:
    QTemporaryDir m_stateRoot{QDir(QDir::tempPath()).filePath(QStringLiteral("feature-index-XXXXXX"))};
};

QTEST_GUILESS_MAIN(FeatureIndexMaintenanceTest)
#include "test_feature_index_maintenance.moc"
