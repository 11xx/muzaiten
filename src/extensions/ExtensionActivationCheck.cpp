#include "extensions/ExtensionActivationCheck.h"

#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Process.h"
#include "native/Utf8.h"

#include <atomic>
#include <charconv>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>

#ifdef __unix__
#include <csignal>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

constexpr std::size_t maxStdoutBytes = 64 * 1024;

class CheckProcessLoop final {
public:
    static CheckProcessLoop &instance()
    {
        static CheckProcessLoop loop;
        return loop;
    }

    void post(std::move_only_function<void(muzaiten::native::EventLoop &)> task)
    {
        std::unique_lock lock(m_mutex);
        ensureStartedLocked(lock);
        if (m_loop != nullptr && !m_stopped) {
            auto *loop = m_loop;
            loop->post([loop, task = std::move(task)]() mutable {
                task(*loop);
            });
        }
    }

    void runBlocking(std::function<void(muzaiten::native::EventLoop &)> fn)
    {
        std::promise<void> done;
        auto fut = done.get_future();
        {
            std::unique_lock lock(m_mutex);
            ensureStartedLocked(lock);
            if (m_loop == nullptr || m_stopped) {
                return;
            }
            if (m_loop->isOnLoopThread()) {
                auto *loop = m_loop;
                lock.unlock();
                fn(*loop);
                return;
            }
            auto *loop = m_loop;
            m_loop->post([loop, fn = std::move(fn), done = std::move(done)]() mutable {
                fn(*loop);
                done.set_value();
            });
        }
        fut.wait();
    }

    ~CheckProcessLoop()
    {
        std::jthread toJoin;
        {
            std::lock_guard lock(m_mutex);
            m_stopped = true;
            if (m_loop != nullptr) {
                m_loop->quit();
            }
            m_cv.notify_all();
            if (m_thread.joinable()) {
                toJoin = std::move(m_thread);
            }
        }
        if (toJoin.joinable()) {
            toJoin.join();
        }
    }

private:
    CheckProcessLoop() = default;

