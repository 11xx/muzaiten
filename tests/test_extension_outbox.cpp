#include "extensions/ExtensionOutbox.h"

#include <QDateTime>
#include <QFile>
#include <QJsonDocument>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <memory>

namespace {
void awaitCallback(auto ready)
{
    if (!QTest::qWaitFor(std::move(ready), 5000))
        QTest::qFail("The outbox callback did not finish", __FILE__, __LINE__);
}
struct Completion {
    bool done = false, ok = false;
    QString error;
};
struct Pending {
    bool done = false;
    QVector<ExtensionOutboxEvent> events;
    QString error;
};
struct Backlogs {
    bool done = false;
    QVector<ExtensionBacklog> values;
    QString error;
};
class Box {
public:
    explicit Box(const QString &path) : outbox(std::make_unique<ExtensionOutbox>(path)) {}
    ~Box() { close(); }
    std::unique_ptr<ExtensionOutbox> outbox;
    std::shared_ptr<Completion> initialize()
    {
        auto result = std::make_shared<Completion>();
        outbox->initialize([result](bool ok, QString error) {
            result->ok = ok; result->error = std::move(error); result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result;
    }
    std::shared_ptr<Completion> append(const QString &extension, const QJsonObject &event)
    {
        auto result = std::make_shared<Completion>();
        outbox->append(extension, event, [result](bool ok, QString error) {
            result->ok = ok; result->error = std::move(error); result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result;
    }
    std::shared_ptr<Completion> acknowledge(const QString &extension, QVector<qint64> delivered)
    {
        auto result = std::make_shared<Completion>();
        outbox->acknowledge(extension, std::move(delivered), [result](bool ok, QString error) {
            result->ok = ok; result->error = std::move(error); result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result;
    }
    std::shared_ptr<Pending> pending(const QString &extension, qint64 after = 0, int limit = 256)
    {
        auto result = std::make_shared<Pending>();
        outbox->pending(extension, after, limit, [result](QVector<ExtensionOutboxEvent> events, QString error) {
            result->events = std::move(events); result->error = std::move(error); result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result;
    }
    std::shared_ptr<Backlogs> backlogs()
    {
        auto result = std::make_shared<Backlogs>();
        outbox->backlogs([result](QVector<ExtensionBacklog> values, QString error) {
            result->values = std::move(values); result->error = std::move(error); result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result;
    }
    bool manage(const ExtensionReportGroup &group, ExtensionReportAction action,
                ExtensionConnectionRef current = {}, qsizetype connections = 0)
    {
        auto result = std::make_shared<Completion>();
        outbox->manageReports(group, current, connections, action, [result](bool ok, QString error) {
            result->ok = ok; result->error = std::move(error); result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result->ok;
    }
    bool close()
    {
        if (!outbox) return true;
        auto closed = std::make_shared<bool>(false);
        outbox->shutdown([closed] { *closed = true; });
        const bool completed = QTest::qWaitFor([closed] { return *closed; }, 5000);
        outbox.reset();
        return completed;
    }
};
QJsonObject sessionEvent(const QString &session, int sequence, const QString &kind = QStringLiteral("ended"))
{
    return {{QStringLiteral("session"), session}, {QStringLiteral("event_seq"), sequence},
            {QStringLiteral("kind"), kind}, {QStringLiteral("item"), QStringLiteral("fixture")},
            {QStringLiteral("at_ms"), QDateTime::currentMSecsSinceEpoch()},
            {QStringLiteral("audible_ms"), 12345},
            {QStringLiteral("accounting_method"), QStringLiteral("estimated-rendered-progress")},
            {QStringLiteral("report_context"), QJsonObject{{QStringLiteral("stream_id"), QStringLiteral("durable-correlation")}}}};
}
struct Connection {
    QString name = QUuid::createUuid().toString(QUuid::Id128);
    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
    Connection() = default;
    explicit Connection(const QString &path) { db.setDatabaseName(path); }
    ~Connection() { db.close(); db = {}; QSqlDatabase::removeDatabase(name); }
};
}

class ExtensionOutboxTest final : public QObject {
    Q_OBJECT
private slots:
    void cumulativeAckIsScopedAndDurable();
    void duplicateKeysCannotDuplicateOrRewriteFacts();
    void recoveryEndsOpenSessionOnceWithCheckpointedProgress();
    void deliveryLimitNeverTruncatesUnacknowledgedRetention();
    void failedAckDoesNotClaimDurabilityOrClearBacklog();
    void callsAfterShutdownFailWithoutTheWorker();
    void schemaOneMigrationPreservesBytesAndRollsBackOnRecoveryFailure();
    void schemaTwoMigrationPreservesConnectionsAndEnrichesEvents();
    void faultyMigrationDroppingUnackedRowsFailsAndRollsBack();
    void sessionListenCorrelationIsIdempotentAndRejectsConflict();
    void migrateFingerprintPreservesConnectionIdAndBumpsGeneration();
    void newerStoreIsRefusedWithoutChangingItsJournalMode();
    void reportDecisionsAreAtomicScopedAndDurable();
};

void ExtensionOutboxTest::reportDecisionsAreAtomicScopedAndDurable()
{
    QTemporaryDir dir;
    const auto path = dir.filePath("outbox.sqlite");
    const QString id = "example.a";
    Box box(path);
    QVERIFY(box.initialize()->ok);
    const auto first = sessionEvent("first", 1);
    QVERIFY(box.append(id, first)->ok);
    QVERIFY(box.append("example.b", first)->ok);
    auto bound = sessionEvent("bound", 1);
    bound.insert("connection", "retired");
    QVERIFY(box.append(id, bound)->ok);
    const auto snapshot = box.backlogs()->values;
    QCOMPARE(snapshot.size(), 2);
    QCOMPARE(snapshot[0].groups.size(), 2);
    const auto group = snapshot[0].groups[0];
    QVERIFY(group.connection.isEmpty());
    QVERIFY(!box.manage(snapshot[0].groups[1], ExtensionReportAction::ValidateRetry));
    QVERIFY(box.manage(group, ExtensionReportAction::Hide));
    QVERIFY(!box.manage(group, ExtensionReportAction::Discard));
    QCOMPARE(box.pending(id)->events.size(), 2);
    QVERIFY(box.close());
    Box reopened(path);
    QVERIFY(reopened.initialize()->ok);
    const auto hidden = reopened.backlogs()->values[0].groups[0];
    QCOMPARE(hidden.visible, 0);
    QCOMPARE(hidden.oldestVisibleMs, 0);
    auto second = sessionEvent("second", 1);
    second.insert("at_ms", hidden.oldestMs + 1000);
    QVERIFY(reopened.append(id, second)->ok);
    QVERIFY(!reopened.manage(hidden, ExtensionReportAction::Discard));
    const auto fresh = reopened.backlogs()->values[0].groups[0];
    QCOMPARE(fresh.visible, 1);
    QCOMPARE(fresh.oldestVisibleMs, hidden.oldestMs + 1000);
    QCOMPARE(fresh.oldestMs, hidden.oldestMs);
    QCOMPARE(fresh.count, 2);
    {
        Connection inspect(path);
        QVERIFY(inspect.db.open());
        QSqlQuery sql(inspect.db);
        QVERIFY(sql.exec("INSERT INTO session_listens(extension_id,session,listen_id,created_ms) VALUES('example.a','first','listen',1)"));
        QVERIFY(sql.exec("CREATE TRIGGER refuse_discard BEFORE UPDATE OF discarded_ms ON events WHEN OLD.session='second' "
                         "BEGIN SELECT RAISE(ABORT,'test'); END"));
        QVERIFY(!reopened.manage(fresh, ExtensionReportAction::Discard));
        QCOMPARE(reopened.pending(id)->events.size(), 3);
        QVERIFY(sql.exec("DROP TRIGGER refuse_discard"));
        QVERIFY(reopened.manage(fresh, ExtensionReportAction::Discard));
        QVERIFY(reopened.append(id, first)->ok);
        QVERIFY(reopened.acknowledge(id, {group.lastSequence})->ok);
        QVERIFY(sql.exec("SELECT COUNT(*),COUNT(acked_ms) FROM events WHERE discarded_ms IS NOT NULL") && sql.next());
        QCOMPARE(sql.value(0).toInt(), 2);
        QCOMPARE(sql.value(1).toInt(), 0);
        QVERIFY(sql.exec("SELECT listen_id FROM session_listens") && sql.next());
        QCOMPARE(sql.value(0).toString(), "listen");
    }
    QVERIFY(reopened.close());
    Box finalBox(path);
    QVERIFY(finalBox.initialize()->ok);
    QCOMPARE(finalBox.pending(id)->events.size(), 1);
    QCOMPARE(finalBox.pending(id)->events[0].connectionId, "retired");
    QCOMPARE(finalBox.pending("example.b")->events.size(), 1);
}

// Claim: acknowledging A never acknowledges interleaved B events, and the
// committed result survives reopen. Rejects an UPDATE scoped only by sequence.
void ExtensionOutboxTest::cumulativeAckIsScopedAndDurable()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("extensions.sqlite"));
    Box first(path);
    const auto initialized = first.initialize();
    QVERIFY(initialized->done && initialized->ok);
    for (int i = 1; i <= 2; ++i) {
        QVERIFY(first.append(QStringLiteral("example.a"), sessionEvent(QStringLiteral("a%1").arg(i), 1))->ok);
        QVERIFY(first.append(QStringLiteral("example.b"), sessionEvent(QStringLiteral("b%1").arg(i), 1))->ok);
    }
    const auto beforeA = first.pending(QStringLiteral("example.a"));
    const auto beforeB = first.pending(QStringLiteral("example.b"));
    QVERIFY(beforeA->done && beforeA->error.isEmpty());
    QVERIFY(beforeB->done && beforeB->error.isEmpty());
    QCOMPARE(beforeA->events.size(), 2);
    QCOMPARE(beforeB->events.size(), 2);
    QVERIFY(beforeB->events.first().sequence < beforeA->events.last().sequence);
    QVERIFY(first.acknowledge(QStringLiteral("example.a"), {beforeA->events.first().sequence, beforeA->events.last().sequence})->ok);
    QVERIFY(first.close());
    Box reopened(path);
    QVERIFY(reopened.initialize()->ok);
    const auto afterA = reopened.pending(QStringLiteral("example.a"));
    const auto afterB = reopened.pending(QStringLiteral("example.b"));
    QVERIFY(afterA->done && afterA->error.isEmpty());
    QVERIFY(afterB->done && afterB->error.isEmpty());
    QVERIFY(afterA->events.isEmpty());
    QCOMPARE(afterB->events.size(), 2);
    QCOMPARE(afterB->events.first().sequence, beforeB->events.first().sequence);
    QCOMPARE(afterB->events.last().sequence, beforeB->events.last().sequence);
}

// Claim: a stable event key is idempotent and cannot be used to rewrite its
// facts. Rejects duplicate retained rows or accepting conflicting payloads.
void ExtensionOutboxTest::duplicateKeysCannotDuplicateOrRewriteFacts()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    Box box(directory.filePath(QStringLiteral("extensions.sqlite")));
    QVERIFY(box.initialize()->ok);
    auto original = sessionEvent(QStringLiteral("session"), 1);
    QVERIFY(box.append(QStringLiteral("example.a"), original)->ok);
    QVERIFY(box.append(QStringLiteral("example.a"), original)->ok);
    auto conflicting = original;
    conflicting.insert(QStringLiteral("audible_ms"), 99999);
    const auto rejected = box.append(QStringLiteral("example.a"), conflicting);
    QVERIFY(rejected->done && !rejected->ok);
    QVERIFY(!rejected->error.isEmpty());
    const auto retained = box.pending(QStringLiteral("example.a"));
    QVERIFY(retained->done && retained->error.isEmpty());
    QCOMPARE(retained->events.size(), 1);
    QCOMPARE(retained->events.first().data, original);
}

// Claim: restarting after an open session appends one interrupted terminal
// event with its last durable progress/context. Rejects missing, inflated or
// repeatedly synthesized endings.
void ExtensionOutboxTest::recoveryEndsOpenSessionOnceWithCheckpointedProgress()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("extensions.sqlite"));
    Box first(path);
    QVERIFY(first.initialize()->ok);
    const auto started = sessionEvent(QStringLiteral("session"), 1, QStringLiteral("started"));
    const auto progress = sessionEvent(QStringLiteral("session"), 2, QStringLiteral("progress"));
    QVERIFY(first.append(QStringLiteral("example.a"), started)->ok);
    QVERIFY(first.append(QStringLiteral("example.a"), progress)->ok);
    const auto before = first.pending(QStringLiteral("example.a"));
    QCOMPARE(before->events.size(), 2);
    QVERIFY(first.close());
    Box recovered(path);
    QVERIFY(recovered.initialize()->ok);
    const auto after = recovered.pending(QStringLiteral("example.a"));
    QVERIFY(after->done && after->error.isEmpty());
    QCOMPARE(after->events.size(), 3);
    QCOMPARE(after->events.first().sequence, before->events.first().sequence);
    QCOMPARE(after->events.at(1).sequence, before->events.at(1).sequence);
    const auto terminal = after->events.last().data;
    QCOMPARE(terminal.value(QStringLiteral("event_seq")).toInteger(), qint64(3));
    QCOMPARE(terminal.value(QStringLiteral("kind")).toString(), QStringLiteral("ended"));
    QCOMPARE(terminal.value(QStringLiteral("reason")).toString(), QStringLiteral("interrupted"));
    QVERIFY(terminal.value(QStringLiteral("recovered")).toBool());
    QCOMPARE(terminal.value(QStringLiteral("audible_ms")), progress.value(QStringLiteral("audible_ms")));
    QCOMPARE(terminal.value(QStringLiteral("report_context")), progress.value(QStringLiteral("report_context")));
    QVERIFY(recovered.close());
    Box again(path);
    QVERIFY(again.initialize()->ok);
    const auto stable = again.pending(QStringLiteral("example.a"));
    QCOMPARE(stable->events.size(), 3);
    QCOMPARE(stable->events.last().sequence, after->events.last().sequence);
    QCOMPARE(stable->events.last().data, terminal);
}

// Claim: the 256-event bound limits a delivery page, never durable retention.
// Rejects dropping the unacknowledged tail when a provider stops accepting it.
void ExtensionOutboxTest::deliveryLimitNeverTruncatesUnacknowledgedRetention()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("extensions.sqlite"));
    Box first(path);
    QVERIFY(first.initialize()->ok);
    struct Batch { int done = 0; bool ok = true; };
    const auto batch = std::make_shared<Batch>();
    for (int i = 1; i <= 300; ++i) {
        const QString kind = i == 1 ? QStringLiteral("started") : i == 300 ? QStringLiteral("ended") : QStringLiteral("progress");
        first.outbox->append(QStringLiteral("example.a"), sessionEvent(QStringLiteral("long-session"), i, kind),
                             [batch](bool ok, QString) { ++batch->done; batch->ok = batch->ok && ok; });
    }
    QVERIFY(QTest::qWaitFor([batch] { return batch->done == 300; }, 15000));
    QVERIFY(batch->ok);
    const auto page = first.pending(QStringLiteral("example.a"), 0, 1000);
    QVERIFY(page->done && page->error.isEmpty());
    QCOMPARE(page->events.size(), 256);
    const auto tail = first.pending(QStringLiteral("example.a"), page->events.last().sequence);
    QCOMPARE(tail->events.size(), 44);
    const auto backlog = first.backlogs();
    QVERIFY(backlog->done && backlog->error.isEmpty());
    QCOMPARE(backlog->values.size(), 1);
    QCOMPARE(backlog->values.first().count, qint64(300));
    QVERIFY(backlog->values.first().oldestMs > 0);
    QVERIFY(first.close());
    Box reopened(path);
    QVERIFY(reopened.initialize()->ok);
    const auto retained = reopened.backlogs();
    QCOMPARE(retained->values.size(), 1);
    QCOMPARE(retained->values.first().count, qint64(300));
}

// Claim: a failed SQLite acknowledgement write cannot report durable success
// or erase pending events. Rejects releasing the delivery window on acceptance
// before a successful write transaction.
void ExtensionOutboxTest::failedAckDoesNotClaimDurabilityOrClearBacklog()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("extensions.sqlite"));
    Box box(path);
    QVERIFY(box.initialize()->ok);
    QVERIFY(box.append(QStringLiteral("example.a"), sessionEvent(QStringLiteral("session"), 1))->ok);
    const auto before = box.pending(QStringLiteral("example.a"));
    QCOMPARE(before->events.size(), 1);
    Connection blocker;
    blocker.db.setDatabaseName(path);
    QVERIFY(blocker.db.open());
    QSqlQuery fault(blocker.db);
    QVERIFY(fault.exec(QStringLiteral(
        "CREATE TRIGGER fail_ack BEFORE UPDATE ON events BEGIN SELECT RAISE(ABORT, 'ack write failed'); END")));
    const auto failed = box.acknowledge(QStringLiteral("example.a"), {before->events.first().sequence});
    QVERIFY(failed->done && !failed->ok);
    QVERIFY(!failed->error.isEmpty());
    QVERIFY(fault.exec(QStringLiteral("DROP TRIGGER fail_ack")));
    const auto after = box.pending(QStringLiteral("example.a"));
    QVERIFY(after->done && after->error.isEmpty());
    QCOMPARE(after->events.size(), 1);
    QCOMPARE(after->events.first().sequence, before->events.first().sequence);
}

// Claim: every entry point completes with failure after shutdown without
// touching the worker, which the finished thread has already deleted. Rejects
// re-issuing work through a dangling worker pointer.
void ExtensionOutboxTest::callsAfterShutdownFailWithoutTheWorker()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("extensions.sqlite"));
    Box box(path);
    QVERIFY(box.initialize()->ok);
    auto closed = std::make_shared<bool>(false);
    box.outbox->shutdown([closed] { *closed = true; });
    QVERIFY(QTest::qWaitFor([closed] { return *closed; }, 5000));

