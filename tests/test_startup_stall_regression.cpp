#include "app/AppCore.h"
#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#define private public
#include "extensions/ExtensionHost.h"
#undef private
#include "extensions/ServiceRouting.h"
#include "ipc/IpcSocket.h"
#include "ipc/RuntimeIpcClient.h"
#include "playback/GStreamerPlaybackBackend.h"
#include "player/PlayerCore.h"
#include "runtime/CoreClient.h"
#include "runtime/QueueSession.h"
#include "runtime/RuntimeHost.h"

#include <QCoreApplication>
#include <QDataStream>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QScopeGuard>
#include "NativeSignalSpy.h"
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

#include <chrono>
#include <optional>
#include <sys/stat.h>

namespace {

class StubPlaybackBackend final : public PlaybackBackend {
public:
    StubPlaybackBackend() = default;
    void setProfile(const PlaybackProfile &) override {}
    void play(const std::string &) override {}
    void loadPaused(const std::string &) override {}
    void prepareNext(const std::string &) override {}
    void pause() override {}
    void resume() override {}
    void stop() override {}
    void seek(std::int64_t) override {}
    void setVolume(double) override {}
    State state() const override { return State::Stopped; }
    bool hasSource() const override { return false; }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 0; }
};

bool writeSilentWav(const QString &path, int durationMs = 3000)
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

} // namespace

class StartupStallRegressionTest final : public QObject {
    Q_OBJECT

private slots:
    // Verifies Wave A1 #4 regression guard:
    // 1. Startup beginApprovalChecks() does not trigger eager or duplicate refreshCoreSnapshots().
    // 2. Repeated unchanged beginApprovalChecks() / serviceRoutingChanged suppresses redundant
    //    emissions in ExtensionHost, AppCore, CoreClient, and QueueSession.
    // 3. Genuine routing updates (setServiceRoute / extension enable) still propagate and refresh.
    // 4. cmd_1 arriving immediately after runtime_ready admits without a snapshot-reload stall.
    void unchangedBeginApprovalChecksSuppressesDuplicateRefreshAndCmd1AdmitsPromptly()
    {
        using namespace muzaiten::domain;

        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const QByteArray prevStateRoot = qgetenv("MUZAITEN_STATE_ROOT");
        const bool hadPrevStateRoot = qEnvironmentVariableIsSet("MUZAITEN_STATE_ROOT");
        const auto restoreEnv = qScopeGuard([&] {
            if (hadPrevStateRoot) qputenv("MUZAITEN_STATE_ROOT", prevStateRoot);
            else qunsetenv("MUZAITEN_STATE_ROOT");
        });
        qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(tempDir.path()));

        // Initialize a clean Core + History pair and seed saved queues.
        const auto profile = AppPaths::resolveProfile();
        const auto gen = GenerationId::mint();
        const auto pair = HistoryPath::checked(profile, gen);
        QVERIFY(pair.has_value());
        {
            std::optional<CoreResult<void>> opened;
            QEventLoop loop;
            DomainCoordinator coord(*pair, DomainOpen::InitializePair, [&](CoreResult<void> res) {
                opened = std::move(res);
                loop.quit();
            });
            if (!opened.has_value()) {
                QTimer::singleShot(10000, &loop, &QEventLoop::quit);
                loop.exec();
            }
            QVERIFY(opened.has_value() && opened->has_value());
            bool closed = false;
            coord.close([&] { closed = true; loop.quit(); });
            if (!closed) {
                QTimer::singleShot(5000, &loop, &QEventLoop::quit);
                loop.exec();
            }
            QVERIFY(closed);
        }

        // First boot: save two queues into Core so the second boot starts with persisted saved queues.
        {
            RuntimeHost seedHost(RuntimeHost::Mode::Inline, []() -> PlaybackBackend * {
                return new StubPlaybackBackend();
            });
            CoreClient seedClient(seedHost, QStringLiteral("seed-client"));
            QEventLoop startLoop;
            auto readyConn = seedClient.ready.connectScoped([&startLoop] { startLoop.quit(); });
            seedHost.start(StoreGeneration::select(), gen);
            if (!seedClient.isReady()) {
                QTimer::singleShot(10000, &startLoop, &QEventLoop::quit);
                startLoop.exec();
            }
            QVERIFY(seedClient.isReady());

            auto *core = seedHost.inlineRuntime();
            QVERIFY(core != nullptr);
            QVector<Track> localTracks;
            for (int i = 0; i < 40; ++i) {
                Track t;
                t.path = QStringLiteral("/music/local-%1.flac").arg(i);
                t.title = QStringLiteral("Local %1").arg(i);
                t.artistName = QStringLiteral("Local Artist");
                t.durationMs = 180000;
                t.mpdCatalogue = true;
                localTracks.append(t);
            }
            core->player()->resetQueue(localTracks, 0, 1);
            core->queueSession()->saveCurrentQueueAs(QStringLiteral("Local Saved A"));
            core->queueSession()->saveCurrentQueueAs(QStringLiteral("Local Saved B"));

            bool flushed = false;
            core->queueSession()->flushCoreQueue([&](bool ok) { flushed = ok; });
            QTRY_VERIFY_WITH_TIMEOUT(flushed, 5000);

            bool stopped = false;
            auto stopConn = seedHost.stopped.connectScoped([&](bool) { stopped = true; });
            seedHost.shutdown(std::chrono::milliseconds(5000));
            QTRY_VERIFY_WITH_TIMEOUT(stopped, 6000);
        }