    void ensureStartedLocked(std::unique_lock<std::mutex> &lock)
    {
        if (m_stopped) return;
        if (m_started) {
            m_cv.wait(lock, [this] { return m_ready || m_stopped; });
            return;
        }
        m_started = true;
        m_thread = std::jthread([this]() {
            ::pthread_setname_np(::pthread_self(), "ext-check-loop");
            muzaiten::native::EventLoop loop;
            bool shouldRun = false;
            {
                std::lock_guard guard(m_mutex);
                m_loop = &loop;
                m_ready = true;
                shouldRun = !m_stopped;
                if (!shouldRun) {
                    loop.quit();
                }
            }
            m_cv.notify_all();
            if (shouldRun) {
                loop.run();
            }
            {
                std::lock_guard guard(m_mutex);
                m_stopped = true;
                m_loop = nullptr;
            }
        });
        m_cv.wait(lock, [this] { return m_ready || m_stopped; });
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    muzaiten::native::EventLoop *m_loop = nullptr;
    std::jthread m_thread;
    bool m_started = false;
    bool m_ready = false;
    bool m_stopped = false;
};

bool isAllowedDeferredReason(std::string_view reason)
{
    static const std::unordered_set<std::string_view> allowed{
        "offline",
        "upstream_unavailable",
        "player_js_missing",
        "http_timeout",
    };
    return allowed.contains(reason);
}

bool isValidReasonToken(std::string_view s) noexcept
{
    if (s.empty() || s.size() > 64) return false;
    for (const char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    return true;
}

bool isValidRevisionToken(std::string_view s) noexcept
{
    if (s.empty() || s.size() > 64) return false;
    for (const char c : s) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
            || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

#ifdef MUZAITEN_RELEASE_FIXTURES
bool isValidLoopbackBaseUrl(std::string_view raw) noexcept
{
    constexpr std::string_view kPrefix = "http://127.0.0.1:";
    if (!raw.starts_with(kPrefix)) return false;
    const std::string_view portPart = raw.substr(kPrefix.size());
    if (portPart.empty() || portPart.size() > 5) return false;
    for (const char ch : portPart) {
        if (ch < '0' || ch > '9') return false;
    }
    int port = 0;
    const auto [ptr, ec] = std::from_chars(portPart.data(), portPart.data() + portPart.size(), port);
    return ec == std::errc{} && ptr == portPart.data() + portPart.size() && port >= 1 && port <= 65535;
}
#endif

ExtensionActivationCheckResult protocolFailure(int exitCode)
{
    return {ExtensionActivationCheckResult::Outcome::Failed, "protocol_error",
            "self_check_protocol_error", {}, exitCode};
}

bool makePrivateDirectory(const std::filesystem::path &path)
{
    return muzaiten::native::ensurePrivateDir(path).has_value();
}

void killPgidNow(pid_t pgid) noexcept
{
#ifdef __unix__
    if (pgid > 0 && pgid != ::getpid() && pgid != ::getpgrp()) {
        ::kill(-pgid, SIGKILL);
    }
#else
    (void)pgid;
#endif
}
} // namespace

struct ExtensionActivationCheckRunner::RunState {
    std::unique_ptr<muzaiten::native::AsyncProcess> proc;
    std::atomic<pid_t> pgid{0};
    std::atomic<bool> cancelled{false};
};

ExtensionActivationCheckRunner::ExtensionActivationCheckRunner(muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent())
    , m_timer(*m_loop)
{
    m_timer.setSingleShot(true);
    m_timer.onTimeout([this] {
        if (!m_running || m_canceled) return;
        m_timedOut = true;
        killProcessGroup();
    });
}

ExtensionActivationCheckRunner::~ExtensionActivationCheckRunner()
{
    m_alive.invalidate();
    m_done = {};
    cancel();
}

ExtensionActivationCheckResult ExtensionActivationCheckRunner::parseOutput(
    int exitCode, ExitStatus exitStatus, std::string_view stdoutBytes)
{
    if (exitStatus != ExitStatus::Normal) {
        return {ExtensionActivationCheckResult::Outcome::Failed, "crashed",
                "self_check_crashed", {}, exitCode};
    }
    if (stdoutBytes.empty() || stdoutBytes.size() > maxStdoutBytes)
        return protocolFailure(exitCode);

    if (!muzaiten::native::isValidUtf8(stdoutBytes)) {
        return protocolFailure(exitCode);
    }

    using muzaiten::native::Json;
    const auto parsed = muzaiten::native::parseJsonObject(stdoutBytes);
    if (!parsed)
        return protocolFailure(exitCode);

    const Json &obj = *parsed;
    const Json *versionVal = muzaiten::native::findField(obj, "v");
    if (versionVal == nullptr || !versionVal->is_number() || versionVal->get<double>() != 1.0)
        return protocolFailure(exitCode);

    const Json *statusVal = muzaiten::native::findField(obj, "status");
    const Json *reasonVal = muzaiten::native::findField(obj, "reason");
    if (statusVal == nullptr || !statusVal->is_string() || reasonVal == nullptr || !reasonVal->is_string())
        return protocolFailure(exitCode);

    const std::string &status = statusVal->get_ref<const std::string &>();
    const std::string &reason = reasonVal->get_ref<const std::string &>();
    if (!isValidReasonToken(reason))
        return protocolFailure(exitCode);

    std::string playerRevision;
    if (const Json *revisionVal = muzaiten::native::findField(obj, "player_revision");
        revisionVal != nullptr && revisionVal->is_string()) {
        const std::string &rev = revisionVal->get_ref<const std::string &>();
        if (isValidRevisionToken(rev)) playerRevision = rev;
    }

    if (exitCode == 0) {
        if (status != "ok") return protocolFailure(exitCode);
        return {ExtensionActivationCheckResult::Outcome::Passed, reason, {}, playerRevision, exitCode};
    }
    if (exitCode == 75) {
        if (status != "deferred" || !isAllowedDeferredReason(reason))
            return protocolFailure(exitCode);
        return {ExtensionActivationCheckResult::Outcome::Deferred, reason, {}, playerRevision, exitCode};
    }
    if (status != "failed") return protocolFailure(exitCode);
    return {ExtensionActivationCheckResult::Outcome::Failed, reason,
            "self_check_" + reason, playerRevision, exitCode};
}

void ExtensionActivationCheckRunner::start(const ExtensionManifest &manifest, int timeoutOverrideMs,
                                           std::function<void(ExtensionActivationCheckResult)> done)
{
    const auto &executable = manifest.status.executable;
    const auto &check = manifest.activationCheck;
    if (m_running) cancel();
    m_done = std::move(done);
    m_stdout.clear();
    m_processGroupId = 0;
    m_timedOut = false;
    m_stdoutOverflow = false;
    m_canceled = false;

    if (!check.declared || executable.empty()) {
        complete({ExtensionActivationCheckResult::Outcome::Failed, "launch_failed",
                  "self_check_launch_failed", {}, -1});
        return;
    }

    std::error_code tmpEc;
    const auto tmpRoot = std::filesystem::temp_directory_path(tmpEc);
    auto scopedTmp = tmpEc
        ? std::nullopt
        : muzaiten::native::ScopedTempDir::create(tmpRoot, "muzaiten-ext-check-");
    if (!scopedTmp || !scopedTmp->isValid()) {
        complete({ExtensionActivationCheckResult::Outcome::Failed, "launch_failed",
                  "self_check_launch_failed", {}, -1});
        return;
    }
    m_tempDir = std::make_unique<muzaiten::native::ScopedTempDir>(std::move(*scopedTmp));

    const auto root = m_tempDir->path();
    const auto homeDir = root / "home";
    const auto dataDir = root / "data";
    const auto stateDir = root / "state";
    const auto cacheDir = root / "cache";
    const auto tmpDir = root / "tmp";
    if (!makePrivateDirectory(root) || !makePrivateDirectory(homeDir) || !makePrivateDirectory(dataDir)
        || !makePrivateDirectory(stateDir) || !makePrivateDirectory(cacheDir) || !makePrivateDirectory(tmpDir)) {
        m_tempDir.reset();
        complete({ExtensionActivationCheckResult::Outcome::Failed, "launch_failed",
                  "self_check_launch_failed", {}, -1});
        return;
    }

    muzaiten::native::ProcessSpec spec;
    spec.executable = executable;
    spec.args = check.arguments;
    spec.workingDirectory = dataDir;
    spec.inheritEnvironment = false;
    spec.newProcessGroup = true;
    spec.killOnParentDeath = true;
    spec.env = {
        {"PATH", "/usr/bin:/bin"},
        {"LC_ALL", "C.UTF-8"},
        {"LANG", "C.UTF-8"},
        {"TZ", "UTC"},
        {"HOME", homeDir.string()},
        {"TMPDIR", tmpDir.string()},
        {"XDG_DATA_HOME", dataDir.string()},
        {"XDG_STATE_HOME", stateDir.string()},
        {"XDG_CACHE_HOME", cacheDir.string()},
        {"XDG_CONFIG_HOME", homeDir.string()},
        {"MUZAITEN_EXTENSION_DATA_DIR", dataDir.string()},
        {"MUZAITEN_EXTENSION_STATE_DIR", stateDir.string()},
        {"MUZAITEN_EXTENSION_CACHE_DIR", cacheDir.string()},
    };
    if (manifest.status.fileAccess() == "own") {
        auto limit = limitToOwnFiles(manifest, {root});
        if (!limit) {
            m_tempDir.reset();
            complete({ExtensionActivationCheckResult::Outcome::Failed, "launch_failed",
                      "self_check_launch_failed", {}, -1});
            return;
        }
        spec.fileAccess = std::move(*limit);
    }
#ifdef MUZAITEN_RELEASE_FIXTURES
    if (const char *rawBaseUrl = std::getenv("MUZAITEN_FIXTURE_SELF_CHECK_BASE_URL")) {
        const std::string_view fixtureBaseUrl(rawBaseUrl);
        if (isValidLoopbackBaseUrl(fixtureBaseUrl)) {
            spec.env.emplace_back("MUZAITEN_FIXTURE_SELF_CHECK_BASE_URL", std::string(fixtureBaseUrl));
        }
    }
#endif

    auto state = std::make_shared<RunState>();
    m_runState = state;
    const std::uint64_t gen = ++m_runGeneration;
    m_running = true;

    const int effectiveTimeoutMs = timeoutOverrideMs > 0 ? timeoutOverrideMs : check.timeoutMs;
    m_timer.start(effectiveTimeoutMs);

    auto *ownerLoop = m_loop;
    const auto alive = m_alive.token();
    CheckProcessLoop::instance().post([this, ownerLoop, alive, state, gen, spec = std::move(spec)](muzaiten::native::EventLoop &loop) mutable {
        if (state->cancelled.load(std::memory_order_acquire)) {
            return;
        }
        muzaiten::native::AsyncProcess::Callbacks callbacks;
        callbacks.onStdout = [this, ownerLoop, alive, state, gen](std::span<const uint8_t> data) {
            if (state->cancelled.load(std::memory_order_acquire) || data.empty()) return;
            std::string chunk(reinterpret_cast<const char *>(data.data()), data.size());
            if (!alive.alive()) return;
            muzaiten::native::postGuarded(*ownerLoop, alive, [this, gen, chunk = std::move(chunk)]() {
                if (m_runGeneration != gen || !m_running) return;
                if (m_stdoutOverflow) return;
                if (m_stdout.size() + chunk.size() > maxStdoutBytes) {
                    m_stdoutOverflow = true;
                    m_stdout.clear();
                    killProcessGroup();
                    return;
                }
                m_stdout.append(chunk);
            });
        };
        callbacks.onStderr = [](std::span<const uint8_t>) {
            // Drain stderr silently so the child cannot block on a full stderr pipe.
        };
        callbacks.onExit = [this, ownerLoop, alive, state, gen](int exitCode, int termSignal) {
            const pid_t pgid = state->pgid.exchange(0, std::memory_order_acq_rel);
            killPgidNow(pgid);
            CheckProcessLoop::instance().post([state](muzaiten::native::EventLoop &) {
                state->proc.reset();
            });
            if (!alive.alive()) return;
            muzaiten::native::postGuarded(*ownerLoop, alive, [this, gen, exitCode, termSignal]() {
                if (m_runGeneration != gen || !m_running) return;
                m_processGroupId = 0;
                if (m_canceled) {
                    complete({ExtensionActivationCheckResult::Outcome::Canceled, "canceled", {}, {}, exitCode});
                    return;
                }
                if (m_timedOut) {
                    complete({ExtensionActivationCheckResult::Outcome::Failed, "timeout",
                              "self_check_timeout", {}, exitCode});
                    return;
                }
                if (m_stdoutOverflow) {
                    complete(protocolFailure(exitCode));
                    return;
                }
                const ExitStatus status = termSignal != 0 ? ExitStatus::Crashed : ExitStatus::Normal;
                complete(parseOutput(exitCode, status, m_stdout));
            });
        };

        auto started = muzaiten::native::AsyncProcess::start(loop, spec, std::move(callbacks));
        if (!started) {
            if (!alive.alive()) return;
            muzaiten::native::postGuarded(*ownerLoop, alive, [this, gen]() {
                if (m_runGeneration != gen || !m_running) return;
                complete({ExtensionActivationCheckResult::Outcome::Failed, "launch_failed",
                          "self_check_launch_failed", {}, -1});
            });
            return;
        }
        const pid_t pid = (*started)->pid();
        (*started)->closeStdin();
        state->pgid.store(pid, std::memory_order_release);
        state->proc = std::move(*started);
        if (state->cancelled.load(std::memory_order_acquire)) {
            killPgidNow(pid);
            state->proc->killGroup(SIGKILL);
            return;
        }
        if (!alive.alive()) return;
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, gen, pid]() {
            if (m_runGeneration == gen && m_running && pid > 0) {
                m_processGroupId = static_cast<std::int64_t>(pid);
            }
        });
    });
}