    auto initialized = std::make_shared<Completion>();
    box.outbox->initialize([initialized](bool ok, QString error) {
        initialized->ok = ok; initialized->error = std::move(error); initialized->done = true;
    });
    awaitCallback([&] { return initialized->done; });
    QVERIFY(!initialized->ok);
    QVERIFY(!initialized->error.isEmpty());

    const auto appended = box.append(QStringLiteral("example.a"), sessionEvent(QStringLiteral("session"), 1));
    QVERIFY(!appended->ok);
    QVERIFY(!appended->error.isEmpty());

    const auto acknowledged = box.acknowledge(QStringLiteral("example.a"), {1});
    QVERIFY(!acknowledged->ok);
    QVERIFY(!acknowledged->error.isEmpty());

    const auto pending = box.pending(QStringLiteral("example.a"));
    QVERIFY(pending->events.isEmpty());
    QVERIFY(!pending->error.isEmpty());

    const auto backlogs = box.backlogs();
    QVERIFY(backlogs->values.isEmpty());
    QVERIFY(!backlogs->error.isEmpty());
}

// A real schema-1 store with noncanonical JSON bytes, a historical ack and
// an open session survives migration. A failing recovery insert must roll
// back the schema bump, leaving the exact same input available to retry.
void ExtensionOutboxTest::schemaOneMigrationPreservesBytesAndRollsBackOnRecoveryFailure()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("extensions.sqlite"));
    const QByteArray finished(R"({ "session": "finished", "kind":"ended", "event_seq":1 })");
    const QByteArray progress(R"({ "session": "open", "event_seq":4, "at_ms":222, "kind":"progress", "audible_ms":444 })");
    {
        Connection legacy(path);
        QVERIFY(legacy.db.open());
        QSqlQuery sql(legacy.db);
        QVERIFY(sql.exec(QStringLiteral("PRAGMA user_version=1")));
        QVERIFY(sql.exec(QStringLiteral("CREATE TABLE events (seq INTEGER PRIMARY KEY AUTOINCREMENT, extension_id TEXT NOT NULL, session TEXT NOT NULL,event_seq INTEGER NOT NULL,payload BLOB NOT NULL,created_ms INTEGER NOT NULL,acked_ms INTEGER,UNIQUE(extension_id,session,event_seq))")));
        QVERIFY(sql.exec(QStringLiteral("CREATE INDEX events_pending ON events(extension_id,acked_ms,seq)")));
        QVERIFY(sql.exec(QStringLiteral("CREATE TABLE sessions (extension_id TEXT NOT NULL, session TEXT NOT NULL,event_seq INTEGER NOT NULL,payload BLOB NOT NULL,ended INTEGER NOT NULL,PRIMARY KEY(extension_id,session))")));
        QVERIFY(sql.prepare(QStringLiteral("INSERT INTO events VALUES (?, 'example.a', ?, ?, ?, ?, ?)")));
        for (const bool ended : {true, false}) {
            sql.addBindValue(ended ? 4 : 8);
            sql.addBindValue(ended ? QStringLiteral("finished") : QStringLiteral("open"));
            sql.addBindValue(ended ? 1 : 4);
            sql.addBindValue(ended ? finished : progress);
            sql.addBindValue(ended ? 111 : 222);
            sql.addBindValue(ended ? QVariant(333) : QVariant());
            QVERIFY(sql.exec());
        }
        QVERIFY(sql.exec(QStringLiteral("INSERT INTO sessions SELECT extension_id,session,event_seq,payload,(acked_ms IS NOT NULL) FROM events")));
        QVERIFY(sql.exec(QStringLiteral("UPDATE sqlite_sequence SET seq=100 WHERE name='events'")));
        QVERIFY(sql.exec(QStringLiteral("CREATE TRIGGER fault_recovery BEFORE INSERT ON events BEGIN SELECT RAISE(ABORT,'synthetic fault'); END")));
    }

    Box migration(path);
    QVERIFY(!migration.initialize()->ok);
    {
        Connection inspect(path);
        QVERIFY(inspect.db.open());
        QSqlQuery sql(inspect.db);
        QVERIFY(sql.exec(QStringLiteral("PRAGMA journal_mode")) && sql.next());
        QCOMPARE(sql.value(0).toString(), QStringLiteral("delete"));
        QVERIFY(sql.exec(QStringLiteral("PRAGMA user_version")) && sql.next());
        QCOMPARE(sql.value(0).toInt(), 1);
        QVERIFY(sql.exec(QStringLiteral("SELECT count(*) FROM sqlite_master WHERE name LIKE 'connections%'")) && sql.next());
        QCOMPARE(sql.value(0).toInt(), 0);
        QVERIFY(sql.exec(QStringLiteral("SELECT seq,payload,acked_ms FROM events ORDER BY seq")) && sql.next());
        QCOMPARE(sql.value(0).toInt(), 4);
        QCOMPARE(sql.value(1).toByteArray(), finished);
        QCOMPARE(sql.value(2).toInt(), 333);
        QVERIFY(sql.next());
        QCOMPARE(sql.value(0).toInt(), 8);
        QCOMPARE(sql.value(1).toByteArray(), progress);
        QVERIFY(sql.isNull(2));
        QVERIFY(!sql.next());
        QVERIFY(sql.exec(QStringLiteral("SELECT seq FROM sqlite_sequence WHERE name='events'")) && sql.next());
        QCOMPARE(sql.value(0).toInt(), 100);
        QVERIFY(sql.exec(QStringLiteral("DROP TRIGGER fault_recovery")));
    }
    QVERIFY(migration.initialize()->ok);
    const auto pending = migration.pending(QStringLiteral("example.a"));
    QCOMPARE(pending->events.size(), 2);
    QCOMPARE(pending->events.first().sequence, qint64(8));
    QCOMPARE(pending->events.last().sequence, qint64(101));
    const auto terminal = pending->events.last().data;
    QCOMPARE(terminal.value(QStringLiteral("event_seq")).toInt(), 5);
    QCOMPARE(terminal.value(QStringLiteral("reason")).toString(), QStringLiteral("interrupted"));
    QCOMPARE(terminal.value(QStringLiteral("audible_ms")).toInt(), 444);
    QVERIFY(terminal.value(QStringLiteral("recovered")).toBool());
    QVERIFY(!terminal.contains(QStringLiteral("connection")));
    {
        Connection inspect(path);
        QVERIFY(inspect.db.open());
        QSqlQuery sql(inspect.db);
        QVERIFY(sql.exec(QStringLiteral("PRAGMA user_version")) && sql.next());
        QCOMPARE(sql.value(0).toInt(), ExtensionOutbox::currentSchemaVersion);
        QCOMPARE(ExtensionOutbox::currentSchemaVersion, 5);
        QVERIFY(sql.exec(QStringLiteral("SELECT payload,acked_ms FROM events WHERE seq=4")) && sql.next());
        QCOMPARE(sql.value(0).toByteArray(), finished);
        QCOMPARE(sql.value(1).toInt(), 333);
        QVERIFY(sql.exec(QStringLiteral("SELECT payload,acked_ms FROM events WHERE seq=8")) && sql.next());
        QCOMPARE(sql.value(0).toByteArray(), progress);
        QVERIFY(sql.isNull(1));
        QVERIFY(sql.exec(QStringLiteral("SELECT payload,ended FROM sessions WHERE session='finished'")) && sql.next());
        QCOMPARE(sql.value(0).toByteArray(), finished);
        QVERIFY(sql.value(1).toBool());
        QVERIFY(sql.exec(QStringLiteral("SELECT payload,ended FROM sessions WHERE session='open'")) && sql.next());
        QCOMPARE(QJsonDocument::fromJson(sql.value(0).toByteArray()).object(), terminal);
        QVERIFY(sql.value(1).toBool());
        QVERIFY(sql.exec(QStringLiteral("SELECT count(*) FROM connections")) && sql.next());
        QCOMPARE(sql.value(0).toInt(), 0);
    }
    QVERIFY(migration.append(QStringLiteral("example.a"), sessionEvent(QStringLiteral("fresh"), 1))->ok);
    QCOMPARE(migration.pending(QStringLiteral("example.a"))->events.last().sequence, qint64(102));
    QVERIFY(migration.close());
    Box again(path);
    QVERIFY(again.initialize()->ok);
    const auto reopened = again.pending(QStringLiteral("example.a"));
    QCOMPARE(reopened->events.size(), 3);
    QCOMPARE(reopened->events.at(1).data, terminal);
}

