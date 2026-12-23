#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Process.h"
#include "runtime/SemanticStatusProcess.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef __linux__
#include <cerrno>
#include <csignal>
#include <sys/prctl.h>
#include <sys/wait.h>
#endif

namespace {

nt::TempDir createEvidenceTempDir()
{
    if (const char *evidence = std::getenv("MUZAITEN_TEST_EVIDENCE_DIR");
        evidence != nullptr && evidence[0] != '\0') {
        auto dir = nt::TempDir::createIn(std::filesystem::path(evidence), "status-process-");
        dir.setAutoRemove(false);
        return dir;
    }
    return nt::TempDir("status-process-");
}

class NativeSemanticDescendantFixture final {
public:
    explicit NativeSemanticDescendantFixture(std::filesystem::path directory)
        : root(std::move(directory))
        , binary(root / "muzaiten")
        , pathGuard(nt::ScopedEnv::preserve("PATH"))
        , rootGuard(nt::ScopedEnv::preserve("MUZAITEN_SEMANTIC_FIXTURE_ROOT"))
    {
    }

    bool install()
    {
#ifdef __linux__
        if (::prctl(PR_GET_CHILD_SUBREAPER, &savedSubreaper) != 0
            || ::prctl(PR_SET_CHILD_SUBREAPER, 1) != 0) {
            return false;
        }
        subreaperSet = true;
#endif
        std::error_code ec;
        std::filesystem::create_directories(root, ec);
        if (ec) {
            return false;
        }
        const auto fixtureBin = nt::executableDir() / "semantic_status_fixture";
        std::filesystem::copy_file(fixtureBin, binary, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            return false;
        }

        const std::string savedPath = pathGuard.previousValue().value_or(std::string{});
        const std::string newPath = savedPath.empty() ? root.string() : (root.string() + ":" + savedPath);
        ::setenv("PATH", newPath.c_str(), 1);
        ::setenv("MUZAITEN_SEMANTIC_FIXTURE_ROOT", root.c_str(), 1);

        nt::ProcessSpec spec;
        spec.executable = binary.string();
        spec.args = {"sentinel"};
        auto started = muzaiten::native::AsyncProcess::start(
            muzaiten::native::EventLoop::requireCurrent(), spec, {});
        if (!started.has_value()) {
            return false;
        }
        sentinel = std::move(*started);
        return sentinel != nullptr && sentinel->isRunning();
    }

