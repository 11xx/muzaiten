#include "ipc/IpcSocket.h"
#include "ipc/RuntimeIpcClient.h"

#include <QCoreApplication>
#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QVector>

#include <cmath>
#include <optional>
#include <sys/stat.h>

namespace {

bool writeSilentWav(const QString &path, int durationMs = 4000)
{
    constexpr quint32 sampleRate = 8000;
    constexpr quint16 channels = 1;
    constexpr quint16 bitsPerSample = 16;
    const quint32 sampleCount = sampleRate * static_cast<quint32>(durationMs) / 1000;
    const quint32 dataBytes = sampleCount * channels * (bitsPerSample / 8);

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        return false;
    }
    QDataStream out(&file);
    out.setByteOrder(QDataStream::LittleEndian);
    out.writeRawData("RIFF", 4);
    out << quint32{36 + dataBytes};
    out.writeRawData("WAVEfmt ", 8);
    out << quint32{16} << quint16{1} << channels << sampleRate;
    out << quint32{sampleRate * channels * (bitsPerSample / 8)};
    out << quint16{channels * (bitsPerSample / 8)} << bitsPerSample;
    out.writeRawData("data", 4);
    out << dataBytes;
    const QByteArray silence(static_cast<qsizetype>(dataBytes), '\0');
    return file.write(silence) == silence.size();
}

QString runtimeBinaryPath()
{
    const QString fromEnv = qEnvironmentVariable("MUZAITEN_RUNTIME_BINARY").trimmed();
    if (!fromEnv.isEmpty() && QFileInfo::exists(fromEnv)) {
        return fromEnv;
    }
    const QString adjacent = QDir(QCoreApplication::applicationDirPath())
        .filePath(QStringLiteral("../muzaiten-runtime"));
    if (QFileInfo::exists(adjacent)) {
        return QDir::cleanPath(QFileInfo(adjacent).absoluteFilePath());
    }
    return {};
}

bool inIsolatedTestSession()
{
    return qEnvironmentVariable("HOME") == QLatin1String("/tmp/home")
        && qEnvironmentVariable("MUZAITEN_STATE_ROOT") == QLatin1String("/tmp/profile");
}

struct IsolatedRuntimeFixture {
    QTemporaryDir tempDir;
    QString homeDir;
    QString runDir;
    QString stateRoot;
    QString stateDir;
    QString socketPath;
    QByteArray prevRuntimeDir;
    bool hasPrevRuntimeDir = false;
    QProcess process;

    bool start(const QString &binary, const QStringList &extraArgs = {}, bool startupTiming = false)
    {
        if (!tempDir.isValid() || binary.isEmpty()) {
            return false;
        }
        const QDir root(tempDir.path());
        homeDir = root.filePath(QStringLiteral("home"));
        runDir = root.filePath(QStringLiteral("run"));
        stateRoot = root.filePath(QStringLiteral("profile"));
        stateDir = QDir(stateRoot).filePath(QStringLiteral("state"));
        for (const QString &dir : {homeDir, runDir, stateRoot,
                                   root.filePath(QStringLiteral("xdg-data")),
                                   root.filePath(QStringLiteral("xdg-state")),
                                   root.filePath(QStringLiteral("xdg-cache")),
                                   root.filePath(QStringLiteral("xdg-config"))}) {
            if (!QDir().mkpath(dir)) {
                return false;
            }
        }
        ::chmod(QFile::encodeName(runDir).constData(), 0700);

        hasPrevRuntimeDir = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        prevRuntimeDir = qgetenv("XDG_RUNTIME_DIR");
        qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runDir));
        socketPath = IpcSocket::serverPath(stateDir);

        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        const QStringList keys = env.keys();
        for (const QString &k : keys) {
            if (k.startsWith(QLatin1String("MUZAITEN_")) || k.startsWith(QLatin1String("XDG_"))
                || k == QLatin1String("HOME")) {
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
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));
        if (startupTiming) {
            env.insert(QStringLiteral("MUZAITEN_STARTUP_TIMING"), QStringLiteral("1"));
        }

        QString program = binary;
        QStringList args{QStringLiteral("--state-root"), stateRoot};
        args.append(extraArgs);
        const QString dbusSession = QStandardPaths::findExecutable(QStringLiteral("dbus-run-session"));
        if (!inIsolatedTestSession() && !dbusSession.isEmpty()) {
            args.prepend(binary);
            args.prepend(QStringLiteral("--"));
            program = dbusSession;
        }

        process.setProcessEnvironment(env);
        process.setProcessChannelMode(QProcess::SeparateChannels);
        process.start(program, args);
        return process.waitForStarted(5000);
    }

    bool waitReady(int timeoutMs = 15000)
    {
        return QTest::qWaitFor([this] {
            if (process.state() != QProcess::Running) {
                return false;
            }
            if (!QFileInfo::exists(socketPath)) {
                return false;
            }
            RuntimeIpcClient probe;
            RuntimeIpcClient::Options opts;
            opts.clientId = QStringLiteral("readiness-probe");
            opts.autoSubscribe = false;
            probe.setOptions(opts);
            std::optional<QJsonObject> info;
            probe.connectToRuntime(stateDir);
            if (!QTest::qWaitFor([&] { return probe.isReady() || probe.state() == RuntimeIpcClient::State::Disconnected; }, 1000)) {
                return false;
            }
            if (!probe.isReady()) {
                return false;
            }
            probe.requestRuntimeInfo([&](const QJsonObject &reply) { info = reply; });
            if (!QTest::qWaitFor([&] { return info.has_value(); }, 1000)) {
                return false;
            }
            probe.disconnectFromRuntime();
            return info->value(QStringLiteral("ok")).toBool()
                && info->value(QStringLiteral("startup_complete")).toBool();
        }, timeoutMs);
    }

    void stop()
    {
        if (process.state() != QProcess::NotRunning) {
            process.terminate();
            if (!process.waitForFinished(5000)) {
                process.kill();
                process.waitForFinished(5000);
            }
        }
        if (hasPrevRuntimeDir) {
            qputenv("XDG_RUNTIME_DIR", prevRuntimeDir);
        } else {
            qunsetenv("XDG_RUNTIME_DIR");
        }
    }

    ~IsolatedRuntimeFixture()
    {
        stop();
    }
};