// Schema 2 -> 3 migration preserves stored connections, unacknowledged events,
// and enriches schema 3 columns (connection/occurrence/lease/listen correlation).
void ExtensionOutboxTest::schemaTwoMigrationPreservesConnectionsAndEnrichesEvents()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("extensions.sqlite"));
    const auto priorPayload = QJsonDocument(QJsonObject{
        {QStringLiteral("session"), QStringLiteral("s2")},
        {QStringLiteral("event_seq"), 1},
        {QStringLiteral("kind"), QStringLiteral("started")},
        {QStringLiteral("connection"), QStringLiteral("conn-alpha")},
        {QStringLiteral("generation"), 2},
        {QStringLiteral("occurrence"), QStringLiteral("occurrence_01h00000000000000000000000")},
        {QStringLiteral("lease"), QStringLiteral("lease-42")},
        {QStringLiteral("item"), QStringLiteral("item-1")},
        {QStringLiteral("at_ms"), 1000},
        {QStringLiteral("audible_ms"), 0},
    }).toJson(QJsonDocument::Compact);
    {
        Connection v2(path);
        QVERIFY(v2.db.open());
        QSqlQuery sql(v2.db);
        QVERIFY(sql.exec(QStringLiteral("CREATE TABLE events (seq INTEGER PRIMARY KEY AUTOINCREMENT, extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, created_ms INTEGER NOT NULL, acked_ms INTEGER, UNIQUE(extension_id,session,event_seq))")));
        QVERIFY(sql.exec(QStringLiteral("CREATE INDEX events_pending ON events(extension_id,acked_ms,seq)")));
        QVERIFY(sql.exec(QStringLiteral("CREATE TABLE sessions (extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, ended INTEGER NOT NULL, PRIMARY KEY(extension_id,session))")));
        QVERIFY(sql.exec(QStringLiteral("CREATE TABLE connections (id TEXT PRIMARY KEY NOT NULL, extension_id TEXT NOT NULL, fingerprint BLOB NOT NULL, account_hash BLOB NOT NULL, generation INTEGER NOT NULL, retired INTEGER NOT NULL DEFAULT 0, pending INTEGER, unknown INTEGER, wake_ms INTEGER)")));
        QVERIFY(sql.exec(QStringLiteral("CREATE UNIQUE INDEX connections_current ON connections(extension_id) WHERE retired=0")));
        QVERIFY(sql.exec(QStringLiteral("PRAGMA user_version=2")));
        sql.prepare(QStringLiteral("INSERT INTO events(seq,extension_id,session,event_seq,payload,created_ms,acked_ms) VALUES(12,'example.a','s2',1,?,1000,NULL)"));
        sql.addBindValue(priorPayload);
        QVERIFY(sql.exec());
        sql.prepare(QStringLiteral("INSERT INTO sessions(extension_id,session,event_seq,payload,ended) VALUES('example.a','s2',1,?,1)"));
        sql.addBindValue(priorPayload);
        QVERIFY(sql.exec());
        sql.prepare(QStringLiteral("INSERT INTO connections(id,extension_id,fingerprint,account_hash,generation,retired,pending,unknown,wake_ms) VALUES('conn-alpha','example.a',?,?,2,0,1,0,NULL)"));
        sql.addBindValue(QByteArray("fp"));
        sql.addBindValue(QByteArray("acct"));
        QVERIFY(sql.exec());
    }

    Box migrated(path);
    QVERIFY(migrated.initialize()->ok);
    const auto pending = migrated.pending(QStringLiteral("example.a"));
    QVERIFY(pending->error.isEmpty());
    QCOMPARE(pending->events.size(), 1);
    QCOMPARE(pending->events.first().sequence, qint64(12));
    QCOMPARE(pending->events.first().connectionId, QStringLiteral("conn-alpha"));
    QCOMPARE(pending->events.first().connectionGeneration, qint64(2));
    QCOMPARE(pending->events.first().occurrenceId, QStringLiteral("occurrence_01h00000000000000000000000"));
    QCOMPARE(pending->events.first().leaseId, QStringLiteral("lease-42"));

    // Connection-scoped pending query delivers only matching connection events.
    auto scoped = std::make_shared<Pending>();
    migrated.outbox->pendingForConnection(QStringLiteral("example.a"), QStringLiteral("conn-beta"), false, 0, 32,
        [scoped](QVector<ExtensionOutboxEvent> events, QString error) {
            scoped->events = std::move(events); scoped->error = std::move(error); scoped->done = true;
        });
    awaitCallback([&] { return scoped->done; });
    QVERIFY(scoped->error.isEmpty());
    QVERIFY(scoped->events.isEmpty());

    auto matching = std::make_shared<Pending>();
    migrated.outbox->pendingForConnection(QStringLiteral("example.a"), QStringLiteral("conn-alpha"), false, 0, 32,
        [matching](QVector<ExtensionOutboxEvent> events, QString error) {
            matching->events = std::move(events); matching->error = std::move(error); matching->done = true;
        });
    awaitCallback([&] { return matching->done; });
    QVERIFY(matching->error.isEmpty());
    QCOMPARE(matching->events.size(), 1);
    QCOMPARE(matching->events.first().sequence, qint64(12));

    QVERIFY(migrated.close());
    Connection inspect(path);
    QVERIFY(inspect.db.open());
    QSqlQuery sql(inspect.db);
    QVERIFY(sql.exec(QStringLiteral("PRAGMA user_version")) && sql.next());
    QCOMPARE(sql.value(0).toInt(), ExtensionOutbox::currentSchemaVersion);
    QVERIFY(sql.exec(QStringLiteral("SELECT count(*) FROM connections WHERE id='conn-alpha'")) && sql.next());
    QCOMPARE(sql.value(0).toInt(), 1);
}

