#include "core/MediaRef.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "TestSqlUtilQt.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionManifest.h"
#include "extensions/ExtensionProcess.h"
#include "player/PlaybackSessionEvent.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include "NativeSignalSpy.h"
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <chrono>
#include <memory>
#include <optional>

namespace {
QString fixturePath()
{
    const QString override = qEnvironmentVariable("MUZAITEN_EXTENSION_FIXTURE");
    return override.isEmpty()
        ? QFileInfo(QDir(QCoreApplication::applicationDirPath())
                        .filePath(QStringLiteral("../../tests/fixtures/extension_fixture.py")))
              .canonicalFilePath()
        : override;
}

QString sessionFixturePath()
{
    return QFileInfo(fixturePath()).dir().filePath(QStringLiteral("extension_session_fixture.py"));
}

QString cliBinaryPath()
{
    const QString override = qEnvironmentVariable("MUZAITEN_BINARY");
    return override.isEmpty()
        ? QFileInfo(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("../muzaiten")))
              .absoluteFilePath()
        : override;
}

QString runtimeBinaryPath()
{
    const QString override = qEnvironmentVariable("MUZAITEN_RUNTIME_BINARY");
    return override.isEmpty()
        ? QFileInfo(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("../muzaiten-runtime")))
              .absoluteFilePath()
        : override;
}

bool inIsolatedTestSession()
{
    return qEnvironmentVariable("HOME") == QLatin1String("/tmp/home")
        && qEnvironmentVariable("MUZAITEN_STATE_ROOT") == QLatin1String("/tmp/profile");
}

struct ActionReplies {
    QVector<Async::Result<ActionResult>> values;
};

class HostFixture {
public:
    QTemporaryDir directory;
    ExtensionHost::Paths paths;
    ExtensionHost::Timing timing;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<ExtensionHost> host;

    HostFixture()
    {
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
        if (!closeSettings())
            QTest::qFail("Extension settings writer did not flush and stop", __FILE__, __LINE__);
    }

    bool closeSettings()
    {
        bool ok = true;
        if (settings && settings->mirror()) {
            auto mirror = settings->mirror();
            auto flushed = std::make_shared<std::optional<bool>>();
            mirror->flush({}, [flushed](bool result) { *flushed = result; });
            ok = QTest::qWaitFor([flushed] { return flushed->has_value(); }, 5000) && flushed->value();
            auto stopped = std::make_shared<bool>(false);
            auto stopConn = mirror->stopped.connectScoped([stopped] { *stopped = true; });
            mirror->stop();
            ok = QTest::qWaitFor([stopped] { return *stopped; }, 5000) && ok;
        }
        settings.reset();
        return ok;
    }

    QString executable(const QString &id) const
    {
        return directory.filePath(QStringLiteral("bin/") + id + QStringLiteral(".py"));
    }

    QString extensionState(const QString &id) const
    {
        return QDir(QString::fromStdString(paths.stateRoot)).filePath(id);
    }

    QString hostLogPath(const QString &id) const
    {
        return QDir(QDir(QString::fromStdString(paths.cacheRoot)).filePath(id)).filePath(QStringLiteral("host.log"));
    }

    QString manifestPath(const QString &id) const
    {
        return QDir(QString::fromStdString(paths.manifestDirs.front())).filePath(id + QStringLiteral(".extension.json"));
    }