std::optional<QJsonObject> waitCommand(RuntimeIpcClient &client,
                                       const QString &command,
                                       const QJsonObject &args = {},
                                       int timeoutMs = 5000)
{
    std::optional<QJsonObject> out;
    if (!client.sendCommand(command, args, [&](const QJsonObject &reply) { out = reply; })) {
        (void)QTest::qWaitFor([&] { return out.has_value(); }, 500);
        return out;
    }
    (void)QTest::qWaitFor([&] { return out.has_value(); }, timeoutMs);
    return out;
}

} // namespace

class RuntimeIpcClientTest final : public QObject {
    Q_OBJECT

private slots:
    void connectHelloSubscribePipeliningAndSlicedViews()
    {
        const QString bin = runtimeBinaryPath();
        QVERIFY2(!bin.isEmpty(), "MUZAITEN_RUNTIME_BINARY not found");

        IsolatedRuntimeFixture fx;
        QVERIFY(fx.start(bin));
        QVERIFY2(fx.waitReady(), qPrintable(QString::fromUtf8(fx.process.readAllStandardError())));

        const QString wav = QDir(fx.tempDir.path()).filePath(QStringLiteral("tone.wav"));
        QVERIFY(writeSilentWav(wav, 4000));

        RuntimeIpcClient::Options opts;
        opts.clientId = QStringLiteral("qt-client-main");
        opts.actorId = QStringLiteral("actor-main");
        opts.accessTier = muzaiten::AccessTier::Administrative;
        opts.autoSubscribe = true;
        opts.subscribeDomains = {QStringLiteral("queue"), QStringLiteral("playback"), QStringLiteral("milestones")};
        RuntimeIpcClient client(opts);

        QVector<QJsonObject> events;
        connect(&client, &RuntimeIpcClient::eventReceived, this, [&](const QJsonObject &ev) {
            events.append(ev);
        });

        // Queue a command before ready to verify queued-during-handshake flushing.
        std::optional<QJsonObject> earlyInfo;
        client.connectToRuntime(fx.stateDir);
        QVERIFY(client.requestRuntimeInfo([&](const QJsonObject &reply) { earlyInfo = reply; }));

        QTRY_VERIFY_WITH_TIMEOUT(client.isReady(), 5000);
        QVERIFY(client.isSubscribed());
        QCOMPARE(client.clientId(), QStringLiteral("qt-client-main"));
        QCOMPARE(client.actorId(), QStringLiteral("actor-main"));
        QVERIFY(client.incarnation() >= 1);

        QTRY_VERIFY_WITH_TIMEOUT(earlyInfo.has_value(), 5000);
        QVERIFY(earlyInfo->value(QStringLiteral("ok")).toBool());
        QVERIFY(earlyInfo->value(QStringLiteral("headless")).toBool());
        QVERIFY(earlyInfo->value(QStringLiteral("startup_complete")).toBool());

        // Pipelined multi-command batch: 5 x 50 tracks (= 250 rows) + jump to 125.
        QVector<QJsonObject> pipelinedReplies;
        constexpr int kBatches = 5;
        constexpr int kBatchSize = 50;
        for (int b = 0; b < kBatches; ++b) {
            QJsonArray batch;
            for (int i = 0; i < kBatchSize; ++i) {
                const int idx = b * kBatchSize + i;
                batch.append(QJsonObject{
                    {QStringLiteral("path"), wav},
                    {QStringLiteral("title"), QStringLiteral("Track-%1").arg(idx, 3, 10, QLatin1Char('0'))},
                    {QStringLiteral("artist"), QStringLiteral("ClientArtist")},
                    {QStringLiteral("duration_ms"), 4000},
                });
            }
            QVERIFY(client.sendCommand(QStringLiteral("queue-append"),
                                       {{QStringLiteral("tracks"), batch}},
                                       [&](const QJsonObject &reply) { pipelinedReplies.append(reply); }));
        }
        QVERIFY(client.sendCommand(QStringLiteral("queue-jump"),
                                   {{QStringLiteral("index"), 125}},
                                   [&](const QJsonObject &reply) { pipelinedReplies.append(reply); }));

        QTRY_COMPARE_WITH_TIMEOUT(pipelinedReplies.size(), kBatches + 1, 10000);
        for (const QJsonObject &r : pipelinedReplies) {
            QVERIFY2(r.value(QStringLiteral("ok")).toBool(),
                     qPrintable(QString::fromUtf8(QJsonDocument(r).toJson(QJsonDocument::Compact))));
        }

        // Verify server push events arrived separately without corrupting FIFO replies.
        QTRY_VERIFY_WITH_TIMEOUT(!events.isEmpty(), 5000);
        bool sawQueueDelta = false;
        for (const QJsonObject &ev : events) {
            QVERIFY(!ev.contains(QStringLiteral("ok")));
            if (ev.value(QStringLiteral("type")).toString() == QLatin1String("delta")
                && ev.value(QStringLiteral("actor_id")).toString() == QLatin1String("actor-main")) {
                sawQueueDelta = true;
            }
        }
        QVERIFY(sawQueueDelta);

        // Sliced queue by offset + limit.
        std::optional<QJsonObject> sliceReply;
        QVERIFY(client.requestQueueSlice(10, 20, /*aroundCurrent=*/false,
                                         [&](const QJsonObject &r) { sliceReply = r; }));
        QTRY_VERIFY_WITH_TIMEOUT(sliceReply.has_value(), 5000);
        QVERIFY(sliceReply->value(QStringLiteral("ok")).toBool());
        QVERIFY(sliceReply->value(QStringLiteral("sliced")).toBool());
        QCOMPARE(sliceReply->value(QStringLiteral("total_count")).toInt(), 250);
        QCOMPARE(sliceReply->value(QStringLiteral("offset")).toInt(), 10);
        QCOMPARE(sliceReply->value(QStringLiteral("limit")).toInt(), 20);
        QVERIFY(sliceReply->value(QStringLiteral("has_more")).toBool());
        const QJsonArray sliceTracks = sliceReply->value(QStringLiteral("tracks")).toArray();
        QCOMPARE(sliceTracks.size(), 20);
        QCOMPARE(sliceTracks.first().toObject().value(QStringLiteral("index")).toInt(), 10);
        QCOMPARE(sliceTracks.first().toObject().value(QStringLiteral("title")).toString(), QStringLiteral("Track-010"));
        QCOMPARE(sliceTracks.last().toObject().value(QStringLiteral("index")).toInt(), 29);

        // Sliced queue around_current=true (current index = 125 -> offset 115..134).
        std::optional<QJsonObject> aroundReply;
        QVERIFY(client.requestQueueSlice(0, 20, /*aroundCurrent=*/true,
                                         [&](const QJsonObject &r) { aroundReply = r; }));
        QTRY_VERIFY_WITH_TIMEOUT(aroundReply.has_value(), 5000);
        QVERIFY(aroundReply->value(QStringLiteral("ok")).toBool());
        QVERIFY(aroundReply->value(QStringLiteral("sliced")).toBool());
        QCOMPARE(aroundReply->value(QStringLiteral("offset")).toInt(), 115);
        QCOMPARE(aroundReply->value(QStringLiteral("index")).toInt(), 125);
        QCOMPARE(aroundReply->value(QStringLiteral("tracks")).toArray().size(), 20);

        // Sliced sync around_current=true.
        std::optional<QJsonObject> syncReply;
        QVERIFY(client.requestSyncSlice(0, 20, /*aroundCurrent=*/true,
                                        [&](const QJsonObject &r) { syncReply = r; }));
        QTRY_VERIFY_WITH_TIMEOUT(syncReply.has_value(), 5000);
        QVERIFY(syncReply->value(QStringLiteral("ok")).toBool());
        QVERIFY(syncReply->value(QStringLiteral("rebased")).toBool());
        QVERIFY(syncReply->value(QStringLiteral("sliced")).toBool());
        QVERIFY(syncReply->value(QStringLiteral("status")).isObject());
        QCOMPARE(syncReply->value(QStringLiteral("tracks")).toArray().size(), 20);

        // Explicit revision ack.
        const quint64 revToAck = client.lastSeenRevision();
        QVERIFY(revToAck > 0);
        std::optional<QJsonObject> ackReply;
        QVERIFY(client.acknowledgeRevision(revToAck, [&](const QJsonObject &r) { ackReply = r; }));
        QTRY_VERIFY_WITH_TIMEOUT(ackReply.has_value(), 5000);
        QVERIFY(ackReply->value(QStringLiteral("ok")).toBool());
        QCOMPARE(ackReply->value(QStringLiteral("rebase_required")).toBool(true), false);
        QVERIFY(client.lastAcknowledgedRevision() >= revToAck);

        // Clean admin shutdown with wait=true.
        std::optional<QJsonObject> shutdownReply;
        QVERIFY(client.requestRuntimeShutdown(/*wait=*/true, [&](const QJsonObject &r) { shutdownReply = r; }));
        QTRY_VERIFY_WITH_TIMEOUT(shutdownReply.has_value(), 10000);
        QVERIFY(shutdownReply->value(QStringLiteral("ok")).toBool());
        QVERIFY(shutdownReply->value(QStringLiteral("drained")).toBool());
        QVERIFY(shutdownReply->value(QStringLiteral("clean")).toBool());
        if (fx.process.state() != QProcess::NotRunning) {
            QVERIFY(fx.process.waitForFinished(10000));
        }
        QCOMPARE(fx.process.exitStatus(), QProcess::NormalExit);
        QCOMPARE(fx.process.exitCode(), 0);
    }