// Negative control: a faulty migration that drops an unacknowledged row MUST
// fail verification and roll back completely, leaving the prior schema-1 store
// untouched and every unacknowledged row intact.
void ExtensionOutboxTest::faultyMigrationDroppingUnackedRowsFailsAndRollsBack()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("extensions.sqlite"));
    const auto unacked = QJsonDocument(sessionEvent(QStringLiteral("keep-me"), 1, QStringLiteral("ended"))).toJson(QJsonDocument::Compact);
    {
        Connection v1(path);
        QVERIFY(v1.db.open());
        QSqlQuery sql(v1.db);
        QVERIFY(sql.exec(QStringLiteral("CREATE TABLE events (seq INTEGER PRIMARY KEY AUTOINCREMENT, extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, created_ms INTEGER NOT NULL, acked_ms INTEGER, UNIQUE(extension_id,session,event_seq))")));
        QVERIFY(sql.exec(QStringLiteral("CREATE INDEX events_pending ON events(extension_id,acked_ms,seq)")));
        QVERIFY(sql.exec(QStringLiteral("CREATE TABLE sessions (extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, ended INTEGER NOT NULL, PRIMARY KEY(extension_id,session))")));
        QVERIFY(sql.exec(QStringLiteral("PRAGMA user_version=1")));
        sql.prepare(QStringLiteral("INSERT INTO events(seq,extension_id,session,event_seq,payload,created_ms,acked_ms) VALUES(7,'example.a','keep-me',1,?,100,NULL)"));
        sql.addBindValue(unacked);
        QVERIFY(sql.exec());
        sql.prepare(QStringLiteral("INSERT INTO sessions(extension_id,session,event_seq,payload,ended) VALUES('example.a','keep-me',1,?,1)"));
        sql.addBindValue(unacked);
        QVERIFY(sql.exec());
    }

    for (const auto &fault : {QStringLiteral("DELETE FROM events WHERE seq=7"),
                              QStringLiteral("UPDATE events SET discarded_ms=1 WHERE seq=7"),
                              QStringLiteral("UPDATE events SET hidden_ms=1 WHERE seq=7")}) {
        Box faulty(path);
        faulty.outbox->setMigrationTestHook([fault](QSqlDatabase &db) {
            QSqlQuery drop(db);
            return drop.exec(fault);
        });
        const auto init = faulty.initialize();
        QVERIFY(init->done && !init->ok);
        QVERIFY(init->error.contains(QStringLiteral("unacknowledged"), Qt::CaseInsensitive));
        QVERIFY(faulty.close());
    }

    // Verify rollback left schema 1 and row 7 completely intact.
    {
        Connection inspect(path);
        QVERIFY(inspect.db.open());
        QSqlQuery sql(inspect.db);
        QVERIFY(sql.exec(QStringLiteral("PRAGMA user_version")) && sql.next());
        QCOMPARE(sql.value(0).toInt(), 1);
        QVERIFY(sql.exec(QStringLiteral("SELECT seq,payload,acked_ms FROM events")) && sql.next());
        QCOMPARE(sql.value(0).toInt(), 7);
        QCOMPARE(sql.value(1).toByteArray(), unacked);
        QVERIFY(sql.isNull(2));
        QVERIFY(!sql.next());
    }

    // A healthy migration subsequently succeeds and preserves row 7.
    Box healthy(path);
    QVERIFY(healthy.initialize()->ok);
    const auto pending = healthy.pending(QStringLiteral("example.a"));
    QCOMPARE(pending->events.size(), 1);
    QCOMPARE(pending->events.first().sequence, qint64(7));
}