    bool writeManifest(const QString &id, const QString &fault = {})
    {
        QJsonArray arguments{QStringLiteral("--id"), id};
        if (!fault.isEmpty()) {
            arguments.append(QStringLiteral("--fault"));
            arguments.append(fault);
        }
        const QJsonObject manifest{
            {QStringLiteral("manifest_version"), 1},
            {QStringLiteral("id"), id},
            {QStringLiteral("name"), QStringLiteral("Offline fault fixture")},
            {QStringLiteral("version"), QStringLiteral("1.0")},
            {QStringLiteral("executable"), executable(id)},
            {QStringLiteral("args"), arguments},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("requires_features"), QJsonArray{QStringLiteral("stream-transport")}},
            {QStringLiteral("optional_features"), QJsonArray{QStringLiteral("prefetch")}},
            {QStringLiteral("capabilities"),
             QJsonArray{QStringLiteral("actions"), QStringLiteral("media.resolve"), QStringLiteral("playback.report")}},
            {QStringLiteral("actions"),
             QJsonArray{QJsonObject{
                 {QStringLiteral("id"), QStringLiteral("fixture")},
                 {QStringLiteral("label"), QStringLiteral("Fixture")},
                 {QStringLiteral("placement"), QStringLiteral("extensions-menu")},
                 {QStringLiteral("input"), QStringLiteral("none")},
             }}},
        };
        QFile file(manifestPath(id));
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
        const QByteArray bytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        return file.write(bytes) == bytes.size();
    }

    bool add(const QString &id, const QString &fault = {})
    {
        if (!QFile::copy(fixturePath(), executable(id))) return false;
        if (!QFile::setPermissions(executable(id), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner))
            return false;
        return writeManifest(id, fault);
    }

    bool start()
    {
        if (!settings) settings = std::make_unique<SettingsStore>(directory.filePath(QStringLiteral("settings.sqlite")).toStdString());
        if (!settings->isOpen()) return false;
        host = std::make_unique<ExtensionHost>(paths, *settings, timing);
        return QTest::qWaitFor([this] {
            return muzaiten::native::getBool(
                host->handleIpc("extensions-status", muzaiten::native::Json::object()), "storage_ready");
        }, 5000);
    }

    bool close(std::chrono::milliseconds budget = std::chrono::milliseconds(2000))
    {
        if (!host) return true;
        auto closed = std::make_shared<bool>(false);
        host->shutdown(budget, [closed](bool) { *closed = true; });
        const bool completed = QTest::qWaitFor([closed] { return *closed; }, 5000);
        host.reset();
        return completed;
    }

    bool approveUpdate(const QString &id)
    {
        std::optional<bool> result;
        host->approveUpdate(id.toStdString(), {}, [&](bool ok, std::string) { result = ok; });
        return QTest::qWaitFor([&] { return result.has_value(); }, 5000) && *result;
    }

    std::optional<ExtensionStatus> status(const QString &id) const
    {
        const std::string idStd = id.toStdString();
        for (const auto &value : host->extensions())
            if (value.id == idStd) return value;
        return std::nullopt;
    }

    bool retained(const QString &id, qint64 expected) const
    {
        const auto value = status(id);
        return value && value->outboxBacklog == expected && (expected == 0 || value->oldestUnackedMs > 0);
    }

    std::pair<Async::RequestId, std::shared_ptr<ActionReplies>> invoke(const QString &id, const QJsonObject &input = {})
    {
        auto replies = std::make_shared<ActionReplies>();
        const QByteArray raw = QJsonDocument(input).toJson(QJsonDocument::Compact);
        const auto parsed = muzaiten::native::parseJson(std::string_view(raw.constData(), static_cast<std::size_t>(raw.size())));
        const auto jsonInput = (parsed && parsed->is_object()) ? *parsed : muzaiten::native::Json::object();
        const auto reqId = host->invokeAction(id.toStdString(), "fixture", jsonInput,
                                              [replies](Async::Result<ActionResult> result) {
                                                  replies->values.append(std::move(result));
                                              });
        return {reqId, std::move(replies)};
    }

    void recordSession(const QString &id, const QString &sessionSuffix = QStringLiteral("session"))
    {
        PlaybackSessionEvent event;
        event.sessionId = (id + QLatin1Char('.') + sessionSuffix).toStdString();
        event.trackPath = MediaRef{id.toStdString(), "fixture"}.toUri();
        event.eventSeq = 1;
        event.kind = PlaybackSessionEvent::Kind::Started;
        event.atMs = QDateTime::currentMSecsSinceEpoch();
        event.reportContext = muzaiten::native::Json{{"stream_id", "offline"}};
        host->recordSessionEvent(event);
        event.eventSeq = 2;
        event.kind = PlaybackSessionEvent::Kind::Ended;
        event.endReason = PlaybackSessionEvent::EndReason::Natural;
        ++event.atMs;
        event.audibleMs = 100;
        host->recordSessionEvent(event);
    }

    qint64 acceptedRows(const QString &id, bool receipts = false) const
    {
        const QString path = QDir(extensionState(id)).filePath(QStringLiteral("accepted.sqlite"));
        if (!QFileInfo::exists(path)) return 0;
        qint64 count = -1;
        muzaiten::native::SqliteOpenOptions opts;
        opts.readOnly = true;
        opts.createIfMissing = false;
        opts.walMode = false;
        opts.busyTimeoutMs = 100;
        if (auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path), opts)) {
            if (auto query = db->prepare(receipts ? "SELECT COUNT(*) FROM receipts"
                                                  : "SELECT COUNT(*) FROM accepted")) {
                if (auto row = query->step(); row && *row) count = query->columnInt64(0);
            }
        }
        return count;
    }

    QVector<qint64> receiptSequences(const QString &id) const
    {
        QVector<qint64> seqs;
        const QString path = QDir(extensionState(id)).filePath(QStringLiteral("accepted.sqlite"));
        if (!QFileInfo::exists(path)) return seqs;
        muzaiten::native::SqliteOpenOptions opts;
        opts.readOnly = true;
        opts.createIfMissing = false;
        opts.walMode = false;
        opts.busyTimeoutMs = 100;
        if (auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path), opts)) {
            if (auto query = db->prepare("SELECT seq FROM receipts ORDER BY rowid")) {
                while (true) {
                    auto row = query->step();
                    if (!row || !*row) break;
                    seqs.append(query->columnInt64(0));
                }
            }
        }
        return seqs;
    }

    QString readHostLog(const QString &id) const
    {
        QFile file(hostLogPath(id));
        if (!file.open(QIODevice::ReadOnly)) return {};
        return QString::fromUtf8(file.readAll());
    }
};

struct CliResult {
    int exitCode = -1;
    QString stdoutText;
    QString stderrText;
    QJsonObject json;
    bool jsonValid = false;
};

CliResult runCli(const QString &binary, const QProcessEnvironment &env, const QStringList &args, int timeoutMs = 15000)
{
    QProcess proc;
    proc.setProcessEnvironment(env);
    proc.setProcessChannelMode(QProcess::SeparateChannels);
    proc.start(binary, args);
    CliResult out;
    if (!proc.waitForStarted(5000)) return out;
    if (!proc.waitForFinished(timeoutMs)) {
        proc.kill();
        proc.waitForFinished(2000);
        return out;
    }
    out.exitCode = proc.exitStatus() == QProcess::NormalExit ? proc.exitCode() : -1;
    out.stdoutText = QString::fromUtf8(proc.readAllStandardOutput());
    out.stderrText = QString::fromUtf8(proc.readAllStandardError());
    QJsonParseError err;
    const auto doc = QJsonDocument::fromJson(out.stdoutText.trimmed().toUtf8(), &err);
    if (err.error == QJsonParseError::NoError && doc.isObject()) {
        out.json = doc.object();
        out.jsonValid = true;
    }
    return out;
}
} // namespace