    ~NativeSemanticDescendantFixture()
    {
        release();
        (void)muzaiten::native::atomicWriteFile(root / "sentinel-release", std::string_view{});
        if (sentinel != nullptr) {
            if (!nt::waitFor([this] { return !sentinel->isRunning(); }, 1000)) {
                sentinel->killGroup(SIGKILL);
                (void)nt::waitFor([this] { return !sentinel->isRunning(); }, 1000);
            }
            sentinel.reset();
        }
#ifdef __linux__
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
        while (subreaperSet && !providerExited() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (subreaperSet) {
            ::prctl(PR_SET_CHILD_SUBREAPER, savedSubreaper);
        }
#endif
    }

    muzaiten::native::Json read(std::string_view name) const
    {
        const auto path = root / (std::string(name) + ".json");
        const auto text = muzaiten::native::readFileText(path);
        if (!text.has_value()) {
            return muzaiten::native::Json::object();
        }
        const auto parsed = muzaiten::native::parseJsonObject(*text);
        return parsed.has_value() ? *parsed : muzaiten::native::Json::object();
    }

    bool ready() const { return !read("provider").empty(); }

    bool providerExited()
    {
#ifdef __linux__
        if (reaped) {
            return true;
        }
        const auto pid = static_cast<pid_t>(muzaiten::native::getInt64(read("provider"), "pid", 0));
        if (pid <= 0) {
            return false;
        }
        int status = 0;
        providerWaitResult = ::waitpid(pid, &status, WNOHANG);
        providerWaitErrno = providerWaitResult < 0 ? errno : 0;
        if (providerWaitResult != pid) {
            return false;
        }
        providerWaitStatus = status;
        reaped = true;
        return true;
#else
        return false;
#endif
    }

    bool release() const
    {
        return muzaiten::native::atomicWriteFile(root / "provider-release", std::string_view{}).has_value();
    }

    bool sentinelAlive() const { return sentinel != nullptr && sentinel->isRunning(); }

    bool recordResult(int64_t cancelMs, bool helperExited, bool heartbeat, int64_t actionMs = 0) const
    {
        const muzaiten::native::Json result{
            {"helper", read("helper")},
            {"provider", read("provider")},
            {"sentinel", read("sentinel")},
            {"cancel_elapsed_ms", cancelMs},
            {"cancel_action_ms", actionMs},
            {"helper_exited", helperExited},
            {"provider_reaped", reaped},
            {"provider_wait_status", providerWaitStatus},
            {"provider_wait_result", providerWaitResult},
            {"provider_wait_errno", providerWaitErrno},
            {"sentinel_alive", sentinelAlive()},
            {"heartbeat", heartbeat},
        };
        return muzaiten::native::atomicWriteFile(
            root / "result.json", muzaiten::native::dumpJson(result, 2)).has_value();
    }

    std::filesystem::path root;
    std::filesystem::path binary;
    nt::ScopedEnv pathGuard;
    nt::ScopedEnv rootGuard;
    std::unique_ptr<muzaiten::native::AsyncProcess> sentinel;
    bool reaped = false;
    int providerWaitStatus = 0;
    int64_t providerWaitResult = 0;
    int providerWaitErrno = 0;
#ifdef __linux__
    int savedSubreaper = 0;
    bool subreaperSet = false;
#endif
};

std::vector<std::string_view> splitLinesTrimmed(std::string_view text)
{
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
        text.remove_suffix(1);
    }
    std::vector<std::string_view> lines;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t nl = text.find('\n', start);
        if (nl == std::string_view::npos) {
            lines.push_back(text.substr(start));
            break;
        }
        lines.push_back(text.substr(start, nl - start));
        start = nl + 1;
    }
    return lines;
}

} // namespace

class SemanticStatusProcessTest final {
public:
    NT_SUITE(SemanticStatusProcessTest)
        NT_CASE(cancelReapsDescendant)
        NT_DATA_CASE(successfulStatusPreservesOutput)
    NT_END_SUITE()