// Listen-to-outbox-session correlation is durable, idempotent for the same
// listen ID, and rejects a conflicting listen ID for the same playback session.
void ExtensionOutboxTest::sessionListenCorrelationIsIdempotentAndRejectsConflict()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("extensions.sqlite"));
    Box box(path);
    QVERIFY(box.initialize()->ok);

    const auto correlate = [&](const QString &listenId, const QString &connection = QStringLiteral("conn-1")) {
        auto done = std::make_shared<Completion>();
        box.outbox->correlateListen({QStringLiteral("example.a"), QStringLiteral("sess-1"), listenId,
            QStringLiteral("recording_01h00000000000000000000000"),
            QStringLiteral("occurrence_01h00000000000000000000000"),
            connection, 5000},
            [done](bool ok, QString err) { done->ok = ok; done->error = std::move(err); done->done = true; });
        awaitCallback([&] { return done->done; });
        return done;
    };
    QVERIFY(correlate(QStringLiteral("listen_01h00000000000000000000001"))->ok);
    // Exact replay is idempotent (prevents double-counting).
    QVERIFY(correlate(QStringLiteral("listen_01h00000000000000000000001"))->ok);
    // Conflicting listen ID for the same session is refused.
    const auto conflict = correlate(QStringLiteral("listen_01h00000000000000000000002"));
    QVERIFY(!conflict->ok);
    QCOMPARE(conflict->error, QStringLiteral("listen_correlation_conflict"));
    const auto wrongAccount = correlate(QStringLiteral("listen_01h00000000000000000000001"), QStringLiteral("conn-2"));
    QVERIFY(!wrongAccount->ok);
    QCOMPARE(wrongAccount->error, QStringLiteral("listen_correlation_conflict"));
    QVERIFY(box.close());

    Box reopened(path);
    QVERIFY(reopened.initialize()->ok);
    struct Lookup { bool done = false; std::optional<ExtensionSessionListen> value; QString error; };
    auto lookup = std::make_shared<Lookup>();
    reopened.outbox->listenForSession(QStringLiteral("example.a"), QStringLiteral("sess-1"),
        [lookup](std::optional<ExtensionSessionListen> value, QString err) {
            lookup->value = std::move(value); lookup->error = std::move(err); lookup->done = true;
        });
    awaitCallback([&] { return lookup->done; });
    QVERIFY(lookup->error.isEmpty());
    QVERIFY(lookup->value.has_value());
    QCOMPARE(lookup->value->listenId, QStringLiteral("listen_01h00000000000000000000001"));
    QCOMPARE(lookup->value->connectionId, QStringLiteral("conn-1"));
}

