#include "NativeTest.h"
#include "NativeTestSupport.h"

#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Signal.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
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

// Companion suite executed when NT_PROBE_MODE=1 to exercise CLI selectors,
// cleanup hooks on failure/skip, and exit codes in isolated child processes.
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
        NT_CASE(tempDirAndScopedEnvLifecycle)
        NT_CASE(signalSpyAndEventLoopTryWaits)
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

        // Mixed signed/unsigned integer comparison compiles cleanly without warning.
        const std::vector<std::string> items = {"one", "two"};
        NT_COMPARE(items.size(), 2);
        NT_COMPARE(items.at(0), "one");
        NT_FUZZY_COMPARE(0.1 + 0.2, 0.3, 1e-9);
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
