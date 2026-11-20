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
    std::shared_ptr<Completion> acknowledge(const QString &extension, qint64 sequence)
    {
        auto result = std::make_shared<Completion>();
        outbox->acknowledge(extension, sequence, [result](bool ok, QString error) {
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
    void newerStoreIsRefusedWithoutChangingItsJournalMode();
};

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
    QVERIFY(first.acknowledge(QStringLiteral("example.a"), beforeA->events.last().sequence)->ok);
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
    QSqlQuery lock(blocker.db);
    QVERIFY(lock.exec(QStringLiteral("BEGIN IMMEDIATE")));
    const auto failed = box.acknowledge(QStringLiteral("example.a"), before->events.first().sequence);
    QVERIFY(failed->done && !failed->ok);
    QVERIFY(!failed->error.isEmpty());
    QVERIFY(lock.exec(QStringLiteral("ROLLBACK")));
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

    const auto acknowledged = box.acknowledge(QStringLiteral("example.a"), 1);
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
        QCOMPARE(sql.value(0).toInt(), 2);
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
        QVERIFY(sql.exec(QStringLiteral("PRAGMA user_version=3")));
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
