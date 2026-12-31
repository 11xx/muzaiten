#include "NativeAudioDeviceFixtures.h"
#include "NativeExportPublicationFixture.h"
#include "NativeFingerprintCursorFixture.h"
#include "NativeMpdLoopbackFixture.h"
#include "NativePrivateAudioGraph.h"
#include "NativeRuntimeFixture.h"
#include "NativeSockets.h"
#include "NativeSqlHelpers.h"
#include "NativeTest.h"
#include "NativeTestSupport.h"

#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Signal.h"
#include "native/SqliteDb.h"

#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::string selfExecutablePath()
{
    std::error_code ec;
    const auto self = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::string{} : self.string();
}

void appendProbeLog(std::string_view line)
{
    const char *logPath = std::getenv("NT_PROBE_LOG");
    if (logPath == nullptr || logPath[0] == '\0') {
        return;
    }
    std::ofstream out(logPath, std::ios::app);
    out << line << "\n";
}

bool isHexLower(char c) noexcept
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
}

bool isCanonicalUuidV4(std::string_view uuid) noexcept
{
    if (uuid.size() != 36) {
        return false;
    }
    for (std::size_t i = 0; i < uuid.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (uuid[i] != '-') {
                return false;
            }
        } else if (!isHexLower(uuid[i])) {
            return false;
        }
    }
    if (uuid[14] != '4') {
        return false;
    }
    const char variant = uuid[19];
    return variant == '8' || variant == '9' || variant == 'a' || variant == 'b';
}

// Companion suite executed when NT_PROBE_MODE=1 to exercise CLI selectors,
// cleanup hooks on failure/skip, non-throwing destructor failure recording,
// and exit codes in isolated child processes.
class ProbeSuite final {
public:
    struct PairRow {
        int a = 0;
        int b = 0;
    };

    void initTestCase() { appendProbeLog("initTestCase"); }
    void cleanupTestCase() { appendProbeLog("cleanupTestCase"); }
    void init() { appendProbeLog("init:" + std::string(nt::currentCaseName())); }
    void cleanup() { appendProbeLog("cleanup:" + std::string(nt::currentCaseName())); }

    void alpha()
    {
        appendProbeLog("run:alpha");
        NT_COMPARE(2 + 2, 4);
    }

    void gamma()
    {
        appendProbeLog("run:gamma");
        NT_VERIFY(true);
    }

    void matrix_data()
    {
        nt::addRow("alpha", std::string("A"), 1);
        nt::addRow("beta", std::string("B"), 2);
        nt::addRow("has space", std::string("SP"), 3);
    }

    void matrix()
    {
        const auto &[label, value] = nt::fetch<std::string, int>();
        appendProbeLog("run:matrix:" + std::string(nt::currentRowName()) + "=" + label + ":" + std::to_string(value));
        NT_VERIFY(!label.empty());
        NT_VERIFY(value > 0);
    }

    void failingCase()
    {
        appendProbeLog("run:failingCase");
        NT_COMPARE(1, 2);
        appendProbeLog("unreachable:failingCase");
    }

    void destructorFailureCase()
    {
        appendProbeLog("run:destructorFailureCase");
        struct FailingGuard {
            ~FailingGuard()
            {
                NT_RECORD_FAILURE("recorded from destructor");
            }
        } guard;
        (void)guard;
    }

    void skippingCase()
    {
        appendProbeLog("run:skippingCase");
        NT_SKIP("intentional skip");
        appendProbeLog("unreachable:skippingCase");
    }

    void registerTests(nt::SuiteBuilder<ProbeSuite> &suite)
    {
        suite.add("alpha", &ProbeSuite::alpha);
        suite.add("gamma", &ProbeSuite::gamma);
        suite.addData("matrix", &ProbeSuite::matrix_data, &ProbeSuite::matrix);
        suite.add("failingCase", &ProbeSuite::failingCase);
        suite.add("destructorFailureCase", &ProbeSuite::destructorFailureCase);
        suite.add("skippingCase", &ProbeSuite::skippingCase);
        suite.addRows<PairRow>("typedRows", {
            {"first", PairRow{3, 4}},
            {"second", PairRow{10, 20}},
        }, [](ProbeSuite &, const PairRow &row) {
            appendProbeLog("run:typedRows:" + std::string(nt::currentRowName())
                + "=" + std::to_string(row.a + row.b));
            NT_VERIFY(row.a < row.b);
        });
    }
};

nt::ProcessResult runProbe(std::vector<std::string> args, const std::filesystem::path &logPath = {})
{
    nt::ProcessSpec spec;
    spec.executable = selfExecutablePath();
    spec.args = std::move(args);
    spec.env.emplace_back("NT_PROBE_MODE", "1");
    if (!logPath.empty()) {
        spec.env.emplace_back("NT_PROBE_LOG", logPath.string());
    }
    return nt::runProcess(spec, 10'000);
}

std::vector<std::string> readLines(const std::filesystem::path &path)
{
    std::vector<std::string> lines;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        lines.push_back(line);
    }
    return lines;
}

} // namespace

