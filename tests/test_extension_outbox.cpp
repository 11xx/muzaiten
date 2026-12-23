#include "TestJsonQt.h"
#include "core/MediaRef.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "TestSqlUtilQt.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionOutbox.h"
#include "native/SqliteDb.h"
#include "player/MediaResolver.h"
#include "player/PlaybackSessionEvent.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <chrono>
#include <memory>
#include <optional>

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
    explicit Box(const QString &path) : outbox(std::make_unique<ExtensionOutbox>(path.toStdString())) {}
    explicit Box(const std::string &path) : outbox(std::make_unique<ExtensionOutbox>(path)) {}
    ~Box() { close(); }
    std::unique_ptr<ExtensionOutbox> outbox;
    std::shared_ptr<Completion> initialize()
    {
        auto result = std::make_shared<Completion>();
        outbox->initialize([result](bool ok, std::string error) {
            result->ok = ok; result->error = QString::fromStdString(error); result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result;
    }
    std::shared_ptr<Completion> append(const QString &extension, const muzaiten::native::Json &event)
    {
        auto result = std::make_shared<Completion>();
        outbox->append(extension.toStdString(), event, [result](bool ok, std::string error) {
            result->ok = ok; result->error = QString::fromStdString(error); result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result;
    }
    std::shared_ptr<Completion> acknowledge(const QString &extension, QVector<qint64> delivered)
    {
        auto result = std::make_shared<Completion>();
        std::vector<std::int64_t> seqs(delivered.begin(), delivered.end());
        outbox->acknowledge(extension.toStdString(), std::move(seqs), [result](bool ok, std::string error) {
            result->ok = ok; result->error = QString::fromStdString(error); result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result;
    }
    std::shared_ptr<Pending> pending(const QString &extension, qint64 after = 0, int limit = 256)
    {
        auto result = std::make_shared<Pending>();
        outbox->pending(extension.toStdString(), after, limit, [result](std::vector<ExtensionOutboxEvent> events, std::string error) {
            result->events = QVector<ExtensionOutboxEvent>(events.begin(), events.end());
            result->error = QString::fromStdString(error); result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result;
    }
    std::shared_ptr<Backlogs> backlogs()
    {
        auto result = std::make_shared<Backlogs>();
        outbox->backlogs([result](std::vector<ExtensionBacklog> values, std::string error) {
            result->values = QVector<ExtensionBacklog>(values.begin(), values.end());
            result->error = QString::fromStdString(error); result->done = true;
        });
        awaitCallback([&] { return result->done; });
        return result;
    }
    bool manage(const ExtensionReportGroup &group, ExtensionReportAction action,
                ExtensionConnectionRef current = {}, qsizetype connections = 0)
    {
        auto result = std::make_shared<Completion>();
        outbox->manageReports(group, current, connections, action, [result](bool ok, std::string error) {
            result->ok = ok; result->error = QString::fromStdString(error); result->done = true;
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
muzaiten::native::Json sessionEvent(const QString &session, int sequence, const QString &kind = QStringLiteral("ended"))
{
    return muzaiten::native::Json{
        {"session", muzaiten::jsonqt::jstr(session)},
        {"event_seq", sequence},
        {"kind", muzaiten::jsonqt::jstr(kind)},
        {"item", "fixture"},
        {"at_ms", static_cast<int64_t>(QDateTime::currentMSecsSinceEpoch())},
        {"audible_ms", 12345},
        {"accounting_method", "estimated-rendered-progress"},
        {"report_context", muzaiten::native::Json{{"stream_id", "durable-correlation"}}},
    };
}
struct Connection {
    QString path;
    muzaiten::native::SqliteDb db;
    Connection() = default;
    explicit Connection(const QString &dbPath) : path(dbPath) {}
    explicit Connection(const std::string &dbPath) : path(QString::fromStdString(dbPath)) {}
    bool open(bool readOnly = false, int busyTimeoutMs = 100)
    {
        muzaiten::native::SqliteOpenOptions opts;
        opts.readOnly = readOnly;
        opts.createIfMissing = !readOnly;
        opts.walMode = false;
        opts.busyTimeoutMs = busyTimeoutMs;
        auto opened = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path), opts);
        if (!opened) return false;
        db = std::move(*opened);
        return true;
    }
    bool exec(const char *sql) { return db.exec(sql).has_value(); }
    bool exec(std::string_view sql) { return db.exec(sql).has_value(); }
    bool exec(const QString &sql) { return db.exec(SqlUtil::toUtf8(sql)).has_value(); }
};
QString fixturePath()
{
    const QString override = qEnvironmentVariable("MUZAITEN_EXTENSION_FIXTURE");
    return override.isEmpty()
        ? QFileInfo(QDir(QCoreApplication::applicationDirPath())
                        .filePath(QStringLiteral("../../tests/fixtures/extension_fixture.py"))).canonicalFilePath()
        : override;
}
class HostFixture {
public:
    QTemporaryDir directory;
    ExtensionHost::Paths paths;
    ExtensionHost::Timing timing;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<ExtensionHost> host;
    HostFixture()
    {
        timing.maintenanceMs = 25;
        paths.manifestDirs = {directory.filePath(QStringLiteral("manifests")).toStdString()};
        paths.dataRoot = directory.filePath(QStringLiteral("data")).toStdString();
        paths.stateRoot = directory.filePath(QStringLiteral("state")).toStdString();
        paths.cacheRoot = directory.filePath(QStringLiteral("cache")).toStdString();
        paths.outboxPath = directory.filePath(QStringLiteral("extensions.sqlite")).toStdString();
        QDir().mkpath(QString::fromStdString(paths.manifestDirs.front()));
        QDir().mkpath(directory.filePath(QStringLiteral("bin")));
    }
    ~HostFixture()
    {
        close();
        if (settings && settings->mirror()) {
            auto mirror = settings->mirror();
            auto flushed = std::make_shared<std::optional<bool>>();
            mirror->flush({}, [flushed](bool ok) { *flushed = ok; });
            const bool flushedOk = QTest::qWaitFor([flushed] { return flushed->has_value(); }, 5000);
            Q_UNUSED(flushedOk);
            auto stopped = std::make_shared<bool>(false);
            auto stopConn = mirror->stopped.connectScoped([stopped] { *stopped = true; });
            mirror->stop();
            const bool stoppedOk = QTest::qWaitFor([stopped] { return *stopped; }, 5000);
            Q_UNUSED(stoppedOk);
        }
        settings.reset();
    }
    QString executable(const QString &id) const
    {
        return directory.filePath(QStringLiteral("bin/") + id + QStringLiteral(".py"));
    }
    QString extensionState(const QString &id) const { return QDir(QString::fromStdString(paths.stateRoot)).filePath(id); }
    bool add(const QString &id)
    {
        const QString source = fixturePath();
        if (!QFileInfo(source).isExecutable()) return false;
        if (!QFile::copy(source, executable(id))) return false;
        if (!QFile::setPermissions(executable(id), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner))
            return false;
        const QJsonObject manifest{
            {QStringLiteral("manifest_version"), 1},
            {QStringLiteral("id"), id},
            {QStringLiteral("name"), QStringLiteral("Offline fixture")},
            {QStringLiteral("version"), QStringLiteral("1.0")},
            {QStringLiteral("executable"), executable(id)},
            {QStringLiteral("args"), QJsonArray{QStringLiteral("--id"), id}},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("requires_features"), QJsonArray{QStringLiteral("stream-transport")}},
            {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("actions"), QStringLiteral("media.resolve"),
                                                        QStringLiteral("playback.report")}},
            {QStringLiteral("actions"), QJsonArray{QJsonObject{
                {QStringLiteral("id"), QStringLiteral("fixture")},
                {QStringLiteral("label"), QStringLiteral("Fixture")},
                {QStringLiteral("placement"), QStringLiteral("extensions-menu")},
                {QStringLiteral("input"), QStringLiteral("none")}}}}};
        QFile file(QDir(QString::fromStdString(paths.manifestDirs.front())).filePath(id + QStringLiteral(".extension.json")));
        if (!file.open(QIODevice::WriteOnly)) return false;
        const auto bytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        return file.write(bytes) == bytes.size();
    }
    bool start()
    {
        if (!settings) settings = std::make_unique<SettingsStore>(directory.filePath(QStringLiteral("settings.sqlite")).toStdString());
        if (!settings->isOpen()) return false;
        host = std::make_unique<ExtensionHost>(paths, *settings, timing);
        return QTest::qWaitFor([this] { return host->isStorageHealthy(); }, 5000);
    }
    std::optional<bool> close(std::chrono::milliseconds budget = std::chrono::milliseconds(2000))
    {
        if (!host) return true;
        auto clean = std::make_shared<std::optional<bool>>();
        host->shutdown(budget, [clean](bool ok) { *clean = ok; });
        if (!QTest::qWaitFor([clean] { return clean->has_value(); }, 5000)) return std::nullopt;
        host.reset();
        return *clean;
    }
    QVector<QJsonObject> acceptedEvents(const QString &id) const
    {
        QVector<QJsonObject> out;
        const QString path = QDir(extensionState(id)).filePath(QStringLiteral("accepted.sqlite"));
        if (!QFileInfo::exists(path)) return out;
        Connection conn(path);
        if (!conn.open(/*readOnly=*/true, 100)) return out;
        auto query = conn.db.prepare("SELECT payload FROM accepted ORDER BY session, event_seq");
        if (!query) return out;
        while (true) {
            auto row = query->step();
            if (!row || !*row) break;
            out.append(QJsonDocument::fromJson(SqlUtil::columnBytesQt(*query, 0)).object());
        }
        return out;
    }
    QVector<qint64> receiptSequences(const QString &id) const
    {
        QVector<qint64> out;
        const QString path = QDir(extensionState(id)).filePath(QStringLiteral("accepted.sqlite"));
        if (!QFileInfo::exists(path)) return out;
        Connection conn(path);
        if (!conn.open(/*readOnly=*/true, 100)) return out;
        auto query = conn.db.prepare("SELECT seq FROM receipts ORDER BY rowid");
        if (!query) return out;
        while (true) {
            auto row = query->step();
            if (!row || !*row) break;
            out.append(query->columnInt64(0));
        }
        return out;
    }
    QVector<QPair<qint64, QJsonObject>> outboxEvents(const QString &id) const
    {
        QVector<QPair<qint64, QJsonObject>> out;
        Connection conn(paths.outboxPath);
        if (!conn.open(/*readOnly=*/true, 100)) return out;
        auto query = conn.db.prepare("SELECT seq, payload FROM events WHERE extension_id=? ORDER BY seq");
        if (!query) return out;
        SqlUtil::bindText(*query, 1, id);
        while (true) {
            auto row = query->step();
            if (!row || !*row) break;
            out.append({query->columnInt64(0), QJsonDocument::fromJson(SqlUtil::columnBytesQt(*query, 1)).object()});
        }
        return out;
    }
    bool execOutbox(const QString &sql) const
    {
        Connection conn(paths.outboxPath);
        if (!conn.open(/*readOnly=*/false, 2000)) return false;
        return conn.exec(sql);
    }
};
PlaybackSessionEvent makePlaybackEvent(const QString &extensionId, const QString &sessionId, quint32 seq,
                                       PlaybackSessionEvent::Kind kind, qint64 atMs,
                                       qint64 positionMs, qint64 audibleMs,
                                       PlaybackSessionEvent::EndReason reason = PlaybackSessionEvent::EndReason::None)
{
    PlaybackSessionEvent event;
    event.sessionId = sessionId.toStdString();
    event.eventSeq = seq;
    event.kind = kind;
    event.trackPath = MediaRef{extensionId.toStdString(), "fixture"}.toUri();
    event.atMs = atMs;
    event.positionMs = positionMs;
    event.audibleMs = audibleMs;
    event.endReason = reason;
    event.reportContext = muzaiten::native::Json{{"stream_id", "retry-correlation"}};
    return event;
}
}

class ExtensionOutboxTest final : public QObject {
    Q_OBJECT
private slots:
    void cumulativeAckIsScopedAndDurable();
    void duplicateKeysCannotDuplicateOrRewriteFacts();
    void recoveryEndsOpenSessionOnceWithCheckpointedProgress();
    void recoveryStripsStartedAndSeekedOnlyFields();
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
    void failedNonStartAppendsAreRetriedInOrderAndRecover();
    void unrecoveredEndedAppendKeepsSessionOpenForRestartRecovery();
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
    bound["connection"] = "retired";
    QVERIFY(box.append(id, bound)->ok);
    const auto snapshot = box.backlogs()->values;
    QCOMPARE(snapshot.size(), 2);
    QCOMPARE(snapshot[0].groups.size(), 2);
    const auto group = snapshot[0].groups[0];
    QVERIFY(group.connection.empty());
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
    second["at_ms"] = static_cast<int64_t>(hidden.oldestMs + 1000);
    QVERIFY(reopened.append(id, second)->ok);
    QVERIFY(!reopened.manage(hidden, ExtensionReportAction::Discard));
    const auto fresh = reopened.backlogs()->values[0].groups[0];
    QCOMPARE(fresh.visible, 1);
    QCOMPARE(fresh.oldestVisibleMs, hidden.oldestMs + 1000);
    QCOMPARE(fresh.oldestMs, hidden.oldestMs);
    QCOMPARE(fresh.count, 2);
    {
        Connection inspect(path);
        QVERIFY(inspect.open());
        QVERIFY(inspect.exec("INSERT INTO session_listens(extension_id,session,listen_id,created_ms) VALUES('example.a','first','listen',1)"));
        QVERIFY(inspect.exec("CREATE TRIGGER refuse_discard BEFORE UPDATE OF discarded_ms ON events WHEN OLD.session='second' "
                             "BEGIN SELECT RAISE(ABORT,'test'); END"));
        QVERIFY(!reopened.manage(fresh, ExtensionReportAction::Discard));
        QCOMPARE(reopened.pending(id)->events.size(), 3);
        QVERIFY(inspect.exec("DROP TRIGGER refuse_discard"));
        QVERIFY(reopened.manage(fresh, ExtensionReportAction::Discard));
        QVERIFY(reopened.append(id, first)->ok);
        QVERIFY(reopened.acknowledge(id, {group.lastSequence})->ok);
        {
            auto sql = inspect.db.prepare("SELECT COUNT(*),COUNT(acked_ms) FROM events WHERE discarded_ms IS NOT NULL");
            QVERIFY(sql.has_value());
            auto r = sql->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(sql->columnInt(0), 2);
            QCOMPARE(sql->columnInt(1), 0);
        }
        {
            auto sql = inspect.db.prepare("SELECT listen_id FROM session_listens");
            QVERIFY(sql.has_value());
            auto r = sql->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(SqlUtil::columnString(*sql, 0), QStringLiteral("listen"));
        }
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
    conflicting["audible_ms"] = 99999;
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
    QCOMPARE(muzaiten::jsonqt::int64Field(terminal, "event_seq"), qint64(3));
    QCOMPARE(muzaiten::jsonqt::qstr(terminal, "kind"), QStringLiteral("ended"));
    QCOMPARE(muzaiten::jsonqt::qstr(terminal, "reason"), QStringLiteral("interrupted"));
    QVERIFY(muzaiten::jsonqt::boolField(terminal, "recovered"));
    QCOMPARE(muzaiten::jsonqt::fieldValue(terminal, "audible_ms"), muzaiten::jsonqt::fieldValue(progress, "audible_ms"));
    QCOMPARE(muzaiten::jsonqt::fieldValue(terminal, "report_context"), muzaiten::jsonqt::fieldValue(progress, "report_context"));
    QVERIFY(recovered.close());
    Box again(path);
    QVERIFY(again.initialize()->ok);
    const auto stable = again.pending(QStringLiteral("example.a"));
    QCOMPARE(stable->events.size(), 3);
    QCOMPARE(stable->events.last().sequence, after->events.last().sequence);
    QCOMPARE(stable->events.last().data, terminal);
}

void ExtensionOutboxTest::recoveryStripsStartedAndSeekedOnlyFields()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const QString path = directory.filePath(QStringLiteral("extensions.sqlite"));
    const QString extId = QStringLiteral("example.recovery");
    const qint64 baseMs = QDateTime::currentMSecsSinceEpoch();

    {
        Box first(path);
        QVERIFY(first.initialize()->ok);

        PlaybackSessionEvent started = makePlaybackEvent(
            extId, QStringLiteral("after-started"), 1, PlaybackSessionEvent::Kind::Started,
            baseMs, 0, 0);
        started.userInitiated = true;
        started.gaplessFrom = "prev-session-1";
        started.prospectiveStart = true;
        started.error = "transient-error";
        started.listenId = "listen-started";
        const muzaiten::native::Json startedJson = started.toJson();
        QVERIFY(startedJson.contains("user_initiated"));
        QVERIFY(startedJson.contains("gapless_from"));
        QVERIFY(startedJson.contains("prospective"));
        QVERIFY(startedJson.contains("error"));
        QVERIFY(first.append(extId, startedJson)->ok);

        PlaybackSessionEvent seekStart = makePlaybackEvent(
            extId, QStringLiteral("after-seeked"), 1, PlaybackSessionEvent::Kind::Started,
            baseMs + 100, 0, 0);
        seekStart.userInitiated = true;
        QVERIFY(first.append(extId, seekStart.toJson())->ok);

        PlaybackSessionEvent seeked = makePlaybackEvent(
            extId, QStringLiteral("after-seeked"), 2, PlaybackSessionEvent::Kind::Seeked,
            baseMs + 200, 45000, 3200);
        seeked.seekFromMs = 3200;
        seeked.listenId = "listen-seeked";
        const muzaiten::native::Json seekedJson = seeked.toJson();
        QVERIFY(seekedJson.contains("from_ms"));
        QVERIFY(first.append(extId, seekedJson)->ok);
        QVERIFY(first.close());
    }

    Box recovered(path);
    QVERIFY(recovered.initialize()->ok);
    const auto after = recovered.pending(extId);
    QVERIFY(after->done && after->error.isEmpty());

    muzaiten::native::Json endedAfterStarted = muzaiten::native::Json::object();
    muzaiten::native::Json endedAfterSeeked = muzaiten::native::Json::object();
    for (const auto &ev : after->events) {
        if (muzaiten::jsonqt::qstr(ev.data, "kind") != QStringLiteral("ended")) continue;
        const QString sess = muzaiten::jsonqt::qstr(ev.data, "session");
        if (sess == QStringLiteral("after-started")) endedAfterStarted = ev.data;
        if (sess == QStringLiteral("after-seeked")) endedAfterSeeked = ev.data;
    }

    QVERIFY(!endedAfterStarted.empty());
    QCOMPARE(muzaiten::jsonqt::int64Field(endedAfterStarted, "event_seq"), qint64(2));
    QCOMPARE(muzaiten::jsonqt::qstr(endedAfterStarted, "reason"), QStringLiteral("interrupted"));
    QVERIFY(muzaiten::jsonqt::boolField(endedAfterStarted, "recovered"));
    QCOMPARE(muzaiten::jsonqt::qstr(endedAfterStarted, "listen_id"), QStringLiteral("listen-started"));
    QVERIFY(!endedAfterStarted.contains("user_initiated"));
    QVERIFY(!endedAfterStarted.contains("gapless_from"));
    QVERIFY(!endedAfterStarted.contains("prospective"));
    QVERIFY(!endedAfterStarted.contains("error"));
    QVERIFY(!endedAfterStarted.contains("from_ms"));

    QVERIFY(!endedAfterSeeked.empty());
    QCOMPARE(muzaiten::jsonqt::int64Field(endedAfterSeeked, "event_seq"), qint64(3));
    QCOMPARE(muzaiten::jsonqt::qstr(endedAfterSeeked, "reason"), QStringLiteral("interrupted"));
    QVERIFY(muzaiten::jsonqt::boolField(endedAfterSeeked, "recovered"));
    QCOMPARE(muzaiten::jsonqt::int64Field(endedAfterSeeked, "position_ms"), qint64(45000));
    QCOMPARE(muzaiten::jsonqt::int64Field(endedAfterSeeked, "audible_ms"), qint64(3200));
    QCOMPARE(muzaiten::jsonqt::qstr(endedAfterSeeked, "listen_id"), QStringLiteral("listen-seeked"));
    QVERIFY(!endedAfterSeeked.contains("from_ms"));
    QVERIFY(!endedAfterSeeked.contains("user_initiated"));
    QVERIFY(!endedAfterSeeked.contains("gapless_from"));
    QVERIFY(!endedAfterSeeked.contains("prospective"));
    QVERIFY(!endedAfterSeeked.contains("error"));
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
        first.outbox->append("example.a", sessionEvent(QStringLiteral("long-session"), i, kind),
                             [batch](bool ok, std::string) { ++batch->done; batch->ok = batch->ok && ok; });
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
    Connection blocker(path);
    QVERIFY(blocker.open());
    QVERIFY(blocker.exec(
        "CREATE TRIGGER fail_ack BEFORE UPDATE ON events BEGIN SELECT RAISE(ABORT, 'ack write failed'); END"));
    const auto failed = box.acknowledge(QStringLiteral("example.a"), {before->events.first().sequence});
    QVERIFY(failed->done && !failed->ok);
    QVERIFY(!failed->error.isEmpty());
    QVERIFY(blocker.exec("DROP TRIGGER fail_ack"));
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
    box.outbox->initialize([initialized](bool ok, std::string error) {
        initialized->ok = ok; initialized->error = QString::fromStdString(error); initialized->done = true;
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
        QVERIFY(legacy.open());
        QVERIFY(legacy.exec("PRAGMA user_version=1"));
        QVERIFY(legacy.exec("CREATE TABLE events (seq INTEGER PRIMARY KEY AUTOINCREMENT, extension_id TEXT NOT NULL, session TEXT NOT NULL,event_seq INTEGER NOT NULL,payload BLOB NOT NULL,created_ms INTEGER NOT NULL,acked_ms INTEGER,UNIQUE(extension_id,session,event_seq))"));
        QVERIFY(legacy.exec("CREATE INDEX events_pending ON events(extension_id,acked_ms,seq)"));
        QVERIFY(legacy.exec("CREATE TABLE sessions (extension_id TEXT NOT NULL, session TEXT NOT NULL,event_seq INTEGER NOT NULL,payload BLOB NOT NULL,ended INTEGER NOT NULL,PRIMARY KEY(extension_id,session))"));
        auto sql = legacy.db.prepare("INSERT INTO events VALUES (?, 'example.a', ?, ?, ?, ?, ?)");
        QVERIFY(sql.has_value());
        for (const bool ended : {true, false}) {
            sql->resetAndClear();
            sql->bind(1, ended ? 4 : 8);
            SqlUtil::bindText(*sql, 2, ended ? QStringLiteral("finished") : QStringLiteral("open"));
            sql->bind(3, ended ? 1 : 4);
            SqlUtil::bindBlob(*sql, 4, ended ? finished : progress);
            sql->bind(5, ended ? 111 : 222);
            if (ended) sql->bind(6, 333);
            else sql->bindNull(6);
            QVERIFY(sql->exec().has_value());
        }
        sql->reset();
        QVERIFY(legacy.exec("INSERT INTO sessions SELECT extension_id,session,event_seq,payload,(acked_ms IS NOT NULL) FROM events"));
        QVERIFY(legacy.exec("UPDATE sqlite_sequence SET seq=100 WHERE name='events'"));
        QVERIFY(legacy.exec("CREATE TRIGGER fault_recovery BEFORE INSERT ON events BEGIN SELECT RAISE(ABORT,'synthetic fault'); END"));
    }

    Box migration(path);
    QVERIFY(!migration.initialize()->ok);
    {
        Connection inspect(path);
        QVERIFY(inspect.open());
        {
            auto sql = inspect.db.prepare("PRAGMA journal_mode");
            QVERIFY(sql.has_value());
            auto r = sql->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(SqlUtil::columnString(*sql, 0), QStringLiteral("delete"));
        }
        {
            auto sql = inspect.db.prepare("PRAGMA user_version");
            QVERIFY(sql.has_value());
            auto r = sql->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(sql->columnInt(0), 1);
        }
        {
            auto sql = inspect.db.prepare("SELECT count(*) FROM sqlite_master WHERE name LIKE 'connections%'");
            QVERIFY(sql.has_value());
            auto r = sql->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(sql->columnInt(0), 0);
        }
        {
            auto sql = inspect.db.prepare("SELECT seq,payload,acked_ms FROM events ORDER BY seq");
            QVERIFY(sql.has_value());
            auto r1 = sql->step();
            QVERIFY(r1.has_value() && *r1);
            QCOMPARE(sql->columnInt(0), 4);
            QCOMPARE(SqlUtil::columnBytesQt(*sql, 1), finished);
            QCOMPARE(sql->columnInt(2), 333);
            auto r2 = sql->step();
            QVERIFY(r2.has_value() && *r2);
            QCOMPARE(sql->columnInt(0), 8);
            QCOMPARE(SqlUtil::columnBytesQt(*sql, 1), progress);
            QVERIFY(sql->columnIsNull(2));
            auto r3 = sql->step();
            QVERIFY(r3.has_value() && !*r3);
        }
        {
            auto sql = inspect.db.prepare("SELECT seq FROM sqlite_sequence WHERE name='events'");
            QVERIFY(sql.has_value());
            auto r = sql->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(sql->columnInt(0), 100);
        }
        QVERIFY(inspect.exec("DROP TRIGGER fault_recovery"));
    }
    QVERIFY(migration.initialize()->ok);
    const auto pending = migration.pending(QStringLiteral("example.a"));
    QCOMPARE(pending->events.size(), 2);
    QCOMPARE(pending->events.first().sequence, qint64(8));
    QCOMPARE(pending->events.last().sequence, qint64(101));
    const auto terminal = pending->events.last().data;
    QCOMPARE(muzaiten::jsonqt::intField(terminal, "event_seq"), 5);
    QCOMPARE(muzaiten::jsonqt::qstr(terminal, "reason"), QStringLiteral("interrupted"));
    QCOMPARE(muzaiten::jsonqt::intField(terminal, "audible_ms"), 444);
    QVERIFY(muzaiten::jsonqt::boolField(terminal, "recovered"));
    QVERIFY(!terminal.contains("connection"));
    {
        Connection inspect(path);
        QVERIFY(inspect.open());
        {
            auto sql = inspect.db.prepare("PRAGMA user_version");
            QVERIFY(sql.has_value());
            auto r = sql->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(sql->columnInt(0), ExtensionOutbox::currentSchemaVersion);
            QCOMPARE(ExtensionOutbox::currentSchemaVersion, 5);
        }
        {
            auto sql = inspect.db.prepare("SELECT payload,acked_ms FROM events WHERE seq=4");
            QVERIFY(sql.has_value());
            auto r = sql->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(SqlUtil::columnBytesQt(*sql, 0), finished);
            QCOMPARE(sql->columnInt(1), 333);
        }
        {
            auto sql = inspect.db.prepare("SELECT payload,acked_ms FROM events WHERE seq=8");
            QVERIFY(sql.has_value());
            auto r = sql->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(SqlUtil::columnBytesQt(*sql, 0), progress);
            QVERIFY(sql->columnIsNull(1));
        }
        {
            auto sql = inspect.db.prepare("SELECT payload,ended FROM sessions WHERE session='finished'");
            QVERIFY(sql.has_value());
            auto r = sql->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(SqlUtil::columnBytesQt(*sql, 0), finished);
            QVERIFY(sql->columnInt(1) != 0);
        }
        {
            auto sql = inspect.db.prepare("SELECT payload,ended FROM sessions WHERE session='open'");
            QVERIFY(sql.has_value());
            auto r = sql->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(muzaiten::jsonqt::parseJsonObject(SqlUtil::columnBytesQt(*sql, 0)).value_or(muzaiten::native::Json::object()), terminal);
            QVERIFY(sql->columnInt(1) != 0);
        }
        {
            auto sql = inspect.db.prepare("SELECT count(*) FROM connections");
            QVERIFY(sql.has_value());
            auto r = sql->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(sql->columnInt(0), 0);
        }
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
        QVERIFY(v2.open());
        QVERIFY(v2.exec("CREATE TABLE events (seq INTEGER PRIMARY KEY AUTOINCREMENT, extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, created_ms INTEGER NOT NULL, acked_ms INTEGER, UNIQUE(extension_id,session,event_seq))"));
        QVERIFY(v2.exec("CREATE INDEX events_pending ON events(extension_id,acked_ms,seq)"));
        QVERIFY(v2.exec("CREATE TABLE sessions (extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, ended INTEGER NOT NULL, PRIMARY KEY(extension_id,session))"));
        QVERIFY(v2.exec("CREATE TABLE connections (id TEXT PRIMARY KEY NOT NULL, extension_id TEXT NOT NULL, fingerprint BLOB NOT NULL, account_hash BLOB NOT NULL, generation INTEGER NOT NULL, retired INTEGER NOT NULL DEFAULT 0, pending INTEGER, unknown INTEGER, wake_ms INTEGER)"));
        QVERIFY(v2.exec("CREATE UNIQUE INDEX connections_current ON connections(extension_id) WHERE retired=0"));
        QVERIFY(v2.exec("PRAGMA user_version=2"));
        {
            auto sql = v2.db.prepare("INSERT INTO events(seq,extension_id,session,event_seq,payload,created_ms,acked_ms) VALUES(12,'example.a','s2',1,?,1000,NULL)");
            QVERIFY(sql.has_value());
            SqlUtil::bindBlob(*sql, 1, priorPayload);
            QVERIFY(sql->exec().has_value());
        }
        {
            auto sql = v2.db.prepare("INSERT INTO sessions(extension_id,session,event_seq,payload,ended) VALUES('example.a','s2',1,?,1)");
            QVERIFY(sql.has_value());
            SqlUtil::bindBlob(*sql, 1, priorPayload);
            QVERIFY(sql->exec().has_value());
        }
        {
            auto sql = v2.db.prepare("INSERT INTO connections(id,extension_id,fingerprint,account_hash,generation,retired,pending,unknown,wake_ms) VALUES('conn-alpha','example.a',?,?,2,0,1,0,NULL)");
            QVERIFY(sql.has_value());
            SqlUtil::bindBlob(*sql, 1, QByteArray("fp"));
            SqlUtil::bindBlob(*sql, 2, QByteArray("acct"));
            QVERIFY(sql->exec().has_value());
        }
    }

    Box migrated(path);
    QVERIFY(migrated.initialize()->ok);
    const auto pending = migrated.pending(QStringLiteral("example.a"));
    QVERIFY(pending->error.isEmpty());
    QCOMPARE(pending->events.size(), 1);
    QCOMPARE(pending->events.first().sequence, qint64(12));
    QCOMPARE(pending->events.first().connectionId, std::string("conn-alpha"));
    QCOMPARE(pending->events.first().connectionGeneration, qint64(2));
    QCOMPARE(pending->events.first().occurrenceId, std::string("occurrence_01h00000000000000000000000"));
    QCOMPARE(pending->events.first().leaseId, std::string("lease-42"));

    // Connection-scoped pending query delivers only matching connection events.
    auto scoped = std::make_shared<Pending>();
    migrated.outbox->pendingForConnection("example.a", "conn-beta", false, 0, 32,
        [scoped](std::vector<ExtensionOutboxEvent> events, std::string error) {
            scoped->events = QVector<ExtensionOutboxEvent>(events.begin(), events.end());
            scoped->error = QString::fromStdString(error); scoped->done = true;
        });
    awaitCallback([&] { return scoped->done; });
    QVERIFY(scoped->error.isEmpty());
    QVERIFY(scoped->events.isEmpty());

    auto matching = std::make_shared<Pending>();
    migrated.outbox->pendingForConnection("example.a", "conn-alpha", false, 0, 32,
        [matching](std::vector<ExtensionOutboxEvent> events, std::string error) {
            matching->events = QVector<ExtensionOutboxEvent>(events.begin(), events.end());
            matching->error = QString::fromStdString(error); matching->done = true;
        });
    awaitCallback([&] { return matching->done; });
    QVERIFY(matching->error.isEmpty());
    QCOMPARE(matching->events.size(), 1);
    QCOMPARE(matching->events.first().sequence, qint64(12));

    QVERIFY(migrated.close());
    Connection inspect(path);
    QVERIFY(inspect.open());
    {
        auto sql = inspect.db.prepare("PRAGMA user_version");
        QVERIFY(sql.has_value());
        auto r = sql->step();
        QVERIFY(r.has_value() && *r);
        QCOMPARE(sql->columnInt(0), ExtensionOutbox::currentSchemaVersion);
    }
    {
        auto sql = inspect.db.prepare("SELECT count(*) FROM connections WHERE id='conn-alpha'");
        QVERIFY(sql.has_value());
        auto r = sql->step();
        QVERIFY(r.has_value() && *r);
        QCOMPARE(sql->columnInt(0), 1);
    }
}

// Negative control: a faulty migration that drops an unacknowledged row MUST
// fail verification and roll back completely, leaving the prior schema-1 store
// untouched and every unacknowledged row intact.
void ExtensionOutboxTest::faultyMigrationDroppingUnackedRowsFailsAndRollsBack()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("extensions.sqlite"));
    const auto unacked = muzaiten::jsonqt::toJsonBytes(sessionEvent(QStringLiteral("keep-me"), 1, QStringLiteral("ended")));
    {
        Connection v1(path);
        QVERIFY(v1.open());
        QVERIFY(v1.exec("CREATE TABLE events (seq INTEGER PRIMARY KEY AUTOINCREMENT, extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, created_ms INTEGER NOT NULL, acked_ms INTEGER, UNIQUE(extension_id,session,event_seq))"));
        QVERIFY(v1.exec("CREATE INDEX events_pending ON events(extension_id,acked_ms,seq)"));
        QVERIFY(v1.exec("CREATE TABLE sessions (extension_id TEXT NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, payload BLOB NOT NULL, ended INTEGER NOT NULL, PRIMARY KEY(extension_id,session))"));
        QVERIFY(v1.exec("PRAGMA user_version=1"));
        {
            auto sql = v1.db.prepare("INSERT INTO events(seq,extension_id,session,event_seq,payload,created_ms,acked_ms) VALUES(7,'example.a','keep-me',1,?,100,NULL)");
            QVERIFY(sql.has_value());
            SqlUtil::bindBlob(*sql, 1, unacked);
            QVERIFY(sql->exec().has_value());
        }
        {
            auto sql = v1.db.prepare("INSERT INTO sessions(extension_id,session,event_seq,payload,ended) VALUES('example.a','keep-me',1,?,1)");
            QVERIFY(sql.has_value());
            SqlUtil::bindBlob(*sql, 1, unacked);
            QVERIFY(sql->exec().has_value());
        }
    }

    for (const auto &fault : {QStringLiteral("DELETE FROM events WHERE seq=7"),
                              QStringLiteral("UPDATE events SET discarded_ms=1 WHERE seq=7"),
                              QStringLiteral("UPDATE events SET hidden_ms=1 WHERE seq=7")}) {
        Box faulty(path);
        faulty.outbox->setMigrationTestHook([fault](muzaiten::native::SqliteDb &db) {
            return db.exec(fault.toStdString()).has_value();
        });
        const auto init = faulty.initialize();
        QVERIFY(init->done && !init->ok);
        QVERIFY(init->error.contains(QStringLiteral("unacknowledged"), Qt::CaseInsensitive));
        QVERIFY(faulty.close());
    }

    // Verify rollback left schema 1 and row 7 completely intact.
    {
        Connection inspect(path);
        QVERIFY(inspect.open());
        {
            auto sql = inspect.db.prepare("PRAGMA user_version");
            QVERIFY(sql.has_value());
            auto r = sql->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(sql->columnInt(0), 1);
        }
        {
            auto sql = inspect.db.prepare("SELECT seq,payload,acked_ms FROM events");
            QVERIFY(sql.has_value());
            auto r = sql->step();
            QVERIFY(r.has_value() && *r);
            QCOMPARE(sql->columnInt(0), 7);
            QCOMPARE(SqlUtil::columnBytesQt(*sql, 1), unacked);
            QVERIFY(sql->columnIsNull(2));
            auto r2 = sql->step();
            QVERIFY(r2.has_value() && !*r2);
        }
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
        box.outbox->correlateListen({"example.a", "sess-1", listenId.toStdString(),
            "recording_01h00000000000000000000000",
            "occurrence_01h00000000000000000000000",
            connection.toStdString(), 5000},
            [done](bool ok, std::string err) { done->ok = ok; done->error = QString::fromStdString(err); done->done = true; });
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
    reopened.outbox->listenForSession("example.a", "sess-1",
        [lookup](std::optional<ExtensionSessionListen> value, std::string err) {
            lookup->value = std::move(value); lookup->error = QString::fromStdString(err); lookup->done = true;
        });
    awaitCallback([&] { return lookup->done; });
    QVERIFY(lookup->error.isEmpty());
    QVERIFY(lookup->value.has_value());
    QCOMPARE(lookup->value->listenId, std::string("listen_01h00000000000000000000001"));
    QCOMPARE(lookup->value->connectionId, std::string("conn-1"));
}

void ExtensionOutboxTest::migrateFingerprintPreservesConnectionIdAndBumpsGeneration()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = directory.filePath(QStringLiteral("extensions.sqlite"));
    Box box(path);
    QVERIFY(box.initialize()->ok);

    struct ConnRes { bool done = false; std::vector<ExtensionStoredConnection> rows; QString code; };
    auto runConn = [&](ExtensionConnectionOperation op) {
        auto res = std::make_shared<ConnRes>();
        box.outbox->connections(std::move(op), [res](std::vector<ExtensionStoredConnection> rows, std::string code) {
            res->rows = std::move(rows); res->code = QString::fromStdString(code); res->done = true;
        });
        awaitCallback([&] { return res->done; });
        return res;
    };

    ExtensionConnectionOperation openOp;
    openOp.kind = ExtensionConnectionOperation::Kind::Open;
    openOp.extension = "org.muzaiten.ytm";
    openOp.fingerprint = "old-fp-hash";
    openOp.accountHash = "acct-hash";
    const auto opened = runConn(openOp);
    QVERIFY(opened->code.isEmpty());
    QCOMPARE(opened->rows.size(), std::size_t{1});
    const auto origRef = opened->rows.front().status.ref;
    QCOMPARE(origRef.generation, 1);

    ExtensionConnectionOperation migrateOp;
    migrateOp.kind = ExtensionConnectionOperation::Kind::MigrateFingerprint;
    migrateOp.extension = openOp.extension;
    migrateOp.fingerprint = "old-fp-hash";
    migrateOp.newFingerprint = "new-fp-hash";
    migrateOp.ref = origRef;
    const auto migrated = runConn(migrateOp);
    QVERIFY(migrated->code.isEmpty());
    QCOMPARE(migrated->rows.size(), std::size_t{1});
    QCOMPARE(migrated->rows.front().status.ref.id, origRef.id);
    QCOMPARE(migrated->rows.front().status.ref.generation, 2);
    QCOMPARE(migrated->rows.front().fingerprint, std::string("new-fp-hash"));
    QCOMPARE(migrated->rows.front().credentialFingerprint, openOp.fingerprint);
    QCOMPARE(runConn(openOp)->code, std::string("stale_connection"));
    openOp.fingerprint = migrateOp.newFingerprint;
    openOp.accountHash = "different-account";
    QCOMPARE(runConn(openOp)->code, std::string("stale_connection"));
    QVERIFY(!migrated->rows.front().status.retired);

    // Replaying with stale generation/old fingerprint is cleanly rejected.
    const auto stale = runConn(migrateOp);
    QCOMPARE(stale->code, std::string("stale_connection"));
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
        QVERIFY(newer.open());
        QVERIFY(newer.exec("PRAGMA user_version=6"));
        QVERIFY(newer.exec("CREATE TABLE sentinel (value BLOB)"));
        QVERIFY(newer.exec("INSERT INTO sentinel VALUES (X'000102')"));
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
    QVERIFY(inspect.open());
    {
        auto sql = inspect.db.prepare("PRAGMA journal_mode");
        QVERIFY(sql.has_value());
        auto r = sql->step();
        QVERIFY(r.has_value() && *r);
        QCOMPARE(SqlUtil::columnString(*sql, 0), QStringLiteral("delete"));
    }
}

// Claim: a failed non-start outbox append (paused or ended) is retained in
// order, retried before later events for the session, and delivered with its
// real reason and audible_ms once storage recovers, without synthesizing a
// recovered ended event on restart.
void ExtensionOutboxTest::failedNonStartAppendsAreRetriedInOrderAndRecover()
{
    const QString id = QStringLiteral("example.retry");
    const QString sessionId = QStringLiteral("retry-session-1");
    HostFixture fx;
    QVERIFY(fx.directory.isValid());
    QVERIFY(fx.add(id));
    QVERIFY(fx.start());
    QVERIFY(fx.host->setEnabled(id.toStdString(), true));

    const qint64 baseMs = QDateTime::currentMSecsSinceEpoch();
    auto admitted = std::make_shared<std::optional<bool>>();
    fx.host->resolver().admitPlayback(
        makePlaybackEvent(id, sessionId, 1, PlaybackSessionEvent::Kind::Started, baseMs, 0, 0),
        [admitted](bool ok, std::string) { *admitted = ok; });
    QVERIFY(QTest::qWaitFor([admitted] { return admitted->has_value(); }, 5000));
    QVERIFY(admitted->value());
    QVERIFY(QTest::qWaitFor([&] { return fx.acceptedEvents(id).size() == 1; }, 5000));
    QVERIFY(QTest::qWaitFor([&] {
        for (const auto &status : fx.host->extensions())
            if (status.id == id.toStdString()) return status.outboxBacklog == 0;
        return false;
    }, 5000));

    // Inject an append failure on paused events. Later events for the same
    // session must queue behind paused and never commit ahead of it.
    QVERIFY(fx.execOutbox(QStringLiteral(
        "CREATE TRIGGER fail_paused BEFORE INSERT ON events "
        "WHEN json_extract(NEW.payload,'$.kind')='paused' "
        "BEGIN SELECT RAISE(ABORT,'injected paused fault'); END")));

    fx.host->recordSessionEvent(
        makePlaybackEvent(id, sessionId, 2, PlaybackSessionEvent::Kind::Paused, baseMs + 1000, 5000, 5000));
    QVERIFY(QTest::qWaitFor([&] { return !fx.host->isStorageHealthy(); }, 5000));
    QVERIFY(!fx.host->canAdmitReportablePlayback(id.toStdString()));

    fx.host->recordSessionEvent(
        makePlaybackEvent(id, sessionId, 3, PlaybackSessionEvent::Kind::Resumed, baseMs + 2000, 5000, 5000));
    fx.host->recordSessionEvent(
        makePlaybackEvent(id, sessionId, 4, PlaybackSessionEvent::Kind::Progress, baseMs + 6000, 9000, 9000));
    QTest::qWait(80);
    QCOMPARE(fx.outboxEvents(id).size(), 1);
    QVERIFY(!fx.host->isStorageHealthy());

    // Recover paused writes while injecting a failure on ended writes.
    QVERIFY(fx.execOutbox(QStringLiteral("DROP TRIGGER fail_paused")));
    QVERIFY(fx.execOutbox(QStringLiteral(
        "CREATE TRIGGER fail_ended BEFORE INSERT ON events "
        "WHEN json_extract(NEW.payload,'$.kind')='ended' "
        "BEGIN SELECT RAISE(ABORT,'injected ended fault'); END")));

    fx.host->recordSessionEvent(makePlaybackEvent(
        id, sessionId, 5, PlaybackSessionEvent::Kind::Ended, baseMs + 10000, 15000, 14321,
        PlaybackSessionEvent::EndReason::Natural));

    QVERIFY(QTest::qWaitFor([&] { return fx.outboxEvents(id).size() == 4; }, 5000));
    QTest::qWait(80);
    QCOMPARE(fx.outboxEvents(id).size(), 4);
    QVERIFY(!fx.host->isStorageHealthy());
    {
        Connection inspect(fx.paths.outboxPath);
        QVERIFY(inspect.open());
        auto query = inspect.db.prepare("SELECT event_seq, ended FROM sessions WHERE session='retry-session-1'");
        QVERIFY(query.has_value());
        auto r = query->step();
        QVERIFY(r.has_value() && *r);
        QCOMPARE(query->columnInt(0), 4);
        QCOMPARE(query->columnInt(1), 0);
    }

    // Recover storage completely; the retained ended event must commit and
    // every event must deliver to the helper in exact order.
    QVERIFY(fx.execOutbox(QStringLiteral("DROP TRIGGER fail_ended")));
    QVERIFY(QTest::qWaitFor([&] { return fx.host->isStorageHealthy(); }, 5000));
    QVERIFY(fx.host->canAdmitReportablePlayback(id.toStdString()));
    QVERIFY(QTest::qWaitFor([&] { return fx.acceptedEvents(id).size() == 5; }, 5000));
    QVERIFY(QTest::qWaitFor([&] {
        for (const auto &status : fx.host->extensions())
            if (status.id == id.toStdString()) return status.outboxBacklog == 0;
        return false;
    }, 5000));

    const auto stored = fx.outboxEvents(id);
    QCOMPARE(stored.size(), 5);
    const QStringList expectedKinds{
        QStringLiteral("started"), QStringLiteral("paused"), QStringLiteral("resumed"),
        QStringLiteral("progress"), QStringLiteral("ended")};
    QVector<qint64> expectedSeqs;
    for (int i = 0; i < 5; ++i) {
        expectedSeqs.append(stored[i].first);
        QCOMPARE(stored[i].second.value(QStringLiteral("event_seq")).toInt(), i + 1);
        QCOMPARE(stored[i].second.value(QStringLiteral("kind")).toString(), expectedKinds[i]);
    }
    const auto accepted = fx.acceptedEvents(id);
    QCOMPARE(accepted.size(), 5);
    for (int i = 0; i < 5; ++i) {
        QCOMPARE(accepted[i].value(QStringLiteral("event_seq")).toInt(), i + 1);
        QCOMPARE(accepted[i].value(QStringLiteral("kind")).toString(), expectedKinds[i]);
    }
    QCOMPARE(fx.receiptSequences(id), expectedSeqs);
    const auto &terminal = accepted.last();
    QCOMPARE(terminal.value(QStringLiteral("reason")).toString(), QStringLiteral("natural"));
    QCOMPARE(terminal.value(QStringLiteral("audible_ms")).toInteger(), qint64(14321));
    QCOMPARE(terminal.value(QStringLiteral("position_ms")).toInteger(), qint64(15000));
    QVERIFY(!terminal.value(QStringLiteral("recovered")).toBool());

    const auto clean = fx.close();
    QVERIFY(clean.has_value() && *clean);

    // Reopening the outbox must not synthesize a recovered ended event because
    // the real terminal event committed and closed the session row.
    Box reopened(fx.paths.outboxPath);
    QVERIFY(reopened.initialize()->ok);
    QVERIFY(reopened.pending(id)->events.isEmpty());
    QCOMPARE(fx.outboxEvents(id).size(), 5);
}

// Claim: when storage stays failed through shutdown and a terminal ended event
// cannot be committed, the session remains open so restart recovery reports
// the last durably checkpointed state.
void ExtensionOutboxTest::unrecoveredEndedAppendKeepsSessionOpenForRestartRecovery()
{
    const QString id = QStringLiteral("example.unrecovered");
    const QString sessionId = QStringLiteral("unrecovered-session-1");
    HostFixture fx;
    QVERIFY(fx.directory.isValid());
    QVERIFY(fx.add(id));
    QVERIFY(fx.start());
    QVERIFY(fx.host->setEnabled(id.toStdString(), true));

    const qint64 baseMs = QDateTime::currentMSecsSinceEpoch();
    auto admitted = std::make_shared<std::optional<bool>>();
    fx.host->resolver().admitPlayback(
        makePlaybackEvent(id, sessionId, 1, PlaybackSessionEvent::Kind::Started, baseMs, 0, 0),
        [admitted](bool ok, std::string) { *admitted = ok; });
    QVERIFY(QTest::qWaitFor([admitted] { return admitted->has_value() && admitted->value(); }, 5000));
    fx.host->recordSessionEvent(
        makePlaybackEvent(id, sessionId, 2, PlaybackSessionEvent::Kind::Progress, baseMs + 5000, 7777, 7777));
    QVERIFY(QTest::qWaitFor([&] { return fx.acceptedEvents(id).size() == 2; }, 5000));

    QVERIFY(fx.execOutbox(QStringLiteral(
        "CREATE TRIGGER fail_ended BEFORE INSERT ON events "
        "WHEN json_extract(NEW.payload,'$.kind')='ended' "
        "BEGIN SELECT RAISE(ABORT,'persistent ended fault'); END")));

    fx.host->recordSessionEvent(makePlaybackEvent(
        id, sessionId, 3, PlaybackSessionEvent::Kind::Ended, baseMs + 10000, 12000, 12000,
        PlaybackSessionEvent::EndReason::Natural));
    QVERIFY(QTest::qWaitFor([&] { return !fx.host->isStorageHealthy(); }, 5000));
    QVERIFY(!fx.host->canAdmitReportablePlayback(id.toStdString()));

    const auto clean = fx.close(std::chrono::milliseconds(1000));
    QVERIFY(clean.has_value());
    QVERIFY(!*clean);

    QVERIFY(fx.execOutbox(QStringLiteral("DROP TRIGGER fail_ended")));
    {
        Connection inspect(fx.paths.outboxPath);
        QVERIFY(inspect.open());
        auto query = inspect.db.prepare("SELECT event_seq, ended FROM sessions WHERE session='unrecovered-session-1'");
        QVERIFY(query.has_value());
        auto r = query->step();
        QVERIFY(r.has_value() && *r);
        QCOMPARE(query->columnInt(0), 2);
        QCOMPARE(query->columnInt(1), 0);
    }

    Box recovered(fx.paths.outboxPath);
    QVERIFY(recovered.initialize()->ok);
    const auto pending = recovered.pending(id);
    QVERIFY(pending->error.isEmpty());
    QCOMPARE(pending->events.size(), 1);
    const auto &terminal = pending->events.first().data;
    QCOMPARE(muzaiten::jsonqt::intField(terminal, "event_seq"), 3);
    QCOMPARE(muzaiten::jsonqt::qstr(terminal, "kind"), QStringLiteral("ended"));
    QCOMPARE(muzaiten::jsonqt::qstr(terminal, "reason"), QStringLiteral("interrupted"));
    QVERIFY(muzaiten::jsonqt::boolField(terminal, "recovered"));
    QCOMPARE(muzaiten::jsonqt::int64Field(terminal, "audible_ms"), qint64(7777));
}

QTEST_GUILESS_MAIN(ExtensionOutboxTest)
#include "test_extension_outbox.moc"