class ExtensionFaultModesTest final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase();
    void crashBeforeAckRedeliversUnackedAndSkipsAcked();
    void ackAheadIsRefusedAndChangesNothing();
    void threeConsecutiveCrashesBackOffAndEnterCrashed();
    void hangOnShutdownCompletesWithinBudget();
    void helloTimeoutFailsPendingRequestAndRecordsError();
    void slowCancelTerminatesHelperOnCancelTimeout();
    void cliExtensionsListDisableBacklogAndRemoveConnection();
};

void ExtensionFaultModesTest::initTestCase()
{
    QVERIFY2(QFileInfo(fixturePath()).isExecutable(), qPrintable(fixturePath()));
    QVERIFY2(QFileInfo(sessionFixturePath()).isExecutable(), qPrintable(sessionFixturePath()));
}

// A helper that crashes after persisting an event and before sending ack must
// receive unacknowledged events again after restart with their original
// sequence and idempotency key, while already-acknowledged events are never
// redelivered.
void ExtensionFaultModesTest::crashBeforeAckRedeliversUnackedAndSkipsAcked()
{
    HostFixture fixture;
    fixture.timing.maintenanceMs = 50;
    QVERIFY(fixture.directory.isValid());
    const QString id = QStringLiteral("example.crash.ack");
    QVERIFY(fixture.add(id));
    QVERIFY(fixture.start());
    QVERIFY(fixture.host->setEnabled(id.toStdString(), true));

    // Commit and acknowledge session 1 cleanly before introducing the fault.
    fixture.recordSession(id, QStringLiteral("acked"));
    QVERIFY(QTest::qWaitFor([&] {
        return fixture.retained(id, 0) && fixture.acceptedRows(id) == 2 && fixture.acceptedRows(id, true) == 2;
    }, 5000));
    const auto initialReceipts = fixture.receiptSequences(id);
    QCOMPARE(initialReceipts.size(), 2);
    const qint64 ackedSeq1 = initialReceipts.at(0);
    const qint64 ackedSeq2 = initialReceipts.at(1);
    QVERIFY(ackedSeq1 > 0 && ackedSeq2 > ackedSeq1);

    // Switch the approved helper to crash-before-ack and enqueue session 2.
    QVERIFY(fixture.close());
    QVERIFY(fixture.writeManifest(id, QStringLiteral("crash-before-ack")));
    QVERIFY(fixture.start());
    QVERIFY(fixture.approveUpdate(id));

    fixture.recordSession(id, QStringLiteral("unacked"));
    // Launch 1 receives the first unacknowledged event and crashes before ack.
    QVERIFY(QTest::qWaitFor([&] {
        const auto st = fixture.status(id);
        return fixture.acceptedRows(id, true) >= 3 && st && st->state == ExtensionStatus::State::Stopped
            && st->lastError == "extension_exited";
    }, 5000));
    QVERIFY(fixture.retained(id, 2));

    // After the 1 s crash backoff, the host restarts the helper and redelivers
    // the same unacknowledged sequence; the fixture's idempotency check proves
    // the redelivered payload matches.
    const qint64 receiptsAfterFirstCrash = fixture.acceptedRows(id, true);
    QVERIFY(QTest::qWaitFor([&] {
        return fixture.acceptedRows(id, true) > receiptsAfterFirstCrash
            && fixture.status(id)->state == ExtensionStatus::State::Stopped;
    }, 5000));
    QVERIFY(fixture.retained(id, 2));

    const auto duringFaultReceipts = fixture.receiptSequences(id);
    QCOMPARE(std::count(duringFaultReceipts.cbegin(), duringFaultReceipts.cend(), ackedSeq1), 1);
    QCOMPARE(std::count(duringFaultReceipts.cbegin(), duringFaultReceipts.cend(), ackedSeq2), 1);
    const qint64 unackedSeq1 = duringFaultReceipts.at(2);
    QVERIFY(unackedSeq1 > ackedSeq2);
    QVERIFY(std::count(duringFaultReceipts.cbegin(), duringFaultReceipts.cend(), unackedSeq1) >= 2);

    // Restore a healthy helper across host restart and confirm the unacked
    // session drains to zero while previously acknowledged events stay untouched.
    QVERIFY(fixture.close());
    QVERIFY(fixture.writeManifest(id));
    QVERIFY(fixture.start());
    QVERIFY(fixture.approveUpdate(id));
    QVERIFY(QTest::qWaitFor([&] {
        return fixture.retained(id, 0) && fixture.acceptedRows(id) == 4;
    }, 5000));

    const auto finalReceipts = fixture.receiptSequences(id);
    QCOMPARE(std::count(finalReceipts.cbegin(), finalReceipts.cend(), ackedSeq1), 1);
    QCOMPARE(std::count(finalReceipts.cbegin(), finalReceipts.cend(), ackedSeq2), 1);
    QVERIFY(std::count(finalReceipts.cbegin(), finalReceipts.cend(), unackedSeq1) >= 3);
    QVERIFY(finalReceipts.last() > unackedSeq1);
}