class NativeTestRunnerSelfTest final {
public:
    NT_SUITE(NativeTestRunnerSelfTest)
        NT_CASE(singleEvaluationAssertionsAndFormatting)
        NT_CASE(exceptionMacrosAndRecordFailure)
        NT_CASE(scopeGuardsTempFileAndFileHelpers)
        NT_CASE(uuidAndHashHelpers)
        NT_CASE(tempDirAndScopedEnvLifecycle)
        NT_CASE(signalSpyAndEventLoopTryWaits)
        NT_CASE(asyncProcessIoExitAndTermination)
        NT_CASE(socketsTcpLocalAndCallbackReentrancy)
        NT_CASE(audioDeviceFixtureSmoke)
        NT_CASE(exportPublicationFixtureSmoke)
        NT_CASE(mpdLoopbackFixtureSmoke)
        NT_CASE(fingerprintCursorAndSqlHelpersSmoke)
        NT_CASE(runtimeFixtureAndPrivateAudioGraphSmoke)
        NT_CASE(audioGraphUsesTheConfigurationOfItsTools)
        NT_CASE(cliListAndVerbosityFlags)
        NT_CASE(cliSingleCaseAndDataRowSelectors)
        NT_CASE(cliMultipleSelectorsAndRowWithSpace)
        NT_CASE(cliUnknownSelectorsExitNonZero)
        NT_CASE(failureRunsCleanupAndExitsNonZero)
        NT_CASE(skipRunsCleanupAndExitsZero)
    NT_END_SUITE()

    void singleEvaluationAssertionsAndFormatting()
    {
        int evalCount = 0;
        auto nextVal = [&] { return ++evalCount; };
        NT_COMPARE(nextVal(), 1);
        NT_COMPARE(evalCount, 1);

        NT_VERIFY(nextVal() == 2);
        NT_COMPARE(evalCount, 2);

        NT_VERIFY2(nextVal() == 3, "must evaluate condition once");
        NT_COMPARE(evalCount, 3);

        // Mixed signed/unsigned integer and string/string_view/c-string comparisons.
        const std::vector<std::string> items = {"one", "two"};
        NT_COMPARE(items.size(), 2);
        NT_COMPARE(items.at(0), "one");
        NT_COMPARE(std::string("abc"), std::string_view("abc"));
        NT_COMPARE(std::string_view("abc"), "abc");
        NT_COMPARE("abc", std::string("abc"));
        NT_COMPARE(std::uint8_t{7}, 7);
        NT_COMPARE(std::int8_t{7}, std::size_t{7});
        const char *nullStr = nullptr;
        NT_VERIFY(!nt::detail::compareEqual(nullStr, std::string("")));
        NT_VERIFY(!nt::detail::compareEqual(std::string_view(""), nullStr));
        NT_VERIFY(nt::detail::compareEqual(nullStr, static_cast<const char *>(nullptr)));
        NT_FUZZY_COMPARE(0.1 + 0.2, 0.3, 1e-9);

        // Regression test: Json models an input range whose value_type is Json,
        // so formatValue must dispatch to dump() before input_range traversal.
        const auto jsonVal = muzaiten::native::Json::object({
            {"a", muzaiten::native::Json::array({1, "x"})},
        });
        NT_COMPARE(nt::detail::formatValue(jsonVal), R"({"a":[1,"x"]})");
        NT_COMPARE(nt::detail::formatValue(muzaiten::native::Json(42)), "42");
        NT_COMPARE(nt::detail::formatValue(std::optional<muzaiten::native::Json>{jsonVal}),
            R"(optional({"a":[1,"x"]}))");
    }

    void exceptionMacrosAndRecordFailure()
    {
        NT_VERIFY_THROWS(throw std::runtime_error("boom"), std::runtime_error);
        NT_VERIFY_THROWS(throw std::runtime_error("boom"), std::exception);
        NT_VERIFY_THROWS_ANY(throw 42);
        NT_VERIFY_NO_THROW(static_cast<void>(1 + 1));

        nt::TempDir dir("nt-probe-dtor-");
        NT_VERIFY(dir.isValid());
        const auto logPath = dir.filePath("dtor.log");
        const auto res = runProbe({"destructorFailureCase", "alpha"}, logPath);
        NT_VERIFY(!res.ok());
        NT_VERIFY(res.stdoutData.find("recorded from destructor") != std::string::npos);
        NT_VERIFY(res.stdoutData.find("Totals: 1 passed, 1 failed, 0 skipped") != std::string::npos);
    }