    void disconnectReconnectPreservesI12ActorUndoContinuity()
    {
        const QString bin = runtimeBinaryPath();
        QVERIFY2(!bin.isEmpty(), "MUZAITEN_RUNTIME_BINARY not found");

        IsolatedRuntimeFixture fx;
        QVERIFY(fx.start(bin));
        QVERIFY(fx.waitReady());

        const QString wav = QDir(fx.tempDir.path()).filePath(QStringLiteral("undo.wav"));
        QVERIFY(writeSilentWav(wav, 3000));

        RuntimeIpcClient::Options optsA;
        optsA.clientId = QStringLiteral("shell-alpha");
        optsA.actorId = QStringLiteral("actor-alpha");
        optsA.accessTier = muzaiten::AccessTier::Interactive;
        RuntimeIpcClient clientA(optsA);

        RuntimeIpcClient::Options optsB;
        optsB.clientId = QStringLiteral("shell-beta");
        optsB.actorId = QStringLiteral("actor-beta");
        optsB.accessTier = muzaiten::AccessTier::Interactive;
        RuntimeIpcClient clientB(optsB);

        QVector<QJsonObject> eventsB;
        connect(&clientB, &RuntimeIpcClient::eventReceived, this, [&](const QJsonObject &ev) {
            eventsB.append(ev);
        });

        clientA.connectToRuntime(fx.stateDir);
        clientB.connectToRuntime(fx.stateDir);
        QTRY_VERIFY_WITH_TIMEOUT(clientA.isReady() && clientB.isReady(), 5000);

        // Non-admin tier must be refused on runtime-shutdown.
        std::optional<QJsonObject> refusedShutdown;
        QVERIFY(clientA.requestRuntimeShutdown(false, [&](const QJsonObject &r) { refusedShutdown = r; }));
        QTRY_VERIFY_WITH_TIMEOUT(refusedShutdown.has_value(), 5000);
        QCOMPARE(refusedShutdown->value(QStringLiteral("ok")).toBool(true), false);
        QCOMPARE(refusedShutdown->value(QStringLiteral("code")).toString(), QStringLiteral("unauthorized-tier"));

        // Seed base track, then clientA appends AlphaSong and clientB appends BetaSong.
        const auto addA = waitCommand(clientA, QStringLiteral("queue-append"), {{QStringLiteral("tracks"), QJsonArray{
            QJsonObject{{QStringLiteral("path"), wav}, {QStringLiteral("title"), QStringLiteral("AlphaSong")}, {QStringLiteral("duration_ms"), 3000}}
        }}});
        QVERIFY(addA && addA->value(QStringLiteral("ok")).toBool());

        const auto addB = waitCommand(clientB, QStringLiteral("queue-append"), {{QStringLiteral("tracks"), QJsonArray{
            QJsonObject{{QStringLiteral("path"), wav}, {QStringLiteral("title"), QStringLiteral("BetaSong")}, {QStringLiteral("duration_ms"), 3000}}
        }}});
        QVERIFY(addB && addB->value(QStringLiteral("ok")).toBool());

        QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(eventsB, [](const QJsonObject &ev) {
            return ev.value(QStringLiteral("type")).toString() == QLatin1String("delta")
                && ev.value(QStringLiteral("actor_id")).toString() == QLatin1String("actor-alpha");
        }), 5000);