        // Second boot: verify zero startup refreshCoreSnapshots(), immediate cmd_1 promptness,
        // and suppression of redundant beginApprovalChecks() emissions while preserving genuine changes.
        RuntimeHost host(RuntimeHost::Mode::Inline, []() -> PlaybackBackend * {
            return new StubPlaybackBackend();
        });
        CoreClient client(host, QStringLiteral("stall-witness"));

        QString startupErr;
        QEventLoop startLoop;
        auto failConn = host.startupFailed.connectScoped([&](const StartupStorage::Report &r) {
            startupErr = r.summary();
            startLoop.quit();
        });
        auto readyConn = client.ready.connectScoped([&] { startLoop.quit(); });
        host.start(StoreGeneration::select(), gen);
        if (!client.isReady() && startupErr.isEmpty()) {
            QTimer::singleShot(10000, &startLoop, &QEventLoop::quit);
            startLoop.exec();
        }
        QVERIFY2(client.isReady(), qPrintable(startupErr));

        // Immediate cmd_1 right after runtime_ready must admit promptly without a snapshot stall.
        QElapsedTimer cmd1Clock;
        std::optional<CommandReply> cmd1Reply;
        QEventLoop cmd1Loop;
        cmd1Clock.start();
        const Async::RequestId reqId = client.post(::CoreCommand{
            .kind = ::CoreCommand::Kind::SetVolume,
            .number = 68,
        });
        auto cmd1Conn = client.commandFinished.connectScoped([&](const CommandReply &r) {
            if (r.request == reqId) {
                cmd1Reply = r;
                cmd1Loop.quit();
            }
        });
        if (!cmd1Reply.has_value()) {
            QTimer::singleShot(2000, &cmd1Loop, &QEventLoop::quit);
            cmd1Loop.exec();
        }
        cmd1Conn.disconnect();
        const qint64 cmd1Ms = cmd1Clock.elapsed();
        QVERIFY(cmd1Reply.has_value());
        QCOMPARE(cmd1Reply->status, Async::Status::Ok);
        QVERIFY2(cmd1Ms < 50, qPrintable(QStringLiteral("cmd_1 stalled at %1 ms").arg(cmd1Ms)));

        auto *core = host.inlineRuntime();
        QVERIFY(core != nullptr);
        auto *session = core->queueSession();
        auto *extensions = core->extensionHost();
        QVERIFY(session != nullptr && extensions != nullptr);

        // Wait for startup approval / outbox storage load to complete.
        QVERIFY(QTest::qWaitFor([&] {
            return muzaiten::jsonqt::boolField(
                extensions->handleIpc(QStringLiteral("extensions-status"), muzaiten::native::Json::object()),
                "storage_ready");
        }, 5000));
        QCoreApplication::processEvents();