// An acknowledgement beyond the highest delivered sequence is refused, stops
// and blocks the helper, emits a notice, and leaves every pending outbox row
// intact across host restart.
void ExtensionFaultModesTest::ackAheadIsRefusedAndChangesNothing()
{
    HostFixture fixture;
    QVERIFY(fixture.directory.isValid());
    const QString id = QStringLiteral("example.ack.ahead");
    QVERIFY(fixture.add(id, QStringLiteral("ack-ahead")));
    QVERIFY(fixture.start());

    muzaiten::test::NativeSignalSpy notices(fixture.host->notice);
    fixture.recordSession(id);
    QVERIFY(QTest::qWaitFor([&] { return fixture.retained(id, 2); }, 5000));

    QVERIFY(fixture.host->setEnabled(id.toStdString(), true));
    QVERIFY(QTest::qWaitFor([&] {
        const auto st = fixture.status(id);
        return st && st->state == ExtensionStatus::State::Refused;
    }, 5000));

    const auto refused = fixture.status(id);
    QVERIFY(refused.has_value());
    QCOMPARE(refused->lastError, std::string("extension_invalid_ack"));
    QVERIFY(fixture.retained(id, 2));
    QVERIFY(notices.count() >= 1);
    const qint64 receiptsBeforeInvoke = fixture.acceptedRows(id, true);
    QVERIFY(receiptsBeforeInvoke >= 1);

    // Further work is refused without relaunching the blocked helper.
    const auto [reqId, replies] = fixture.invoke(id);
    Q_UNUSED(reqId);
    QVERIFY(QTest::qWaitFor([&] { return replies->values.size() == 1; }, 5000));
    QVERIFY(!replies->values.first().ok());
    QCOMPARE(fixture.acceptedRows(id, true), receiptsBeforeInvoke);

    // Durable outbox state is unchanged across host restart.
    QVERIFY(fixture.close());
    QVERIFY(fixture.start());
    QVERIFY(fixture.retained(id, 2));
}

// Three consecutive helper crashes within 120 s back off by 1 s then 5 s and
// transition to Crashed, blocking further launches until explicit re-enable.
void ExtensionFaultModesTest::threeConsecutiveCrashesBackOffAndEnterCrashed()
{
    HostFixture fixture;
    fixture.timing.maintenanceMs = 50;
    QVERIFY(fixture.directory.isValid());
    const QString id = QStringLiteral("example.backoff");
    QVERIFY(fixture.add(id, QStringLiteral("crash-before-ack")));
    QVERIFY(fixture.start());

    muzaiten::test::NativeSignalSpy notices(fixture.host->notice);
    fixture.recordSession(id);
    QVERIFY(QTest::qWaitFor([&] { return fixture.retained(id, 2); }, 5000));

    QVERIFY(fixture.host->setEnabled(id.toStdString(), true));

    // Crash 1: enters Stopped with 1 s backoff.
    QVERIFY(QTest::qWaitFor([&] {
        const auto st = fixture.status(id);
        return fixture.acceptedRows(id, true) == 1 && st && st->state == ExtensionStatus::State::Stopped
            && st->lastError == "extension_exited";
    }, 5000));
    QElapsedTimer sinceCrash1;
    sinceCrash1.start();
    QCOMPARE(fixture.status(id)->message, std::string("Extension stopped; retry is delayed"));
    QCOMPARE(notices.count(), 0);

    // During the 1 s backoff window, immediate launch requests are refused.
    {
        const auto [reqId, delayed] = fixture.invoke(id);
        Q_UNUSED(reqId);
        QVERIFY(QTest::qWaitFor([&] { return delayed->values.size() == 1; }, 2000));
        QVERIFY(!delayed->values.first().ok());
    }
    const QDeadlineTimer insideFirstBackoff(350);
    QVERIFY(QTest::qWaitFor([&] { return insideFirstBackoff.hasExpired(); }, 1000));
    QCOMPARE(fixture.acceptedRows(id, true), qint64(1));

    // Crash 2: fires after the 1 s backoff, then backs off for 5 s.
    QVERIFY(QTest::qWaitFor([&] {
        const auto st = fixture.status(id);
        return fixture.acceptedRows(id, true) == 2 && st && st->state == ExtensionStatus::State::Stopped;
    }, 4000));
    const qint64 gap1Ms = sinceCrash1.elapsed();
    QVERIFY2(gap1Ms >= 850, qPrintable(QStringLiteral("First backoff gap too short: %1 ms").arg(gap1Ms)));
    QElapsedTimer sinceCrash2;
    sinceCrash2.start();
    QCOMPARE(notices.count(), 0);

    // Past the 1 s interval (1.6 s), the 5 s second backoff must still hold.
    const QDeadlineTimer insideSecondBackoff(1600);
    QVERIFY(QTest::qWaitFor([&] { return insideSecondBackoff.hasExpired(); }, 2500));
    QCOMPARE(fixture.acceptedRows(id, true), qint64(2));
    QCOMPARE(fixture.status(id)->state, ExtensionStatus::State::Stopped);

    // Crash 3: fires after the 5 s backoff and transitions to Crashed.
    QVERIFY(QTest::qWaitFor([&] {
        const auto st = fixture.status(id);
        return fixture.acceptedRows(id, true) == 3 && st && st->state == ExtensionStatus::State::Crashed;
    }, 7000));
    const qint64 gap2Ms = sinceCrash2.elapsed();
    QVERIFY2(gap2Ms >= 4500, qPrintable(QStringLiteral("Second backoff gap too short: %1 ms").arg(gap2Ms)));
    QCOMPARE(fixture.status(id)->lastError, std::string("extension_exited"));
    QCOMPARE(fixture.status(id)->message, std::string("Repeated failures; re-enable to retry"));
    QVERIFY(notices.count() >= 1);

    // While Crashed, actions fail without starting a fourth process.
    {
        const auto [reqId, blocked] = fixture.invoke(id);
        Q_UNUSED(reqId);
        QVERIFY(QTest::qWaitFor([&] { return blocked->values.size() == 1; }, 2000));
        QVERIFY(!blocked->values.first().ok());
    }
    QCOMPARE(fixture.acceptedRows(id, true), qint64(3));

    // Explicit re-enabling clears the Crashed block and permits retry.
    QVERIFY(fixture.host->setEnabled(id.toStdString(), true));
    QVERIFY(QTest::qWaitFor([&] { return fixture.acceptedRows(id, true) >= 4; }, 5000));
}