void ExtensionOutboxTest::migrateFingerprintPreservesConnectionIdAndBumpsGeneration()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("extensions.sqlite"));
    Box box(path);
    QVERIFY(box.initialize()->ok);

    struct ConnRes { bool done = false; QVector<ExtensionStoredConnection> rows; QString code; };
    auto runConn = [&](ExtensionConnectionOperation op) {
        auto res = std::make_shared<ConnRes>();
        box.outbox->connections(std::move(op), [res](QVector<ExtensionStoredConnection> rows, QString code) {
            res->rows = std::move(rows); res->code = std::move(code); res->done = true;
        });
        awaitCallback([&] { return res->done; });
        return res;
    };

    ExtensionConnectionOperation openOp;
    openOp.kind = ExtensionConnectionOperation::Kind::Open;
    openOp.extension = QStringLiteral("org.muzaiten.ytm");
    openOp.fingerprint = QByteArray("old-fp-hash");
    openOp.accountHash = QByteArray("acct-hash");
    const auto opened = runConn(openOp);
    QVERIFY(opened->code.isEmpty());
    QCOMPARE(opened->rows.size(), 1);
    const auto origRef = opened->rows.first().status.ref;
    QCOMPARE(origRef.generation, 1);

    ExtensionConnectionOperation migrateOp;
    migrateOp.kind = ExtensionConnectionOperation::Kind::MigrateFingerprint;
    migrateOp.extension = openOp.extension;
    migrateOp.fingerprint = QByteArray("old-fp-hash");
    migrateOp.newFingerprint = QByteArray("new-fp-hash");
    migrateOp.ref = origRef;
    const auto migrated = runConn(migrateOp);
    QVERIFY(migrated->code.isEmpty());
    QCOMPARE(migrated->rows.size(), 1);
    QCOMPARE(migrated->rows.first().status.ref.id, origRef.id);
    QCOMPARE(migrated->rows.first().status.ref.generation, 2);
    QCOMPARE(migrated->rows.first().fingerprint, QByteArray("new-fp-hash"));
    QCOMPARE(migrated->rows.first().credentialFingerprint, openOp.fingerprint);
    QCOMPARE(runConn(openOp)->code, QStringLiteral("stale_connection"));
    openOp.fingerprint = migrateOp.newFingerprint;
    openOp.accountHash = QByteArray("different-account");
    QCOMPARE(runConn(openOp)->code, QStringLiteral("stale_connection"));
    QVERIFY(!migrated->rows.first().status.retired);

    // Replaying with stale generation/old fingerprint is cleanly rejected.
    const auto stale = runConn(migrateOp);
    QCOMPARE(stale->code, QStringLiteral("stale_connection"));
}