        // Disconnect clientA completely, then reconnect preserving persistent (client_id, actor_id).
        QSignalSpy disconnectedSpy(&clientA, &RuntimeIpcClient::disconnected);
        clientA.disconnectFromRuntime();
        QCOMPARE(clientA.state(), RuntimeIpcClient::State::Disconnected);
        QCOMPARE(disconnectedSpy.count(), 1);
        QCOMPARE(clientA.clientId(), QStringLiteral("shell-alpha"));
        QCOMPARE(clientA.actorId(), QStringLiteral("actor-alpha"));

        QVERIFY(clientA.reconnect());
        QTRY_VERIFY_WITH_TIMEOUT(clientA.isReady(), 5000);
        QCOMPARE(clientA.clientId(), QStringLiteral("shell-alpha"));
        QCOMPARE(clientA.actorId(), QStringLiteral("actor-alpha"));
        QVERIFY(clientA.isSubscribed());

        // Reconnected clientA undoes ONLY its own edit (AlphaSong), leaving BetaSong intact (I12).
        const auto undoA = waitCommand(clientA, QStringLiteral("queue-undo"));
        QVERIFY(undoA && undoA->value(QStringLiteral("ok")).toBool());
        QVERIFY(undoA->value(QStringLiteral("applied")).toBool());