    void scopeGuardsTempFileAndFileHelpers()
    {
        int guardHits = 0;
        {
            auto g1 = nt::makeScopeGuard([&] { ++guardHits; });
            nt::ScopeGuard g2([&] { guardHits += 10; });
            g2.dismiss();
        }
        NT_COMPARE(guardHits, 1);

        int value = 5;
        {
            nt::ScopedValueRollback rollback(value, 12);
            NT_COMPARE(value, 12);
        }
        NT_COMPARE(value, 5);

        std::filesystem::path autoRemovedPath;
        {
            nt::TempFile tf("nt-tf-", ".txt");
            NT_VERIFY(tf.isValid());
            NT_VERIFY(tf.isOpen());
            NT_VERIFY(tf.fd() >= 0);
            autoRemovedPath = tf.path();
            NT_VERIFY(autoRemovedPath.filename().string().ends_with(".txt"));
            NT_VERIFY(tf.write("hello "));
            const std::uint8_t bytes[] = {'w', 'o', 'r', 'l', 'd'};
            NT_VERIFY(tf.write(bytes));
            const auto content = tf.readAll();
            NT_VERIFY(content.has_value());
            NT_COMPARE(*content, "hello world");
            tf.close();
            NT_VERIFY(!tf.isOpen());
            NT_COMPARE(*tf.readAll(), "hello world");
        }
        NT_VERIFY(!nt::fileExists(autoRemovedPath));

        nt::TempDir dir("nt-filehelpers-");
        NT_VERIFY(dir.isValid());
        const auto src = dir.filePath("src.bin");
        const auto dst = dir.filePath("dst.bin");
        NT_VERIFY(nt::writeFile(src, "payload-123"));
        NT_VERIFY(nt::fileExists(src));
        NT_COMPARE(nt::fileSize(src).value_or(0), std::uint64_t{11});
        NT_COMPARE(nt::readFile(src).value_or(""), "payload-123");
        NT_VERIFY(nt::copyFile(src, dst));
        NT_VERIFY(!nt::copyFile(src, dst, false));
        NT_VERIFY(nt::writeFile(src, "updated"));
        NT_VERIFY(nt::copyFile(src, dst, true));
        NT_COMPARE(nt::readFile(dst).value_or(""), "updated");
        const auto rawBytes = nt::readFileBytes(dst);
        NT_VERIFY(rawBytes.has_value());
        NT_COMPARE(rawBytes->size(), std::size_t{7});

        // Verify TempFile::setAutoRemove(false) keeps the file around.
        std::filesystem::path keptPath;
        {
            auto tf = nt::TempFile::createIn(dir.path(), "kept-", ".dat");
            NT_VERIFY(tf.isValid());
            tf.setAutoRemove(false);
            NT_VERIFY(tf.write("persist"));
            keptPath = tf.path();
        }
        NT_VERIFY(nt::fileExists(keptPath));
        NT_COMPARE(nt::readFile(keptPath).value_or(""), "persist");
    }