    void cancelReapsDescendant()
    {
#ifndef __linux__
        NT_SKIP("Descendant wait-status evidence requires Linux child-subreaper support");
#else
        nt::TempDir state = createEvidenceTempDir();
        NT_VERIFY(state.isValid());
        NativeSemanticDescendantFixture fixture(state.path());
        NT_VERIFY(fixture.install());
        SemanticStatusProcess helper;
        helper.start(fixture.binary.string(), {"status"});
        NT_TRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 2'000);
        NT_TRY_VERIFY_WITH_TIMEOUT(!fixture.read("sentinel").empty(), 2'000);

        const int64_t helperPid = muzaiten::native::getInt64(fixture.read("helper"), "pid", 0);
        NT_COMPARE(muzaiten::native::getInt64(fixture.read("helper"), "pgid", 0), helperPid);
        NT_COMPARE(muzaiten::native::getInt64(fixture.read("provider"), "pgid", 0), helperPid);
        NT_VERIFY(muzaiten::native::getInt64(fixture.read("sentinel"), "pgid", 0) != helperPid);
        NT_VERIFY(!fixture.providerExited());

        bool heartbeat = false;
        muzaiten::native::EventLoop::requireCurrent().post([&]() { heartbeat = true; });
        const auto start = std::chrono::steady_clock::now();
        helper.cancel();

        auto elapsedMs = [&start]() -> int64_t {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count();
        };
        while (elapsedMs() < 1'500
               && (!heartbeat || helper.state() != SemanticStatusProcess::NotRunning || !fixture.providerExited())) {
            NT_WAIT(10);
        }

        const bool providerExited = fixture.providerExited();
        const int64_t finalElapsed = elapsedMs();
        NT_VERIFY(fixture.recordResult(
            finalElapsed, helper.state() == SemanticStatusProcess::NotRunning, heartbeat));
        std::fprintf(stderr,
            "Fixture %s: helper=%lld provider=%lld sentinel=%lld exit=%lldms reaped=%d status=%d\n",
            state.path().c_str(),
            static_cast<long long>(muzaiten::native::getInt64(fixture.read("helper"), "pid", 0)),
            static_cast<long long>(muzaiten::native::getInt64(fixture.read("provider"), "pid", 0)),
            static_cast<long long>(muzaiten::native::getInt64(fixture.read("sentinel"), "pid", 0)),
            static_cast<long long>(finalElapsed),
            static_cast<int>(providerExited),
            fixture.providerWaitStatus);

        NT_COMPARE(helper.state(), SemanticStatusProcess::NotRunning);
        NT_VERIFY(heartbeat);
        NT_VERIFY2(providerExited, "The provider grandchild must exit and be reaped within 1500 ms");
        NT_VERIFY(WIFSIGNALED(fixture.providerWaitStatus));
        NT_COMPARE(WTERMSIG(fixture.providerWaitStatus), SIGKILL);
        NT_VERIFY(fixture.sentinelAlive());
        std::error_code ec;
        NT_VERIFY(!std::filesystem::exists(fixture.root / "provider-release", ec));
#endif
    }

    void successfulStatusPreservesOutput_data()
    {
        nt::addRow("json", false);
        nt::addRow("jsonl", true);
    }

    void successfulStatusPreservesOutput()
    {
        const bool jsonl = nt::fetch<bool>();
        nt::TempDir state = createEvidenceTempDir();
        NT_VERIFY(state.isValid());
        NativeSemanticDescendantFixture fixture(state.path());
        NT_VERIFY(fixture.install());

        std::optional<nt::ScopedEnv> jsonlEnv;
        if (jsonl) {
            jsonlEnv.emplace("MUZAITEN_SEMANTIC_FIXTURE_JSONL", "1");
        } else {
            jsonlEnv.emplace(nt::ScopedEnv::unset("MUZAITEN_SEMANTIC_FIXTURE_JSONL"));
        }

        SemanticStatusProcess helper;
        helper.start(fixture.binary.string(), {jsonl ? std::string("relay") : std::string("status")});
        NT_TRY_VERIFY_WITH_TIMEOUT(fixture.ready(), 2'000);
        NT_VERIFY(fixture.release());
        NT_TRY_COMPARE_WITH_TIMEOUT(helper.state(), SemanticStatusProcess::NotRunning, 2'000);
        NT_COMPARE(helper.exitStatus(), SemanticStatusProcess::NormalExit);
        NT_COMPARE(helper.exitCode(), 0);

        const std::string output = helper.readAllStandardOutput();
        NT_VERIFY(!output.empty() && output.back() == '\n');
        const auto newlineCount = static_cast<std::size_t>(std::count(output.begin(), output.end(), '\n'));
        NT_COMPARE(newlineCount, jsonl ? std::size_t{2} : std::size_t{1});

        const auto lines = splitLinesTrimmed(output);
        if (jsonl) {
            const auto phase = muzaiten::native::parseJsonObject(lines.front());
            NT_VERIFY(phase.has_value());
            NT_COMPARE(muzaiten::native::getInt(*phase, "protocol_version", 0), 1);
            NT_COMPARE(muzaiten::native::getString(*phase, "event"), std::string("phase"));
            NT_COMPARE(muzaiten::native::getString(*phase, "phase"), std::string("fixture"));
            NT_VERIFY(!muzaiten::native::getString(*phase, "request_id").empty());
        }

        const auto lastObj = muzaiten::native::parseJsonObject(lines.back());
        NT_VERIFY(lastObj.has_value());
        const auto *semantic = muzaiten::native::getObject(*lastObj, "semantic");
        NT_VERIFY(semantic != nullptr);
        NT_COMPARE(muzaiten::native::getString(*semantic, "state"), std::string("provider-ready"));
        const auto *provider = muzaiten::native::getObject(*semantic, "provider");
        NT_VERIFY(provider != nullptr);
        const auto *model = muzaiten::native::getObject(*provider, "model");
        NT_VERIFY(model != nullptr);
        NT_VERIFY(muzaiten::native::getBool(*model, "valid", false));
        NT_VERIFY(helper.readAllStandardError().empty());
        NT_VERIFY(fixture.sentinelAlive());
        NT_VERIFY(!fixture.providerExited()); // The helper reaped its child on normal completion.
    }
};

NT_MAIN(SemanticStatusProcessTest)