// A helper that sleeps indefinitely on stdin EOF must still be terminated
// within the host shutdown budget, leaving the outbox cleanly closed.
void ExtensionFaultModesTest::hangOnShutdownCompletesWithinBudget()
{
    HostFixture fixture;
    QVERIFY(fixture.directory.isValid());
    const QString id = QStringLiteral("example.hang.shutdown");
    QVERIFY(fixture.add(id, QStringLiteral("hang-on-shutdown")));
    QVERIFY(fixture.start());
    QVERIFY(fixture.host->setEnabled(id.toStdString(), true));

    // Start the helper and verify it is live and ready.
    const auto [reqId, action] = fixture.invoke(id);
    Q_UNUSED(reqId);
    QVERIFY(QTest::qWaitFor([&] { return action->values.size() == 1; }, 5000));
    QVERIFY(action->values.first().ok());
    QCOMPARE(fixture.status(id)->state, ExtensionStatus::State::Ready);

    fixture.recordSession(id);
    QVERIFY(QTest::qWaitFor([&] { return fixture.retained(id, 0) && fixture.acceptedRows(id) == 2; }, 5000));

    constexpr qint64 budgetMs = 1500;
    constexpr qint64 slackMs = 500;
    auto clean = std::make_shared<std::optional<bool>>();
    QElapsedTimer elapsed;
    elapsed.start();
    fixture.host->shutdown(std::chrono::milliseconds(budgetMs), [clean](bool ok) { *clean = ok; });
    QVERIFY(QTest::qWaitFor([clean] { return clean->has_value(); }, static_cast<int>(budgetMs + slackMs)));
    const qint64 shutdownMs = elapsed.elapsed();
    QVERIFY2(shutdownMs <= budgetMs + slackMs,
             qPrintable(QStringLiteral("Shutdown exceeded budget+slack: %1 ms").arg(shutdownMs)));
    QCOMPARE(*clean, true);
    fixture.host.reset();

    // Verify ExtensionProcess::stop() directly also terminates hang-on-shutdown promptly.
    {
        QTemporaryDir procDir;
        QVERIFY(procDir.isValid());
        ExtensionManifest manifest;
        manifest.valid = true;
        manifest.protocolVersions = muzaiten::native::Json::array({1});
        manifest.status.id = id.toStdString();
        manifest.status.version = "1.0";
        manifest.status.executable = fixturePath().toStdString();
        manifest.arguments = {"--id", id.toStdString(), "--fault", "hang-on-shutdown"};
        manifest.status.capabilities = {"actions", "media.resolve", "playback.report"};
        manifest.status.granted = manifest.status.capabilities;

        ExtensionProcess process(manifest, procDir.filePath(QStringLiteral("data")).toStdString(),
                                 procDir.filePath(QStringLiteral("state")).toStdString(),
                                 procDir.filePath(QStringLiteral("cache")).toStdString());
        QVERIFY(process.start());
        QVERIFY(QTest::qWaitFor([&] { return process.ready(); }, 5000));
        QElapsedTimer stopTimer;
        stopTimer.start();
        process.stop();
        QVERIFY(QTest::qWaitFor([&] { return !process.running(); }, 1500));
        QVERIFY(stopTimer.elapsed() <= 1500);
    }

    // Reopen host to confirm durable outbox state survived shutdown intact.
    QVERIFY(fixture.start());
    QVERIFY(fixture.retained(id, 0));
}

// A helper that never answers the startup hello frame is terminated at the
// 5 s handshake deadline, failing pending callers once with
// extension_hello_timeout and recording the diagnostic code.
void ExtensionFaultModesTest::helloTimeoutFailsPendingRequestAndRecordsError()
{
    HostFixture fixture;
    QVERIFY(fixture.directory.isValid());
    const QString id = QStringLiteral("example.hello.timeout");
    QVERIFY(fixture.add(id, QStringLiteral("hello-timeout")));
    QVERIFY(fixture.start());
    QVERIFY(fixture.host->setEnabled(id.toStdString(), true));

    QElapsedTimer elapsed;
    elapsed.start();
    const auto [reqId, replies] = fixture.invoke(id);
    Q_UNUSED(reqId);
    QVERIFY(QTest::qWaitFor([&] { return replies->values.size() == 1; }, 10000));
    const qint64 elapsedMs = elapsed.elapsed();

    QCOMPARE(replies->values.size(), 1);
    QCOMPARE(replies->values.first().status, Async::Status::Failed);
    QCOMPARE(replies->values.first().error.code, QStringLiteral("extension_hello_timeout"));
    QVERIFY2(elapsedMs >= 4500 && elapsedMs < 8000,
             qPrintable(QStringLiteral("Unexpected hello-timeout duration: %1 ms").arg(elapsedMs)));

    QVERIFY(QTest::qWaitFor([&] {
        const auto st = fixture.status(id);
        return st && st->state == ExtensionStatus::State::Stopped
            && st->lastError == "extension_hello_timeout";
    }, 3000));
    QVERIFY(fixture.readHostLog(id).contains(QStringLiteral("extension_hello_timeout")));
}