        std::optional<QJsonObject> afterUndoA;
        QVERIFY(clientB.requestQueueSlice(0, 50, false, [&](const QJsonObject &r) { afterUndoA = r; }));
        QTRY_VERIFY_WITH_TIMEOUT(afterUndoA.has_value(), 5000);
        const QJsonArray remainingA = afterUndoA->value(QStringLiteral("tracks")).toArray();
        QCOMPARE(remainingA.size(), 1);
        QCOMPARE(remainingA.first().toObject().value(QStringLiteral("title")).toString(), QStringLiteral("BetaSong"));

        // clientB undoes its own edit (BetaSong).
        const auto undoB = waitCommand(clientB, QStringLiteral("queue-undo"));
        QVERIFY(undoB && undoB->value(QStringLiteral("ok")).toBool());
        QVERIFY(undoB->value(QStringLiteral("applied")).toBool());

        std::optional<QJsonObject> afterUndoB;
        QVERIFY(clientA.requestQueueSlice(0, 50, false, [&](const QJsonObject &r) { afterUndoB = r; }));
        QTRY_VERIFY_WITH_TIMEOUT(afterUndoB.has_value(), 5000);
        QCOMPARE(afterUndoB->value(QStringLiteral("total_count")).toInt(), 0);
    }

    void rebaseRequiredTriggersAutomaticSlicedSyncRecovery()
    {
        const QString bin = runtimeBinaryPath();
        QVERIFY2(!bin.isEmpty(), "MUZAITEN_RUNTIME_BINARY not found");

        IsolatedRuntimeFixture fx;
        QVERIFY(fx.start(bin));
        QVERIFY(fx.waitReady());

        const QString wav = QDir(fx.tempDir.path()).filePath(QStringLiteral("rebase.wav"));
        QVERIFY(writeSilentWav(wav, 2000));

        RuntimeIpcClient::Options writerOpts;
        writerOpts.clientId = QStringLiteral("writer-cli");
        writerOpts.accessTier = muzaiten::AccessTier::Administrative;
        writerOpts.autoSubscribe = false;
        RuntimeIpcClient writer(writerOpts);

        RuntimeIpcClient::Options slowOpts;
        slowOpts.clientId = QStringLiteral("slow-subscriber");
        slowOpts.actorId = QStringLiteral("slow-subscriber");
        slowOpts.accessTier = muzaiten::AccessTier::Interactive;
        slowOpts.autoSubscribe = true;
        slowOpts.subscribeDomains = {QStringLiteral("queue"), QStringLiteral("playback"), QStringLiteral("milestones")};
        slowOpts.autoAckEvents = false;
        slowOpts.autoRebaseOnRequired = true;
        slowOpts.rebaseSliceLimit = 15;
        slowOpts.rebaseSliceAroundCurrent = true;
        RuntimeIpcClient slowClient(slowOpts);

        writer.connectToRuntime(fx.stateDir);
        slowClient.connectToRuntime(fx.stateDir);
        QTRY_VERIFY_WITH_TIMEOUT(writer.isReady() && slowClient.isReady(), 5000);

        // Seed 40 queue rows so the automatic rebase sync returns a 15-row slice.
        QJsonArray rows;
        for (int i = 0; i < 40; ++i) {
            rows.append(QJsonObject{
                {QStringLiteral("path"), wav},
                {QStringLiteral("title"), QStringLiteral("Rebase-%1").arg(i, 2, 10, QLatin1Char('0'))},
                {QStringLiteral("duration_ms"), 2000},
            });
        }
        const auto seeded = waitCommand(writer, QStringLiteral("queue-append"), {{QStringLiteral("tracks"), rows}});
        QVERIFY(seeded && seeded->value(QStringLiteral("ok")).toBool());

        QSignalSpy rebaseReqSpy(&slowClient, &RuntimeIpcClient::rebaseRequired);
        std::optional<QJsonObject> rebasedSync;
        connect(&slowClient, &RuntimeIpcClient::rebased, this, [&](const QJsonObject &reply) {
            rebasedSync = reply;
        });

        // Drive enough mutations without acks to exceed the server's configured max_delta_backlog.
        const auto diag = waitCommand(writer, QStringLiteral("ipc-diagnostics"));
        QVERIFY(diag && diag->value(QStringLiteral("ok")).toBool());
        const int maxBacklog = diag->value(QStringLiteral("ipc")).toObject()
            .value(QStringLiteral("limits")).toObject()
            .value(QStringLiteral("max_delta_backlog")).toInt(64);
        const int mutationBurst = std::max(45, maxBacklog);
        int completedWrites = 0;
        for (int i = 0; i < mutationBurst; ++i) {
            QVERIFY(writer.sendCommand(QStringLiteral("volume"),
                                       {{QStringLiteral("percent"), 20 + (i % 60)}},
                                       [&](const QJsonObject &r) {
                                           if (r.value(QStringLiteral("ok")).toBool()) {
                                               ++completedWrites;
                                           }
                                       }));
        }
        QTRY_COMPARE_WITH_TIMEOUT(completedWrites, mutationBurst, 15000);

        // Slow client must emit rebaseRequired AND automatically recover via sliced sync.
        QTRY_VERIFY_WITH_TIMEOUT(rebaseReqSpy.count() >= 1, 10000);
        QTRY_VERIFY_WITH_TIMEOUT(rebasedSync.has_value(), 10000);
        QVERIFY(rebasedSync->value(QStringLiteral("ok")).toBool());
        QVERIFY(rebasedSync->value(QStringLiteral("rebased")).toBool());
        QCOMPARE(rebasedSync->value(QStringLiteral("rebase_required")).toBool(true), false);
        QVERIFY(rebasedSync->value(QStringLiteral("dropped_deltas")).toInteger(0) >= 1);
        QVERIFY(rebasedSync->value(QStringLiteral("sliced")).toBool());
        QCOMPARE(rebasedSync->value(QStringLiteral("total_count")).toInt(), 40);
        QCOMPARE(rebasedSync->value(QStringLiteral("limit")).toInt(), 15);
        QCOMPARE(rebasedSync->value(QStringLiteral("tracks")).toArray().size(), 15);

        // Confirm live events resume flowing cleanly after automatic rebase recovery.
        QVector<QJsonObject> postRebaseEvents;
        connect(&slowClient, &RuntimeIpcClient::eventReceived, this, [&](const QJsonObject &ev) {
            postRebaseEvents.append(ev);
        });
        const auto postMut = waitCommand(writer, QStringLiteral("volume"), {{QStringLiteral("percent"), 77}});
        QVERIFY(postMut && postMut->value(QStringLiteral("ok")).toBool());
        const quint64 targetWm = static_cast<quint64>(postMut->value(QStringLiteral("effect_watermark")).toInteger(0));
        QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(postRebaseEvents, [targetWm](const QJsonObject &ev) {
            return ev.value(QStringLiteral("type")).toString() == QLatin1String("delta")
                && static_cast<quint64>(ev.value(QStringLiteral("revision")).toInteger(0)) >= targetWm;
        }), 5000);
    }

    void lazyGStreamerDefersInitUntilFirstPlayback()
    {
        const QString bin = runtimeBinaryPath();
        QVERIFY2(!bin.isEmpty(), "MUZAITEN_RUNTIME_BINARY not found");

        // 1. Verify --startup-probe reaches runtime_ready WITHOUT gst_init_start or runtime_gst_wait.
        {
            IsolatedRuntimeFixture probeFx;
            QVERIFY(probeFx.start(bin, {QStringLiteral("--startup-probe")}, /*startupTiming=*/true));
            QVERIFY2(probeFx.process.waitForFinished(30000),
                     qPrintable(QString::fromUtf8(probeFx.process.readAllStandardError())));
            QCOMPARE(probeFx.process.exitCode(), 0);
            const QJsonDocument doc = QJsonDocument::fromJson(probeFx.process.readAllStandardOutput().trimmed());
            QVERIFY(doc.isObject());
            const QJsonObject report = doc.object();
            QVERIFY(report.value(QStringLiteral("ok")).toBool());
            bool sawRuntimeReady = false;
            bool sawGstInit = false;
            bool sawGstWait = false;
            for (const QJsonValue &v : report.value(QStringLiteral("phases")).toArray()) {
                const QString phase = v.toObject().value(QStringLiteral("phase")).toString();
                if (phase == QLatin1String("runtime_ready")) sawRuntimeReady = true;
                if (phase == QLatin1String("gst_init_start") || phase == QLatin1String("gst_init_done")) sawGstInit = true;
                if (phase == QLatin1String("runtime_gst_wait")) sawGstWait = true;
            }
            QVERIFY(sawRuntimeReady);
            QVERIFY2(!sawGstWait, "Headless runtime must not block startup on GStreamerInit");
            QVERIFY2(!sawGstInit, "Cold headless startup must not run gst_init before playback");
        }

        // 2. Verify first playback lazily initializes GStreamer and reaches playing state.
        IsolatedRuntimeFixture fx;
        QVERIFY(fx.start(bin));
        QVERIFY(fx.waitReady());

        const QString wav = QDir(fx.tempDir.path()).filePath(QStringLiteral("lazy-play.wav"));
        QVERIFY(writeSilentWav(wav, 6000));

        RuntimeIpcClient::Options opts;
        opts.clientId = QStringLiteral("lazy-play-client");
        opts.accessTier = muzaiten::AccessTier::Administrative;
        RuntimeIpcClient client(opts);
        client.connectToRuntime(fx.stateDir);
        QTRY_VERIFY_WITH_TIMEOUT(client.isReady(), 5000);

        const auto playRep = waitCommand(client, QStringLiteral("play-file"), {{QStringLiteral("path"), wav}});
        QVERIFY(playRep && playRep->value(QStringLiteral("ok")).toBool());

        bool playing = false;
        QJsonObject lastStatus;
        for (int attempt = 0; attempt < 80; ++attempt) {
            const auto st = waitCommand(client, QStringLiteral("status"), {}, 2000);
            if (st) {
                lastStatus = *st;
                if (st->value(QStringLiteral("ok")).toBool()
                    && st->value(QStringLiteral("playback")).toObject()
                           .value(QStringLiteral("state")).toString() == QLatin1String("playing")) {
                    playing = true;
                    break;
                }
            }
            QTest::qWait(50);
        }
        QVERIFY2(playing, qPrintable(QString::fromUtf8(QJsonDocument(lastStatus).toJson(QJsonDocument::Compact))));
    }

    void repeatShuffleAndHeadlessRaiseSemantics()
    {
        const QString bin = runtimeBinaryPath();
        QVERIFY2(!bin.isEmpty(), "MUZAITEN_RUNTIME_BINARY not found");

        IsolatedRuntimeFixture fx;
        QVERIFY(fx.start(bin));
        QVERIFY(fx.waitReady());

        RuntimeIpcClient::Options adminOpts;
        adminOpts.clientId = QStringLiteral("repeat-shuffle-admin");
        adminOpts.accessTier = muzaiten::AccessTier::Administrative;
        adminOpts.autoSubscribe = true;
        adminOpts.autoAckEvents = true;
        RuntimeIpcClient admin(adminOpts);
        admin.connectToRuntime(fx.stateDir);
        QTRY_VERIFY_WITH_TIMEOUT(admin.isReady(), 5000);

        QVector<QJsonObject> events;
        connect(&admin, &RuntimeIpcClient::eventReceived, this, [&](const QJsonObject &ev) {
            events.append(ev);
        });

        // 1. Headless raise returns coded error headless-runtime instead of pretending a window was raised.
        const auto raiseRep = waitCommand(admin, QStringLiteral("raise"));
        QVERIFY(raiseRep.has_value());
        QCOMPARE(raiseRep->value(QStringLiteral("ok")).toBool(), false);
        QCOMPARE(raiseRep->value(QStringLiteral("code")).toString(), QStringLiteral("headless-runtime"));

        // 2. Valid repeat and shuffle modes update status and publish playback deltas.
        for (const QString &mode : {QStringLiteral("one"), QStringLiteral("all"), QStringLiteral("off")}) {
            std::optional<QJsonObject> rep;
            QVERIFY(admin.setRepeatMode(mode, [&](const QJsonObject &r) { rep = r; }));
            QTRY_VERIFY_WITH_TIMEOUT(rep.has_value(), 5000);
            QVERIFY(rep->value(QStringLiteral("ok")).toBool());
            QCOMPARE(rep->value(QStringLiteral("status")).toObject()
                         .value(QStringLiteral("playback")).toObject()
                         .value(QStringLiteral("repeat")).toString(),
                     mode);
        }
        for (const QString &mode : {QStringLiteral("queue"), QStringLiteral("library"), QStringLiteral("radio"), QStringLiteral("off")}) {
            std::optional<QJsonObject> rep;
            QVERIFY(admin.setShuffleMode(mode, [&](const QJsonObject &r) { rep = r; }));
            QTRY_VERIFY_WITH_TIMEOUT(rep.has_value(), 5000);
            QVERIFY(rep->value(QStringLiteral("ok")).toBool());
            QCOMPARE(rep->value(QStringLiteral("status")).toObject()
                         .value(QStringLiteral("playback")).toObject()
                         .value(QStringLiteral("shuffle")).toString(),
                     mode);
        }
        QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(events, [](const QJsonObject &ev) {
            return ev.value(QStringLiteral("type")).toString() == QLatin1String("delta")
                && ev.value(QStringLiteral("domain")).toString() == QLatin1String("playback");
        }), 5000);

        // 3. Invalid repeat and shuffle modes fail with coded error invalid-mode.
        {
            std::optional<QJsonObject> badRepeat;
            QVERIFY(admin.setRepeatMode(QStringLiteral("bogus"), [&](const QJsonObject &r) { badRepeat = r; }));
            QTRY_VERIFY_WITH_TIMEOUT(badRepeat.has_value(), 5000);
            QCOMPARE(badRepeat->value(QStringLiteral("ok")).toBool(), false);
            QCOMPARE(badRepeat->value(QStringLiteral("code")).toString(), QStringLiteral("invalid-mode"));

            std::optional<QJsonObject> badShuffle;
            QVERIFY(admin.setShuffleMode(QStringLiteral("bogus"), [&](const QJsonObject &r) { badShuffle = r; }));
            QTRY_VERIFY_WITH_TIMEOUT(badShuffle.has_value(), 5000);
            QCOMPARE(badShuffle->value(QStringLiteral("ok")).toBool(), false);
            QCOMPARE(badShuffle->value(QStringLiteral("code")).toString(), QStringLiteral("invalid-mode"));
        }

        // 4. Diagnostic-tier client is denied repeat and shuffle writes.
        RuntimeIpcClient::Options diagOpts;
        diagOpts.clientId = QStringLiteral("repeat-shuffle-diag");
        diagOpts.accessTier = muzaiten::AccessTier::Diagnostic;
        diagOpts.autoSubscribe = false;
        RuntimeIpcClient diag(diagOpts);
        diag.connectToRuntime(fx.stateDir);
        QTRY_VERIFY_WITH_TIMEOUT(diag.isReady(), 5000);

        std::optional<QJsonObject> deniedRepeat;
        QVERIFY(diag.setRepeatMode(QStringLiteral("one"), [&](const QJsonObject &r) { deniedRepeat = r; }));
        QTRY_VERIFY_WITH_TIMEOUT(deniedRepeat.has_value(), 5000);
        QCOMPARE(deniedRepeat->value(QStringLiteral("ok")).toBool(), false);
        QCOMPARE(deniedRepeat->value(QStringLiteral("code")).toString(), QStringLiteral("unauthorized-tier"));

        std::optional<QJsonObject> deniedShuffle;
        QVERIFY(diag.setShuffleMode(QStringLiteral("queue"), [&](const QJsonObject &r) { deniedShuffle = r; }));
        QTRY_VERIFY_WITH_TIMEOUT(deniedShuffle.has_value(), 5000);
        QCOMPARE(deniedShuffle->value(QStringLiteral("ok")).toBool(), false);
        QCOMPARE(deniedShuffle->value(QStringLiteral("code")).toString(), QStringLiteral("unauthorized-tier"));
    }
};

QTEST_GUILESS_MAIN(RuntimeIpcClientTest)
#include "test_runtime_ipc_client.moc"