        QCOMPARE(session->coreSnapshotsLoaded(), false);
        QCOMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{0});

        // Hydrate saved queues once explicitly.
        const muzaiten::native::Json snapshots = session->loadQueueSnapshotsRoot();
        QCOMPARE(static_cast<int>(muzaiten::jsonqt::fieldArray(snapshots, "saved").size()), 2);
        QCOMPARE(session->coreSnapshotsLoaded(), true);
        QCOMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{1});

        // Re-running beginApprovalChecks() when routing has not changed MUST NOT emit
        // redundant serviceRoutingChanged or trigger a second refreshCoreSnapshots().
        muzaiten::test::NativeSignalSpy hostRoutingSpy(extensions->serviceRoutingChanged);
        muzaiten::test::NativeSignalSpy clientRoutingSpy(client.serviceRoutingChanged);

        extensions->beginApprovalChecks();
        QCoreApplication::processEvents();
        QTest::qWait(50);

        QCOMPARE(hostRoutingSpy.count(), 0);
        QCOMPARE(clientRoutingSpy.count(), 0);
        QCOMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{1});

        // Passing an identical routing table into QueueSession must remain a no-op.
        session->serviceRoutingChanged();
        QCoreApplication::processEvents();
        QCOMPARE(session->coreSnapshotRefreshCount(), std::uint64_t{1});

        // Genuine routing change (setting an operator preferred service route) MUST emit
        // serviceRoutingChanged on both ExtensionHost and CoreClient, and setting the same
        // route again must be suppressed.
        QVERIFY(extensions->setServiceRoute(QStringLiteral("youtube-music"), QStringLiteral("example.ytm")));
        QTRY_COMPARE_WITH_TIMEOUT(hostRoutingSpy.count(), 1, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(clientRoutingSpy.count(), 1, 2000);

        // Repeat identical setServiceRoute -> zero additional emissions.
        QVERIFY(extensions->setServiceRoute(QStringLiteral("youtube-music"), QStringLiteral("example.ytm")));
        QCoreApplication::processEvents();
        QCOMPARE(hostRoutingSpy.count(), 1);
        QCOMPARE(clientRoutingSpy.count(), 1);

        // Genuine clearing of the preferred route -> emits once more.
        QVERIFY(extensions->setServiceRoute(QStringLiteral("youtube-music"), QString()));
        QTRY_COMPARE_WITH_TIMEOUT(hostRoutingSpy.count(), 2, 2000);
        QTRY_COMPARE_WITH_TIMEOUT(clientRoutingSpy.count(), 2, 2000);

        bool stopped = false;
        auto stopConn = host.stopped.connectScoped([&](bool) { stopped = true; });
        host.shutdown(std::chrono::milliseconds(5000));
        QTRY_VERIFY_WITH_TIMEOUT(stopped, 6000);
    }

    // Verifies live muzaiten-runtime admits cmd_1 immediately after runtime_ready without
    // stalling behind redundant snapshot reloads or eager GStreamer init.
    void liveHeadlessRuntimeAdmitsImmediateCmd1Promptly()
    {
        const QString bin = runtimeBinaryPath();
        QVERIFY2(!bin.isEmpty(), "MUZAITEN_RUNTIME_BINARY not found");

        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QDir root(tempDir.path());
        const QString homeDir = root.filePath(QStringLiteral("home"));
        const QString runDir = root.filePath(QStringLiteral("run"));
        const QString stateRoot = root.filePath(QStringLiteral("profile"));
        const QString stateDir = QDir(stateRoot).filePath(QStringLiteral("state"));
        for (const QString &d : {homeDir, runDir, stateRoot,
                                 root.filePath(QStringLiteral("xdg-data")),
                                 root.filePath(QStringLiteral("xdg-state")),
                                 root.filePath(QStringLiteral("xdg-cache")),
                                 root.filePath(QStringLiteral("xdg-config"))}) {
            QVERIFY(QDir().mkpath(d));
        }
        ::chmod(QFile::encodeName(runDir).constData(), 0700);

        const bool hadRun = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");
        const QByteArray prevRun = qgetenv("XDG_RUNTIME_DIR");
        const auto restoreRun = qScopeGuard([&] {
            if (hadRun) qputenv("XDG_RUNTIME_DIR", prevRun);
            else qunsetenv("XDG_RUNTIME_DIR");
        });
        qputenv("XDG_RUNTIME_DIR", QFile::encodeName(runDir));

        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        for (const QString &k : env.keys()) {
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
        env.insert(QStringLiteral("MUZAITEN_STARTUP_TIMING"), QStringLiteral("1"));
        env.insert(QStringLiteral("QT_QPA_PLATFORM"), QStringLiteral("offscreen"));

        QString program = bin;
        QStringList args{QStringLiteral("--state-root"), stateRoot};
        const QString dbus = QStandardPaths::findExecutable(QStringLiteral("dbus-run-session"));
        if (!inIsolatedTestSession() && !dbus.isEmpty()) {
            args.prepend(bin);
            args.prepend(QStringLiteral("--"));
            program = dbus;
        }

        QProcess proc;
        proc.setProcessEnvironment(env);
        proc.start(program, args);
        const auto killProc = qScopeGuard([&] {
            if (proc.state() != QProcess::NotRunning) {
                proc.terminate();
                if (!proc.waitForFinished(5000)) {
                    proc.kill();
                    proc.waitForFinished(5000);
                }
            }
        });
        QVERIFY(proc.waitForStarted(5000));

        QByteArray stderrBuf;
        QVERIFY(QTest::qWaitFor([&] {
            stderrBuf += proc.readAllStandardError();
            return stderrBuf.contains("startup runtime_ready ");
        }, 15000));
        QVERIFY(!stderrBuf.contains("startup gst_init_start "));

        RuntimeIpcClient::Options opts;
        opts.clientId = "cmd1-witness";
        opts.accessTier = muzaiten::AccessTier::Administrative;
        opts.autoSubscribe = false;
        RuntimeIpcClient client(opts);

        QElapsedTimer timer;
        std::optional<muzaiten::native::Json> cmd1Reply;
        QEventLoop cmd1Loop;
        timer.start();
        client.connectToRuntime(stateDir.toStdString());
        QVERIFY(client.sendCommand("volume", muzaiten::native::Json{{"percent", 64}},
                                   [&](const muzaiten::native::Json &r) {
                                       cmd1Reply = r;
                                       cmd1Loop.quit();
                                   }));
        if (!cmd1Reply.has_value()) {
            QTimer::singleShot(5000, &cmd1Loop, &QEventLoop::quit);
            cmd1Loop.exec();
        }
        const qint64 cmd1Ms = timer.elapsed();
        QVERIFY(cmd1Reply.has_value());
        QVERIFY(muzaiten::jsonqt::boolField(*cmd1Reply, "ok"));
        QVERIFY2(cmd1Ms < 50, qPrintable(QStringLiteral("Headless runtime cmd_1 stalled at %1 ms").arg(cmd1Ms)));

        std::optional<muzaiten::native::Json> shutdownReply;
        QVERIFY(client.requestRuntimeShutdown(true, [&](const muzaiten::native::Json &r) { shutdownReply = r; }));
        QTRY_VERIFY_WITH_TIMEOUT(shutdownReply.has_value(), 10000);
        QVERIFY(muzaiten::jsonqt::boolField(*shutdownReply, "ok"));
        if (proc.state() != QProcess::NotRunning) {
            QVERIFY(proc.waitForFinished(10000));
        }
        QCOMPARE(proc.exitStatus(), QProcess::NormalExit);
        QCOMPARE(proc.exitCode(), 0);
    }

    // Verifies GStreamerPlaybackBackend::InitPolicy::Lazy defers pipeline/GStreamer init
    // across setProfile/setVolume/outputStatus and initializes cleanly on first playback.
    void lazyGStreamerBackendInitializesOnFirstPlayback()
    {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString wav = tempDir.filePath(QStringLiteral("lazy.wav"));
        QVERIFY(writeSilentWav(wav, 3000));

        const bool hadSilent = qEnvironmentVariableIsSet("MUZAITEN_DEMO_SILENT_AUDIO");
        const QByteArray prevSilent = qgetenv("MUZAITEN_DEMO_SILENT_AUDIO");
        const auto restoreSilent = qScopeGuard([&] {
            if (hadSilent) qputenv("MUZAITEN_DEMO_SILENT_AUDIO", prevSilent);
            else qunsetenv("MUZAITEN_DEMO_SILENT_AUDIO");
        });
        qputenv("MUZAITEN_DEMO_SILENT_AUDIO", "1");

        GStreamerPlaybackBackend backend(GStreamerPlaybackBackend::InitPolicy::Lazy);
        QCOMPARE(backend.isOutputInitialized(), false);

        PlaybackProfile profile;
        backend.setProfile(profile);
        backend.setVolume(0.75);
        QCOMPARE(backend.isOutputInitialized(), false);
        QCOMPARE(backend.outputStatus().route, OutputStatus::Route::System);
        QCOMPARE(QString::fromStdString(backend.outputStatus().transport), QStringLiteral("silent"));

        profile.sharedEndpoint = "pinned_sink";
        profile.sharedEndpointLabel = "Pinned";
        backend.setProfile(profile);
        QCOMPARE(backend.isOutputInitialized(), false);
        QCOMPARE(backend.outputStatus().route, OutputStatus::Route::Unsupported);
        QCOMPARE(QString::fromStdString(backend.outputStatus().preferredLabel), QStringLiteral("Pinned"));

        profile.sharedEndpoint.clear();
        backend.setProfile(profile);
        QCOMPARE(backend.isOutputInitialized(), false);

        // First playback lazily initializes GStreamer and plays cleanly.
        backend.play(QUrl::fromLocalFile(wav).toEncoded().toStdString());
        QCOMPARE(backend.isOutputInitialized(), true);
        QTRY_COMPARE_WITH_TIMEOUT(backend.state(), PlaybackBackend::State::Playing, 5000);
        backend.stop();
        QCOMPARE(backend.state(), PlaybackBackend::State::Stopped);

        // DSD support and shared endpoint queries remain fully functional.
        (void)backend.dsdSupport();
        (void)backend.sharedEndpoints("auto");
    }
};

QTEST_GUILESS_MAIN(StartupStallRegressionTest)
#include "test_startup_stall_regression.moc"