void ExtensionActivationCheckRunner::killProcessGroup()
{
    pid_t pgid = static_cast<pid_t>(m_processGroupId);
    if (m_runState) {
        if (const pid_t live = m_runState->pgid.load(std::memory_order_acquire); live > 0) {
            pgid = live;
        }
    }
    killPgidNow(pgid);
    if (auto state = m_runState) {
        CheckProcessLoop::instance().post([state](muzaiten::native::EventLoop &) {
            if (state->proc) {
                state->proc->killGroup(SIGKILL);
            }
        });
    }
}

void ExtensionActivationCheckRunner::cancel()
{
    m_timer.stop();
    const bool wasRunning = m_running;
    m_running = false;
    m_canceled = true;
    ++m_runGeneration;
    if (auto state = std::exchange(m_runState, {})) {
        state->cancelled.store(true, std::memory_order_release);
        const pid_t pgid = state->pgid.exchange(0, std::memory_order_acq_rel);
        killPgidNow(pgid);
        CheckProcessLoop::instance().runBlocking([state](muzaiten::native::EventLoop &) {
            if (state->proc) {
                const pid_t p = state->proc->pid();
                killPgidNow(p);
                state->proc.reset();
            }
        });
    } else if (m_processGroupId > 0) {
        killPgidNow(static_cast<pid_t>(m_processGroupId));
    }
    m_processGroupId = 0;
    m_stdout.clear();
    m_tempDir.reset();
    auto done = std::exchange(m_done, {});
    if (wasRunning && done) {
        done({ExtensionActivationCheckResult::Outcome::Canceled, "canceled", {}, {}, -1});
    }
}

void ExtensionActivationCheckRunner::complete(ExtensionActivationCheckResult result)
{
    m_timer.stop();
    m_running = false;
    ++m_runGeneration;
    if (auto state = std::exchange(m_runState, {})) {
        state->cancelled.store(true, std::memory_order_release);
        const pid_t pgid = state->pgid.exchange(0, std::memory_order_acq_rel);
        killPgidNow(pgid);
        CheckProcessLoop::instance().runBlocking([state](muzaiten::native::EventLoop &) {
            if (state->proc) {
                const pid_t p = state->proc->pid();
                killPgidNow(p);
                state->proc.reset();
            }
        });
    } else if (m_processGroupId > 0) {
        killPgidNow(static_cast<pid_t>(m_processGroupId));
    }
    m_processGroupId = 0;
    m_stdout.clear();
    m_tempDir.reset();
    auto done = std::exchange(m_done, {});
    if (done) done(std::move(result));
}