// A helper that exceeds the 2 s cancellation-reply window is terminated with
// extension_cancel_timeout, while the canceled caller still receives exactly
// one Canceled result immediately.
void ExtensionFaultModesTest::slowCancelTerminatesHelperOnCancelTimeout()
{
    HostFixture fixture;
    QVERIFY(fixture.directory.isValid());
    const QString id = QStringLiteral("example.slow.cancel");
    QVERIFY(fixture.add(id, QStringLiteral("slow-cancel")));
    QVERIFY(fixture.start());
    QVERIFY(fixture.host->setEnabled(id.toStdString(), true));

    const auto [reqId, replies] = fixture.invoke(id);
    QVERIFY(QTest::qWaitFor([&] {
        const auto st = fixture.status(id);
        return st && st->state == ExtensionStatus::State::Ready;
    }, 5000));
    QVERIFY(replies->values.isEmpty());

    QElapsedTimer cancelElapsed;
    cancelElapsed.start();
    fixture.host->cancel(reqId);

    // Caller gets its single Canceled result immediately.
    QCOMPARE(replies->values.size(), 1);
    QCOMPARE(replies->values.first().status, Async::Status::Canceled);
    QCOMPARE(replies->values.first().error.code, QStringLiteral("canceled"));

    // Fixture sleeps 3 s on cancel; host must kill it at the 2 s cancel deadline.
    QVERIFY(QTest::qWaitFor([&] {
        const auto st = fixture.status(id);
        return st && st->state == ExtensionStatus::State::Stopped
            && st->lastError == QStringLiteral("extension_cancel_timeout");
    }, 5000));
    const qint64 elapsedMs = cancelElapsed.elapsed();
    QVERIFY2(elapsedMs >= 1800 && elapsedMs < 3500,
             qPrintable(QStringLiteral("Unexpected slow-cancel termination duration: %1 ms").arg(elapsedMs)));
    QCOMPARE(replies->values.size(), 1);
    QVERIFY(fixture.readHostLog(id).contains(QStringLiteral("extension_cancel_timeout")));
}