    void uuidAndHashHelpers()
    {
        const std::string u1 = nt::randomUuid();
        const std::string u2 = nt::randomUuid();
        NT_VERIFY2(isCanonicalUuidV4(u1), u1);
        NT_VERIFY2(isCanonicalUuidV4(u2), u2);
        NT_VERIFY(u1 != u2);

        NT_COMPARE(
            nt::sha256Hex("abc"),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        NT_COMPARE(
            nt::md5Hex("abc"),
            "900150983cd24fb0d6963f7d28e17f72");
        NT_VERIFY(nt::findExecutable("sh").has_value());
        NT_VERIFY(!nt::findExecutable("definitely-not-a-real-binary-muzaiten").has_value());
    }

    void tempDirAndScopedEnvLifecycle()
    {
        std::filesystem::path createdPath;
        {
            nt::TempDir dir("nt-selftest-");
            NT_VERIFY(dir.isValid());
            createdPath = dir.path();
            NT_VERIFY(std::filesystem::is_directory(createdPath));
            NT_VERIFY(dir.mkpath("nested/sub"));
            NT_VERIFY(dir.writeFile("nested/sub/data.txt", "hello-native-test"));
            const auto content = dir.readFile("nested/sub/data.txt");
            NT_VERIFY(content.has_value());
            NT_COMPARE(*content, std::string("hello-native-test"));
        }
        NT_VERIFY(!std::filesystem::exists(createdPath));

        const std::string key = "MUZAITEN_NT_SCOPED_ENV_SELFTEST";
        ::unsetenv(key.c_str());
        {
            nt::ScopedEnv setGuard(key, "alpha");
            const char *v1 = std::getenv(key.c_str());
            NT_VERIFY(v1 != nullptr);
            NT_COMPARE(v1, "alpha");
            {
                nt::ScopedEnv overrideGuard(key, "");
                const char *v2 = std::getenv(key.c_str());
                NT_VERIFY(v2 != nullptr);
                NT_COMPARE(v2, "");
                {
                    auto unsetGuard = nt::ScopedEnv::unset(key);
                    NT_VERIFY(std::getenv(key.c_str()) == nullptr);
                }
                const char *vRestoredEmpty = std::getenv(key.c_str());
                NT_VERIFY(vRestoredEmpty != nullptr);
                NT_COMPARE(vRestoredEmpty, "");
            }
            const char *vRestoredAlpha = std::getenv(key.c_str());
            NT_VERIFY(vRestoredAlpha != nullptr);
            NT_COMPARE(vRestoredAlpha, "alpha");
        }
        NT_VERIFY(std::getenv(key.c_str()) == nullptr);
    }

    void signalSpyAndEventLoopTryWaits()
    {
        auto &loop = muzaiten::native::EventLoop::requireCurrent();

        muzaiten::native::Signal<std::string, int> sig;
        nt::SignalSpy spy(sig);
        NT_VERIFY(spy.empty());

        bool ready = false;
        int counter = 0;
        loop.scheduleAfter(std::chrono::milliseconds(15), [&] {
            ready = true;
            counter = 7;
            sig.fire(std::string("woke"), 42);
        });

        const auto start = std::chrono::steady_clock::now();
        NT_TRY_VERIFY_WITH_TIMEOUT(ready, 2000);
        NT_TRY_VERIFY2(ready, "ready flag should have flipped");
        NT_TRY_COMPARE_WITH_TIMEOUT(counter, 7, 2000);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        NT_VERIFY2(elapsedMs < 1500, "EventLoop wake should not stall until timeout");

        NT_COMPARE(spy.count(), 1);
        NT_COMPARE(spy.arg<0>(0), std::string("woke"));
        NT_COMPARE(spy.arg<1>(0), 42);

        loop.scheduleAfter(std::chrono::milliseconds(10), [&] {
            sig.fire(std::string("second"), 99);
        });
        NT_VERIFY(spy.wait(2000));
        NT_COMPARE(spy.count(), 2);
        NT_COMPARE(spy.arg<0>(1), std::string("second"));
        NT_COMPARE(spy.arg<1>(1), 99);

        spy.clear();
        NT_VERIFY(spy.empty());
    }

    void asyncProcessIoExitAndTermination()
    {
        // Interactive stdin -> stdout/stderr + exit code + callbacks.
        nt::AsyncProcess proc;
        int stdoutCallbacks = 0;
        int stderrCallbacks = 0;
        int finishedCode = -1;
        int finishedSig = -1;
        proc.onReadyReadStdout([&] { ++stdoutCallbacks; });
        proc.onReadyReadStderr([&] { ++stderrCallbacks; });
        proc.onFinished([&](int code, int sig) {
            finishedCode = code;
            finishedSig = sig;
        });

        NT_VERIFY(proc.start(
            "/bin/sh",
            {"-c", "IFS= read -r line; printf 'OUT:%s:%s\\n' \"$NT_ECHO_TAG\" \"$line\"; printf 'ERR:ok\\n' >&2; exit 7"},
            {{"NT_ECHO_TAG", "tag42"}}));
        NT_VERIFY(proc.waitForStarted(2000));
        NT_VERIFY(proc.pid() > 0);
        NT_VERIFY(proc.write("ping\n"));
        proc.closeWriteChannel();

        NT_VERIFY(proc.waitForReadyReadStdout(3000));
        NT_VERIFY(proc.waitForFinished(3000));
        NT_VERIFY(!proc.isRunning());
        NT_VERIFY(proc.exitedNormally());
        NT_VERIFY(!proc.crashed());
        NT_COMPARE(proc.exitCode(), 7);
        NT_COMPARE(finishedCode, 7);
        NT_COMPARE(finishedSig, 0);
        NT_VERIFY(stdoutCallbacks >= 1);
        NT_VERIFY(stderrCallbacks >= 1);
        NT_COMPARE(proc.readAllStandardOutput(), "OUT:tag42:ping\n");
        NT_COMPARE(proc.readAllStandardError(), "ERR:ok\n");

        // Kill long-running process and verify crashed() + zero-arg onFinished.
        nt::AsyncProcess sleeper;
        bool finishNotified = false;
        sleeper.onFinished([&] { finishNotified = true; });
        NT_VERIFY(sleeper.start("/bin/sh", {"-c", "exec sleep 30"}));
        NT_VERIFY(sleeper.isRunning());
        sleeper.kill();
        NT_VERIFY(sleeper.waitForFinished(3000));
        NT_VERIFY(finishNotified);
        NT_VERIFY(sleeper.crashed());
        NT_VERIFY(!sleeper.exitedNormally());
        NT_COMPARE(sleeper.termSignal(), SIGKILL);

        // Destructor cleanly kills and reaps a running child without hanging.
        {
            nt::AsyncProcess scoped;
            NT_VERIFY(scoped.start("/bin/sh", {"-c", "exec sleep 30"}));
            NT_VERIFY(scoped.isRunning());
        }
    }

    void socketsTcpLocalAndCallbackReentrancy()
    {
        // Loopback TCP server + client echo, line reads, disconnect.
        nt::TestTcpServer tcpServer;
        NT_VERIFY(tcpServer.listen());
        NT_VERIFY(tcpServer.isListening());
        NT_VERIFY(tcpServer.serverPort() > 0);

        std::unique_ptr<nt::TestSocket> serverPeer;
        tcpServer.onNewConnection([&] {
            serverPeer = tcpServer.nextPendingConnection();
            if (serverPeer) {
                serverPeer->write("HELLO\nWORLD\n");
                serverPeer->onReadyRead([&] {
                    if (serverPeer) {
                        const std::string req = serverPeer->readAll();
                        serverPeer->write("ACK:" + req);
                    }
                });
            }
        });

        nt::TestSocket client;
        NT_VERIFY(client.connectToTcp("127.0.0.1", tcpServer.serverPort()));
        NT_VERIFY(client.waitForConnected(2000));
        NT_VERIFY(client.isConnected());
        NT_VERIFY(client.waitForReadyRead(2000));
        NT_TRY_VERIFY_WITH_TIMEOUT(client.canReadLine(), 2000);
        NT_COMPARE(client.peek(5), "HELLO");
        NT_COMPARE(client.readLine(), "HELLO\n");
        NT_COMPARE(client.readLine(), "WORLD\n");

        NT_COMPARE(client.write("ping\n"), std::ptrdiff_t{5});
        NT_TRY_VERIFY_WITH_TIMEOUT(client.bytesAvailable() >= 9, 2000);
        NT_COMPARE(client.readAll(), "ACK:ping\n");

        // Self-destruction inside onReadyRead must not UAF.
        auto selfClosing = std::make_unique<nt::TestSocket>();
        bool closedFromRead = false;
        std::unique_ptr<nt::TestSocket> serverPeer2;
        tcpServer.onNewConnection([&] {
            serverPeer2 = tcpServer.nextPendingConnection();
        });
        NT_VERIFY(selfClosing->connectToTcp("127.0.0.1", tcpServer.serverPort()));
        NT_VERIFY(selfClosing->waitForConnected(2000));
        NT_TRY_VERIFY_WITH_TIMEOUT(serverPeer2 != nullptr, 2000);
        selfClosing->onReadyRead([&] {
            const std::string got = selfClosing->readAll();
            NT_COMPARE(got, "bye");
            closedFromRead = true;
            selfClosing.reset();
        });
        serverPeer2->write("bye");
        NT_TRY_VERIFY_WITH_TIMEOUT(closedFromRead, 2000);
        NT_VERIFY(selfClosing == nullptr);

        // Self-destruction inside onDisconnected must not UAF.
        auto selfClosingOnDisc = std::make_unique<nt::TestSocket>();
        bool closedFromDisconnect = false;
        std::unique_ptr<nt::TestSocket> serverPeer3;
        tcpServer.onNewConnection([&] {
            serverPeer3 = tcpServer.nextPendingConnection();
        });
        NT_VERIFY(selfClosingOnDisc->connectToTcp("127.0.0.1", tcpServer.serverPort()));
        NT_VERIFY(selfClosingOnDisc->waitForConnected(2000));
        NT_TRY_VERIFY_WITH_TIMEOUT(serverPeer3 != nullptr, 2000);
        selfClosingOnDisc->onDisconnected([&] {
            closedFromDisconnect = true;
            selfClosingOnDisc.reset();
        });
        serverPeer3->close();
        NT_TRY_VERIFY_WITH_TIMEOUT(closedFromDisconnect, 2000);
        NT_VERIFY(selfClosingOnDisc == nullptr);

        // AF_UNIX local server + client.
        nt::TempDir dir("nt-unix-sock-");
        NT_VERIFY(dir.isValid());
        const std::string sockPath = dir.filePathString("test.sock");
        nt::TestLocalServer localServer;
        NT_VERIFY(localServer.listen(sockPath));
        NT_VERIFY(localServer.isListening());

        nt::TestSocket unixClient;
        NT_VERIFY(unixClient.connectToUnix(sockPath));
        NT_VERIFY(unixClient.waitForConnected(2000));
        NT_VERIFY(localServer.waitForNewConnection(2000));
        auto unixPeer = localServer.nextPendingConnection();
        NT_VERIFY(unixPeer != nullptr);
        unixPeer->write("unix-ok\n");
        NT_VERIFY(unixClient.waitForReadyRead(2000));
        NT_COMPARE(unixClient.readLine(), "unix-ok\n");
        unixPeer->disconnectFromHost();
        NT_VERIFY(unixClient.waitForDisconnected(2000));
    }

    void audioDeviceFixtureSmoke()
    {
        nt::FakeAudioGraph graph;
        graph.cards.push_back(nt::FakeCard{
            .pwId = 42,
            .cardIndex = 2,
            .stableId = "alsa_card.usb-test-dac",
            .description = "Test DAC",
            .heldByPipeWire = true,
            .hasSink = true,
        });
        AudioDeviceControl::invalidateSnapshot();

        const auto devs = AudioDeviceControl::enumerate();
        NT_COMPARE(devs.size(), std::size_t{1});
        NT_COMPARE(devs[0].pwId, 42);
        NT_COMPARE(devs[0].hwPath, "hw:2");
        NT_COMPARE(devs[0].stableId, "alsa_card.usb-test-dac");
        NT_VERIFY(devs[0].heldByPipeWire());
        NT_VERIFY(AudioDeviceControl::sinkNodeReady("hw:2"));

        NT_VERIFY(AudioDeviceControl::takeOver(devs[0]));
        NT_COMPARE(graph.profileSwitches.size(), std::size_t{1});
        NT_COMPARE(graph.profileSwitches[0].first, 42);
        NT_COMPARE(graph.profileSwitches[0].second, 0);

        // Delayed async snapshot exercises EventLoop integration.
        graph.readDelayMs = 15;
        AudioDeviceControl::invalidateSnapshot();
        muzaiten::native::AliveGuard guard;
        bool asyncDone = false;
        std::size_t asyncCount = 0;
        AudioDeviceControl::readSnapshot(guard.token(), [&](const AudioDeviceControl::Snapshot &snap) {
            asyncCount = AudioDeviceControl::enumerate(snap).size();
            asyncDone = true;
        });
        NT_TRY_VERIFY_WITH_TIMEOUT(asyncDone, 2000);
        NT_COMPARE(asyncCount, std::size_t{1});
    }

    void exportPublicationFixtureSmoke()
    {
        using namespace nt::ExportPublicationFixture;
        SeamReset reset;
        nt::TempDir dir("nt-export-pub-");
        NT_VERIFY(dir.isValid());
        const auto pubDir = dir.filePath("out");
        const auto refDir = dir.filePath("ref");
        NT_VERIFY(dir.mkpath("out"));
        NT_VERIFY(dir.mkpath("ref"));

        const auto target = pubDir / "export.json";
        NT_COMPARE(publishBytes(target, exportContent, false), FilePublish::Outcome::Published);
        NT_COMPARE(contents(target), std::string(exportContent));
        NT_COMPARE(permissionBits(target), referencePermissionBits(refDir));
        NT_COMPARE(entries(pubDir), (std::vector<std::string>{"export.json"}));

        NT_COMPARE(publishBytes(target, foreignContent, false), FilePublish::Outcome::Exists);
        NT_COMPARE(contents(target), std::string(exportContent));

        const auto linkTarget = dir.filePath("linked.txt");
        NT_VERIFY(writeFile(linkTarget, foreignContent));
        const auto symlinkPath = pubDir / "symlink.json";
        NT_VERIFY(makeSymlink(linkTarget, symlinkPath));
        NT_COMPARE(publishBytes(symlinkPath, exportContent, false), FilePublish::Outcome::Exists);
    }

    void mpdLoopbackFixtureSmoke()
    {
        nt::MpdLoopbackFixture mpd;
        NT_VERIFY(mpd.listen());
        NT_VERIFY(mpd.port() > 0);

        nt::TestSocket client;
        NT_VERIFY(client.connectToTcp("127.0.0.1", mpd.port()));
        NT_VERIFY(client.waitForConnected(2000));
        NT_VERIFY(client.waitForReadyRead(2000));
        NT_COMPARE(client.readLine(), "OK MPD 0.23.0\n");

        client.write("listallinfo\n");
        NT_TRY_VERIFY_WITH_TIMEOUT(mpd.requested(), 2000);

        const std::string payload = nt::MpdLoopbackFixture::listing("Artist A", 2, "disc1") + "OK\n";
        mpd.send(payload);
        NT_TRY_VERIFY_WITH_TIMEOUT(client.bytesAvailable() >= payload.size(), 2000);
        const std::string received = client.readAll();
        NT_VERIFY(received.find("file: disc1/1.flac\n") != std::string::npos);
        NT_VERIFY(received.find("file: disc1/2.flac\n") != std::string::npos);
        NT_VERIFY(received.find("AlbumArtist: Artist A\n") != std::string::npos);
    }

    void fingerprintCursorAndSqlHelpersSmoke()
    {
        nt::TempDir dir("nt-fp-cursor-");
        NT_VERIFY(dir.isValid());
        auto dbRes = muzaiten::native::SqliteDb::open(dir.filePath("lib.sqlite"));
        NT_VERIFY(dbRes.has_value());
        auto &db = *dbRes;

        NT_VERIFY(nt::sql::exec(db, "CREATE TABLE tracks(id INTEGER PRIMARY KEY, path TEXT, file_mtime INTEGER, score REAL, raw BLOB);"));
        NT_VERIFY(nt::sql::exec(db, "INSERT INTO tracks VALUES(1, '/a.flac', 100, 1.5, X'CAFE');"));
        NT_VERIFY(nt::sql::exec(db, "INSERT INTO tracks VALUES(2, '/b.flac', 200, 2.5, X'BEEF');"));

        NT_VERIFY(nt::sql::tableExists(db, "tracks"));
        NT_VERIFY(!nt::sql::tableExists(db, "no_such_table"));
        NT_COMPARE(nt::sql::rowCount(db, "tracks").value_or(-1), std::int64_t{2});
        NT_COMPARE(nt::sql::scalarInt64(db, "SELECT MAX(id) FROM tracks").value_or(-1), std::int64_t{2});
        NT_FUZZY_COMPARE(nt::sql::scalarDouble(db, "SELECT score FROM tracks WHERE id = 1").value_or(0.0), 1.5, 1e-9);
        NT_COMPARE(nt::sql::scalarText(db, "SELECT path FROM tracks WHERE id = 1").value_or(""), "/a.flac");
        const auto blob = nt::sql::scalarBlob(db, "SELECT raw FROM tracks WHERE id = 1");
        NT_VERIFY(blob.has_value());
        NT_COMPARE(blob->size(), std::size_t{2});
        NT_COMPARE(nt::sql::columnTextList(db, "SELECT path FROM tracks ORDER BY id"),
            (std::vector<std::string>{"/a.flac", "/b.flac"}));
        NT_COMPARE(nt::sql::columnInt64List(db, "SELECT id FROM tracks ORDER BY id"),
            (std::vector<std::int64_t>{1, 2}));

        // Temp view fault triggers SQLite integer overflow on the last row.
        NT_COMPARE(nt::FingerprintCursorFixture::install(db), "");
        {
            auto stmt = db.prepare("SELECT id, file_mtime FROM tracks ORDER BY id;");
            NT_VERIFY(stmt.has_value());
            auto r1 = stmt->step();
            NT_VERIFY(r1.has_value() && *r1);
            NT_COMPARE(stmt->columnInt64(1), std::int64_t{100});
            auto r2 = stmt->step();
            NT_VERIFY(!r2.has_value());
        }
        NT_VERIFY(nt::sql::exec(db, "DROP VIEW temp.tracks;"));

        // Persistent view fault and removal.
        NT_COMPARE(nt::FingerprintCursorFixture::installPersistent(db), "");
        {
            auto pStmt = db.prepare("SELECT file_mtime FROM tracks WHERE id = 2;");
            NT_VERIFY(pStmt.has_value());
            NT_VERIFY(!pStmt->step().has_value());
        }
        NT_COMPARE(nt::FingerprintCursorFixture::removePersistent(db), "");
        NT_COMPARE(nt::sql::scalarInt64(db, "SELECT file_mtime FROM tracks WHERE id = 2").value_or(-1), std::int64_t{200});
    }

    void runtimeFixtureAndPrivateAudioGraphSmoke()
    {
        // Exercise InertPlayback directly.
        nt::InertPlayback playback;
        nt::SignalSpy stateSpy(playback.stateChanged);
        nt::SignalSpy posSpy(playback.positionChanged);
        NT_COMPARE(playback.state(), PlaybackBackend::State::Stopped);
        NT_VERIFY(!playback.hasSource());
        playback.play("file:///tmp/demo.flac");
        NT_COMPARE(playback.state(), PlaybackBackend::State::Playing);
        NT_VERIFY(playback.hasSource());
        playback.seek(12345);
        NT_COMPARE(playback.position(), std::int64_t{12345});
        playback.pause();
        NT_COMPARE(playback.state(), PlaybackBackend::State::Paused);
        playback.stop();
        NT_COMPARE(playback.state(), PlaybackBackend::State::Stopped);
        NT_COMPARE(stateSpy.count(), std::size_t{3});
        NT_COMPARE(posSpy.count(), std::size_t{1});

        // Exercise isolated RuntimeFixture lifecycle in a private TempDir.
        nt::TempDir stateRoot("nt-runtime-smoke-");
        NT_VERIFY(stateRoot.isValid());
        nt::ScopedEnv stateEnv("MUZAITEN_STATE_ROOT", stateRoot.pathString());
        nt::RuntimeFixture runtime;
        NT_VERIFY2(runtime.start(10'000), runtime.startupError());
        NT_VERIFY(runtime.client().isReady());
        NT_VERIFY(runtime.drain(5000));
        NT_VERIFY(runtime.shutdown(10'000));

        // Compile and lifecycle check for PrivateAudioGraph (no PipeWire daemons started).
        nt::PrivateAudioGraph audioGraph;
        int ticks = 0;
        NT_VERIFY(nt::PrivateAudioGraph::waitFor([&] { return ++ticks >= 2; }, 1000));
        NT_COMPARE(audioGraph.streamIndex(), -1);
    }

    // PipeWire can be installed outside /usr. Its configuration is found beside
    // the program that will read it.
    void audioGraphUsesTheConfigurationOfItsTools()
    {
        nt::TempDir prefix("nt-audio-prefix-");
        NT_VERIFY(prefix.isValid());
        NT_VERIFY(prefix.mkpath("bin") && prefix.mkpath("share/pipewire") && prefix.mkpath("share/wireplumber"));
        const auto put = [&](const std::string &relative, const std::string &text) {
            std::ofstream(prefix.filePath(relative)) << text;
        };
        for (const char *name : {"pipewire.conf", "pipewire-pulse.conf", "client.conf"})
            put(std::string("share/pipewire/") + name, "from the tool's own prefix");
        put("share/wireplumber/wireplumber.conf", "from the tool's own prefix");
        // The server only records the configuration it was given.
        const auto seen = prefix.filePath("seen");
        for (const char *tool : {"pipewire", "pipewire-pulse", "wireplumber", "pactl", "parec", "pw-dump", "pw-metadata"}) {
            const std::string file = std::string("bin/") + tool;
            put(file, "#!/bin/sh\n[ \"${0##*/}\" = pipewire ] && read -r line < \"$PIPEWIRE_CONFIG_DIR/pipewire.conf\"; "
                      "[ -n \"$line\" ] && echo \"$line\" > '" + seen.string() + "'\n");
            std::filesystem::permissions(prefix.filePath(file), std::filesystem::perms::owner_all);
        }
        const nt::ScopedEnv path("PATH", prefix.filePath("bin").string());
        nt::PrivateAudioGraph graph;
        std::string reason;
        NT_VERIFY(!graph.start(&reason));
        std::ifstream recorded(seen);
        std::string line;
        std::getline(recorded, line);
        NT_COMPARE(line, std::string("from the tool's own prefix"));
    }

    void cliListAndVerbosityFlags()
    {
        nt::TempDir dir("nt-probe-list-");
        NT_VERIFY(dir.isValid());
        const auto logPath = dir.filePath("log.txt");

        const auto listRes = runProbe({"--list"}, logPath);
        NT_VERIFY2(listRes.ok(), listRes.stderrData);
        NT_VERIFY(listRes.stdoutData.find("alpha\n") != std::string::npos);
        NT_VERIFY(listRes.stdoutData.find("matrix\n") != std::string::npos);
        NT_VERIFY(listRes.stdoutData.find("typedRows\n") != std::string::npos);
        NT_VERIFY(!std::filesystem::exists(logPath));

        const auto fnRes = runProbe({"-functions"}, logPath);
        NT_VERIFY2(fnRes.ok(), fnRes.stderrData);
        NT_COMPARE(fnRes.stdoutData, listRes.stdoutData);

        const auto v1Res = runProbe({"-v1", "alpha"}, logPath);
        NT_VERIFY2(v1Res.ok(), v1Res.stderrData);
        const auto v2Res = runProbe({"-v2", "alpha"}, logPath);
        NT_VERIFY2(v2Res.ok(), v2Res.stderrData);
        const auto silentRes = runProbe({"-silent", "alpha"}, logPath);
        NT_VERIFY2(silentRes.ok(), silentRes.stderrData);
        NT_VERIFY(silentRes.stdoutData.find("PASS") == std::string::npos);
        NT_VERIFY(silentRes.stdoutData.find("Totals: 1 passed, 0 failed, 0 skipped") != std::string::npos);
    }

    void cliSingleCaseAndDataRowSelectors()
    {
        nt::TempDir dir("nt-probe-single-");
        NT_VERIFY(dir.isValid());

        // Single plain case.
        const auto singleLog = dir.filePath("single.log");
        const auto singleRes = runProbe({"alpha"}, singleLog);
        NT_VERIFY2(singleRes.ok(), singleRes.stdoutData + singleRes.stderrData);
        NT_COMPARE(readLines(singleLog), (std::vector<std::string>{
            "initTestCase",
            "init:alpha",
            "run:alpha",
            "cleanup:alpha",
            "cleanupTestCase",
        }));

        // Single data row selector (case:row).
        const auto rowLog = dir.filePath("row.log");
        const auto rowRes = runProbe({"matrix:beta"}, rowLog);
        NT_VERIFY2(rowRes.ok(), rowRes.stdoutData + rowRes.stderrData);
        NT_COMPARE(readLines(rowLog), (std::vector<std::string>{
            "initTestCase",
            "init:matrix",
            "run:matrix:beta=B:2",
            "cleanup:matrix",
            "cleanupTestCase",
        }));

        // Inline typed row selector.
        const auto typedLog = dir.filePath("typed.log");
        const auto typedRes = runProbe({"typedRows:second"}, typedLog);
        NT_VERIFY2(typedRes.ok(), typedRes.stdoutData + typedRes.stderrData);
        NT_COMPARE(readLines(typedLog), (std::vector<std::string>{
            "initTestCase",
            "init:typedRows",
            "run:typedRows:second=30",
            "cleanup:typedRows",
            "cleanupTestCase",
        }));
    }

    void cliMultipleSelectorsAndRowWithSpace()
    {
        nt::TempDir dir("nt-probe-multi-");
        NT_VERIFY(dir.isValid());
        const auto logPath = dir.filePath("multi.log");

        const auto res = runProbe({"gamma", "matrix:has space", "alpha", "matrix:alpha"}, logPath);
        NT_VERIFY2(res.ok(), res.stdoutData + res.stderrData);
        NT_COMPARE(readLines(logPath), (std::vector<std::string>{
            "initTestCase",
            "init:gamma",
            "run:gamma",
            "cleanup:gamma",
            "init:matrix",
            "run:matrix:has space=SP:3",
            "cleanup:matrix",
            "init:alpha",
            "run:alpha",
            "cleanup:alpha",
            "init:matrix",
            "run:matrix:alpha=A:1",
            "cleanup:matrix",
            "cleanupTestCase",
        }));
        NT_VERIFY(res.stdoutData.find("Totals: 4 passed, 0 failed, 0 skipped") != std::string::npos);
    }

    void cliUnknownSelectorsExitNonZero()
    {
        const auto unknownCase = runProbe({"doesNotExist"});
        NT_VERIFY(!unknownCase.ok());
        NT_VERIFY(unknownCase.exitCode != 0);
        NT_VERIFY(unknownCase.stderrData.find("doesNotExist") != std::string::npos);

        const auto unknownRow = runProbe({"matrix:nonexistent"});
        NT_VERIFY(!unknownRow.ok());
        NT_VERIFY(unknownRow.exitCode != 0);
        NT_VERIFY(unknownRow.stderrData.find("matrix:nonexistent") != std::string::npos);

        const auto rowOnPlain = runProbe({"alpha:row1"});
        NT_VERIFY(!rowOnPlain.ok());
        NT_VERIFY(rowOnPlain.exitCode != 0);
        NT_VERIFY(rowOnPlain.stderrData.find("alpha:row1") != std::string::npos);

        const auto partialInvalid = runProbe({"alpha", "bogusCase"});
        NT_VERIFY(!partialInvalid.ok());
        NT_VERIFY(partialInvalid.exitCode != 0);
    }

    void failureRunsCleanupAndExitsNonZero()
    {
        nt::TempDir dir("nt-probe-fail-");
        NT_VERIFY(dir.isValid());
        const auto logPath = dir.filePath("fail.log");

        const auto res = runProbe({"failingCase", "alpha"}, logPath);
        NT_VERIFY(!res.ok());
        NT_VERIFY(res.exitCode != 0);
        NT_VERIFY(res.stdoutData.find("FAIL!  : ProbeSuite::failingCase()") != std::string::npos);
        NT_VERIFY(res.stdoutData.find("Totals: 1 passed, 1 failed, 0 skipped") != std::string::npos);
        NT_COMPARE(readLines(logPath), (std::vector<std::string>{
            "initTestCase",
            "init:failingCase",
            "run:failingCase",
            "cleanup:failingCase",
            "init:alpha",
            "run:alpha",
            "cleanup:alpha",
            "cleanupTestCase",
        }));
    }

    void skipRunsCleanupAndExitsZero()
    {
        nt::TempDir dir("nt-probe-skip-");
        NT_VERIFY(dir.isValid());
        const auto logPath = dir.filePath("skip.log");

        const auto res = runProbe({"skippingCase"}, logPath);
        NT_VERIFY2(res.ok(), res.stdoutData + res.stderrData);
        NT_VERIFY(res.stdoutData.find("SKIP   : ProbeSuite::skippingCase() intentional skip") != std::string::npos);
        NT_VERIFY(res.stdoutData.find("Totals: 0 passed, 0 failed, 1 skipped") != std::string::npos);
        NT_COMPARE(readLines(logPath), (std::vector<std::string>{
            "initTestCase",
            "init:skippingCase",
            "run:skippingCase",
            "cleanup:skippingCase",
            "cleanupTestCase",
        }));
    }
};

int main(int argc, char **argv)
{
    if (const char *probe = std::getenv("NT_PROBE_MODE"); probe != nullptr && std::string_view(probe) == "1") {
        return nt::runSuite<ProbeSuite>("ProbeSuite", argc, argv);
    }
    return nt::runSuite<NativeTestRunnerSelfTest>("NativeTestRunnerSelfTest", argc, argv);
}