// Refusal of a newer operational schema happens before switching a real
// database to WAL, changing bytes, or recovering sessions.
void ExtensionOutboxTest::newerStoreIsRefusedWithoutChangingItsJournalMode()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("extensions.sqlite"));
    {
        Connection newer(path);
        QVERIFY(newer.db.open());
        QSqlQuery sql(newer.db);
        QVERIFY(sql.exec(QStringLiteral("PRAGMA user_version=6")));
        QVERIFY(sql.exec(QStringLiteral("CREATE TABLE sentinel (value BLOB)")));
        QVERIFY(sql.exec(QStringLiteral("INSERT INTO sentinel VALUES (X'000102')")));
    }
    QFile file(path);
    QVERIFY(file.open(QIODevice::ReadOnly));
    const auto bytes = file.readAll();
    file.close();
    Box box(path);
    QVERIFY(!box.initialize()->ok);
    QVERIFY(box.close());
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), bytes);
    QVERIFY(!QFile::exists(path + QStringLiteral("-wal")));
    Connection inspect(path);
    QVERIFY(inspect.db.open());
    QSqlQuery sql(inspect.db);
    QVERIFY(sql.exec(QStringLiteral("PRAGMA journal_mode")) && sql.next());
    QCOMPARE(sql.value(0).toString(), QStringLiteral("delete"));
}

QTEST_GUILESS_MAIN(ExtensionOutboxTest)
#include "test_extension_outbox.moc"