// End-to-end CLI verification of extensions list, disable --acknowledge-backlog,
// and remove-connection against an isolated headless runtime state root.
void ExtensionFaultModesTest::cliExtensionsListDisableBacklogAndRemoveConnection()
{
    const QString cliBin = cliBinaryPath();
    const QString runtimeBin = runtimeBinaryPath();
    QVERIFY2(QFileInfo(cliBin).isExecutable(), qPrintable(cliBin));
    QVERIFY2(QFileInfo(runtimeBin).isExecutable(), qPrintable(runtimeBin));

    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    const QDir root(tempDir.path());
    const QString stateRoot = root.filePath(QStringLiteral("profile"));
    const QString homeDir = root.filePath(QStringLiteral("home"));
    const QString runDir = root.filePath(QStringLiteral("run"));
    const QString manifestDir = QDir(stateRoot).filePath(QStringLiteral("data/extensions"));
    const QString binDir = root.filePath(QStringLiteral("bin"));
    for (const auto &d : {stateRoot, homeDir, runDir, manifestDir, binDir,
                          root.filePath(QStringLiteral("xdg-data")),
                          root.filePath(QStringLiteral("xdg-state")),
                          root.filePath(QStringLiteral("xdg-cache")),
                          root.filePath(QStringLiteral("xdg-config"))}) {
        QVERIFY(QDir().mkpath(d));
    }

    const QString backlogId = QStringLiteral("example.cli.backlog");
    const QString connId = QStringLiteral("example.cli.conn");
    const QString backlogExe = QDir(binDir).filePath(backlogId + QStringLiteral(".py"));
    const QString connExe = QDir(binDir).filePath(connId + QStringLiteral(".py"));
    QVERIFY(QFile::copy(fixturePath(), backlogExe));
    QVERIFY(QFile::setPermissions(backlogExe, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    QVERIFY(QFile::copy(sessionFixturePath(), connExe));
    QVERIFY(QFile::setPermissions(connExe, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    auto writeManifest = [&](const QString &id, const QString &exe, const QJsonArray &args, const QJsonArray &caps) {
        const QJsonObject manifest{
            {QStringLiteral("manifest_version"), 1},
            {QStringLiteral("id"), id},
            {QStringLiteral("name"), id},
            {QStringLiteral("version"), QStringLiteral("1.0")},
            {QStringLiteral("executable"), exe},
            {QStringLiteral("args"), args},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("capabilities"), caps},
            {QStringLiteral("actions"),
             QJsonArray{QJsonObject{
                 {QStringLiteral("id"), QStringLiteral("fixture")},
                 {QStringLiteral("label"), QStringLiteral("Fixture")},
                 {QStringLiteral("placement"), QStringLiteral("extensions-menu")},
                 {QStringLiteral("input"), QStringLiteral("none")},
             }}},
        };
        QFile f(QDir(manifestDir).filePath(id + QStringLiteral(".extension.json")));
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
        const auto bytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        return f.write(bytes) == bytes.size();
    };
    QVERIFY(writeManifest(backlogId, backlogExe,
                          QJsonArray{QStringLiteral("--id"), backlogId, QStringLiteral("--fault"), QStringLiteral("no-ack")},
                          QJsonArray{QStringLiteral("actions"), QStringLiteral("media.resolve"), QStringLiteral("playback.report")}));
    QVERIFY(writeManifest(connId, connExe,
                          QJsonArray{QStringLiteral("--id"), connId},
                          QJsonArray{QStringLiteral("actions"), QStringLiteral("connections"), QStringLiteral("playback.report")}));

    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    for (const QString &k : env.keys()) {
        if (k.startsWith(QLatin1String("MUZAITEN_")) || k.startsWith(QLatin1String("XDG_"))
            || k.startsWith(QLatin1String("LASTFM_")) || k == QLatin1String("HOME")
            || k == QLatin1String("DBUS_SESSION_BUS_ADDRESS")) {
            env.remove(k);
        }
    }
    env.insert(QStringLiteral("HOME"), homeDir);
    env.insert(QStringLiteral("XDG_RUNTIME_DIR"), runDir);
    env.insert(QStringLiteral("XDG_DATA_HOME"), root.filePath(QStringLiteral("xdg-data")));
    env.insert(QStringLiteral("XDG_STATE_HOME"), root.filePath(QStringLiteral("xdg-state")));
    env.insert(QStringLiteral("XDG_CACHE_HOME"), root.filePath(QStringLiteral("xdg-cache")));
    env.insert(QStringLiteral("XDG_CONFIG_HOME"), root.filePath(QStringLiteral("xdg-config")));
    env.insert(QStringLiteral("MUZAITEN_STATE_ROOT"), stateRoot);
    env.insert(QStringLiteral("MUZAITEN_DEMO_SILENT_AUDIO"), QStringLiteral("1"));
    env.insert(QStringLiteral("MUZAITEN_AUDIO_SINK"), QStringLiteral("fakesink"));
    env.insert(QStringLiteral("MUZAITEN_TEST_DISABLE_LASTFM_CREDENTIALS"), QStringLiteral("1"));
    env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
    env.insert(QStringLiteral("GIO_USE_VFS"), QStringLiteral("local"));

    // Launch isolated headless runtime under a private D-Bus session.
    QProcess runtime;
    QString program = runtimeBin;
    QStringList runtimeArgs{QStringLiteral("--state-root"), stateRoot};
    const QString dbusSession = QStandardPaths::findExecutable(QStringLiteral("dbus-run-session"));
    if (!inIsolatedTestSession() && !dbusSession.isEmpty()) {
        runtimeArgs.prepend(runtimeBin);
        runtimeArgs.prepend(QStringLiteral("--"));
        program = dbusSession;
    }
    runtime.setProcessEnvironment(env);
    runtime.setProcessChannelMode(QProcess::MergedChannels);
    runtime.start(program, runtimeArgs);
    QVERIFY2(runtime.waitForStarted(5000), qPrintable(runtime.errorString()));

    auto stopRuntime = qScopeGuard([&] {
        if (runtime.state() != QProcess::NotRunning) {
            (void)runCli(cliBin, env, {QStringLiteral("--state-root"), stateRoot, QStringLiteral("--json"),
                                       QStringLiteral("runtime"), QStringLiteral("stop"), QStringLiteral("--wait")}, 10000);
            if (!runtime.waitForFinished(5000)) {
                runtime.kill();
                runtime.waitForFinished(2000);
            }
        }
    });

    auto cli = [&](const QStringList &subArgs, bool json = true) {
        QStringList full{QStringLiteral("--state-root"), stateRoot};
        if (json) full.append(QStringLiteral("--json"));
        full.append(subArgs);
        return runCli(cliBin, env, full);
    };

    // Wait for runtime readiness.
    QVERIFY2(QTest::qWaitFor([&] {
        if (runtime.state() != QProcess::Running) return false;
        const auto res = cli({QStringLiteral("runtime"), QStringLiteral("status")});
        return res.exitCode == 0 && res.jsonValid
            && res.json.value(QStringLiteral("ok")).toBool()
            && res.json.value(QStringLiteral("startup_complete")).toBool();
    }, 15000), qPrintable(QString::fromUtf8(runtime.readAllStandardOutput())));

    // 1. `extensions list` (JSON and plain text) lists both extensions without starting them.
    const auto listedJson = cli({QStringLiteral("extensions"), QStringLiteral("list")});
    QCOMPARE(listedJson.exitCode, 0);
    QVERIFY(listedJson.jsonValid && listedJson.json.value(QStringLiteral("ok")).toBool());
    const auto listedExts = listedJson.json.value(QStringLiteral("extensions")).toArray();
    QCOMPARE(listedExts.size(), 2);
    for (const auto &entry : listedExts) {
        QCOMPARE(entry.toObject().value(QStringLiteral("state")).toString(), QStringLiteral("disabled"));
    }
    const auto listedPlain = cli({QStringLiteral("extensions"), QStringLiteral("list")}, false);
    QCOMPARE(listedPlain.exitCode, 0);
    QVERIFY(listedPlain.stdoutText.contains(backlogId));
    QVERIFY(listedPlain.stdoutText.contains(connId));
    QVERIFY(!QFileInfo::exists(QDir(stateRoot).filePath(QStringLiteral("state/extensions/") + backlogId)));
    QVERIFY(!QFileInfo::exists(QDir(stateRoot).filePath(QStringLiteral("state/extensions/") + connId)));

    // 2. `extensions disable --acknowledge-backlog`: produce a real unacked report via play-extension.
    const auto enabledBacklog = cli({QStringLiteral("extensions"), QStringLiteral("enable"), backlogId});
    QCOMPARE(enabledBacklog.exitCode, 0);
    QVERIFY(enabledBacklog.jsonValid && enabledBacklog.json.value(QStringLiteral("ok")).toBool());

    const auto played = cli({QStringLiteral("play-extension"), backlogId, QStringLiteral("fixture")});
    QCOMPARE(played.exitCode, 0);
    QVERIFY(played.jsonValid && played.json.value(QStringLiteral("ok")).toBool());

    auto extensionStatus = [&](const QString &id) -> QJsonObject {
        const auto res = cli({QStringLiteral("extensions"), QStringLiteral("status"), id});
        if (res.exitCode != 0 || !res.jsonValid) return {};
        const auto arr = res.json.value(QStringLiteral("extensions")).toArray();
        return arr.isEmpty() ? QJsonObject{} : arr.first().toObject();
    };

    QVERIFY(QTest::qWaitFor([&] {
        return extensionStatus(backlogId).value(QStringLiteral("outbox_backlog")).toInteger() >= 1;
    }, 10000));
    const qint64 backlogBeforeDisable = extensionStatus(backlogId).value(QStringLiteral("outbox_backlog")).toInteger();
    QVERIFY(backlogBeforeDisable >= 1);

    // Disable without --acknowledge-backlog is refused and keeps the extension enabled.
    const auto refusedDisable = cli({QStringLiteral("extensions"), QStringLiteral("disable"), backlogId});
    QVERIFY(refusedDisable.exitCode != 0);
    QVERIFY(extensionStatus(backlogId).value(QStringLiteral("state")).toString() != QStringLiteral("disabled"));

    // Disable with --acknowledge-backlog succeeds and retains the pending backlog.
    const auto ackedDisable = cli({QStringLiteral("extensions"), QStringLiteral("disable"),
                                   backlogId, QStringLiteral("--acknowledge-backlog")});
    QCOMPARE(ackedDisable.exitCode, 0);
    QVERIFY(ackedDisable.jsonValid && ackedDisable.json.value(QStringLiteral("ok")).toBool());
    const auto afterDisable = extensionStatus(backlogId);
    QCOMPARE(afterDisable.value(QStringLiteral("state")).toString(), QStringLiteral("disabled"));
    QVERIFY(afterDisable.value(QStringLiteral("outbox_backlog")).toInteger() >= backlogBeforeDisable);

    // 3. `extensions remove-connection`: connect, verify stale-generation refusal, then retire.
    const auto enabledConn = cli({QStringLiteral("extensions"), QStringLiteral("enable"), connId});
    QCOMPARE(enabledConn.exitCode, 0);
    const auto connected = cli({QStringLiteral("extensions"), QStringLiteral("connect"), connId});
    QCOMPARE(connected.exitCode, 0);

    QString activeConnId;
    qint64 activeGen = 0;
    QVERIFY(QTest::qWaitFor([&] {
        const auto conns = extensionStatus(connId).value(QStringLiteral("connections")).toArray();
        for (const auto &c : conns) {
            const auto obj = c.toObject();
            if (!obj.value(QStringLiteral("retired")).toBool() && obj.value(QStringLiteral("connected")).toBool()) {
                activeConnId = obj.value(QStringLiteral("connection")).toString();
                activeGen = obj.value(QStringLiteral("generation")).toInteger();
                return !activeConnId.isEmpty() && activeGen > 0;
            }
        }
        return false;
    }, 10000));

    // Wrong generation is refused and leaves the connection active.
    const auto wrongGen = cli({QStringLiteral("extensions"), QStringLiteral("remove-connection"),
                               connId, activeConnId, QString::number(activeGen + 99)});
    QVERIFY(wrongGen.exitCode != 0);

    // Matching connection and generation retires the association.
    const auto removed = cli({QStringLiteral("extensions"), QStringLiteral("remove-connection"),
                              connId, activeConnId, QString::number(activeGen)});
    QCOMPARE(removed.exitCode, 0);
    QVERIFY(removed.jsonValid && removed.json.value(QStringLiteral("ok")).toBool());

    QVERIFY(QTest::qWaitFor([&] {
        const auto conns = extensionStatus(connId).value(QStringLiteral("connections")).toArray();
        bool sawRetired = false;
        for (const auto &c : conns) {
            const auto obj = c.toObject();
            if (!obj.value(QStringLiteral("retired")).toBool()) return false;
            if (obj.value(QStringLiteral("connection")).toString() == activeConnId) sawRetired = true;
        }
        return sawRetired;
    }, 10000));

    // Cleanly stop the runtime and verify exit 0.
    const auto stopped = cli({QStringLiteral("runtime"), QStringLiteral("stop"), QStringLiteral("--wait")});
    QCOMPARE(stopped.exitCode, 0);
    QVERIFY(runtime.waitForFinished(5000));
    QCOMPARE(runtime.exitCode(), 0);
}

QTEST_GUILESS_MAIN(ExtensionFaultModesTest)
#include "test_extension_fault_modes.moc"
