#include "extensions/ExtensionProcess.h"
#include "extensions/ExtensionSecrets.h"
#include "core/PlaybackTiming.h"
#include "core/Version.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Process.h"
#include "native/Utf8.h"

#include <sodium.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <future>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#ifdef __unix__
#include <csignal>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

extern char **environ;

namespace {
constexpr std::size_t defaultLineLimit = 1024 * 1024;
constexpr std::size_t bulkLineLimit = 16 * 1024 * 1024;
constexpr std::size_t pendingLimit = 16;
constexpr std::size_t playbackReservedSlots = 2;
constexpr std::size_t interactiveReservedSlots = 1;
constexpr std::size_t maxInFlightResourceConsumed = 2;
constexpr std::size_t maxDeferredResourceConsumed = 64;
constexpr std::int64_t lateReplyMs = 120000;
constexpr int maxLogFramesPerSecond = 256;

enum class RequestPriorityTier : int {
    Playback = 0,
    Interactive = 1,
    Catalogue = 2,
    Resource = 3,
};

struct RequestClassification {
    RequestPriorityTier tier = RequestPriorityTier::Interactive;
    std::size_t reservedSlots = 0;
};

RequestClassification classifyRequest(std::string_view method, bool speculative, bool protectPlay)
{
    if ((method == "media.resolve" && !speculative) || method.starts_with("lease.")) {
        return {RequestPriorityTier::Playback, 0};
    }
    if (method == "actions.invoke"
        || method.starts_with("playlists.")
        || method.starts_with("accounts.")
        || method.starts_with("auth.")
        || method.starts_with("radio.")
        || method == "track.feedback") {
        return {RequestPriorityTier::Interactive, interactiveReservedSlots};
    }
    if (method.starts_with("catalogue.") || (method == "media.resolve" && speculative)) {
        return {RequestPriorityTier::Catalogue, playbackReservedSlots};
    }
    if (method == "resource.fetch" || method == "resource.consumed" || method == "resource.clear_cache") {
        return {RequestPriorityTier::Resource, playbackReservedSlots};
    }
    return {RequestPriorityTier::Interactive, protectPlay ? interactiveReservedSlots : std::size_t{0}};
}

void wipeString(std::string &bytes) noexcept
{
    if (!bytes.empty()) {
        sodium_memzero(bytes.data(), bytes.size());
    }
    bytes.clear();
}

std::int64_t now() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
std::int64_t wallNowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

class ExtensionProcessLoop final {
public:
    static ExtensionProcessLoop &instance()
    {
        static ExtensionProcessLoop loop;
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
            if (m_loop == nullptr || m_stopped) return;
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

    ~ExtensionProcessLoop()
    {
        std::jthread toJoin;
        {
            std::lock_guard lock(m_mutex);
            m_stopped = true;
            if (m_loop != nullptr) m_loop->quit();
            m_cv.notify_all();
            if (m_thread.joinable()) toJoin = std::move(m_thread);
        }
        if (toJoin.joinable()) toJoin.join();
    }

private:
    ExtensionProcessLoop() = default;

    void ensureStartedLocked(std::unique_lock<std::mutex> &lock)
    {
        if (m_stopped) return;
        if (m_started) {
            m_cv.wait(lock, [this] { return m_ready || m_stopped; });
            return;
        }
        m_started = true;
        m_thread = std::jthread([this]() {
            ::pthread_setname_np(::pthread_self(), "ext-proc-loop");
            muzaiten::native::EventLoop loop;
            bool shouldRun = false;
            {
                std::lock_guard guard(m_mutex);
                m_loop = &loop;
                m_ready = true;
                shouldRun = !m_stopped;
                if (!shouldRun) loop.quit();
            }
            m_cv.notify_all();
            if (shouldRun) loop.run();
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

void killPgidNow(pid_t pgid) noexcept
{
#ifdef __unix__
    if (pgid > 0 && pgid != ::getpid() && pgid != ::getpgrp()) {
        ::kill(-pgid, SIGTERM);
        ::kill(-pgid, SIGKILL);
    }
#else
    (void)pgid;
#endif
}

bool isValidTimingLine(std::string_view line, std::string_view expectedExtId) noexcept
{
    // playback <1..16 digits>.<3 digits> ext:<id> (<1..16 digits>|lease-<16 lower hex>) <stage> [01]
    constexpr std::string_view kPrefix = "playback ";
    if (!line.starts_with(kPrefix)) return false;
    const auto isDigit = [](char c) noexcept { return c >= '0' && c <= '9'; };
    const auto isHex = [](char c) noexcept { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); };
    const auto isExtChar = [](char c) noexcept {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
            || c == '.' || c == '_' || c == '-';
    };

    std::array<std::string_view, 6> fields{};
    size_t fieldIdx = 0;
    size_t pos = 0;
    while (pos <= line.size()) {
        const size_t sp = line.find(' ', pos);
        if (fieldIdx >= fields.size()) return false;
        fields[fieldIdx++] = (sp == std::string_view::npos) ? line.substr(pos) : line.substr(pos, sp - pos);
        if (sp == std::string_view::npos) break;
        pos = sp + 1;
    }
    if (fieldIdx != 6 || fields[0] != "playback") return false;

    const std::string_view ts = fields[1];
    const size_t dot = ts.find('.');
    if (dot == std::string_view::npos || dot < 1 || dot > 16 || ts.size() - dot - 1 != 3) return false;
    for (size_t i = 0; i < dot; ++i) if (!isDigit(ts[i])) return false;
    for (size_t i = dot + 1; i < ts.size(); ++i) if (!isDigit(ts[i])) return false;

    const std::string_view proc = fields[2];
    if (!proc.starts_with("ext:") || proc.size() <= 4) return false;
    const std::string_view extId = proc.substr(4);
    if (extId != expectedExtId) return false;
    for (const char c : extId) if (!isExtChar(c)) return false;

    const std::string_view corr = fields[3];
    if (corr.starts_with("lease-")) {
        if (corr.size() != 6 + 16) return false;
        for (size_t i = 6; i < corr.size(); ++i) if (!isHex(corr[i])) return false;
    } else {
        if (corr.empty() || corr.size() > 16) return false;
        for (const char c : corr) if (!isDigit(c)) return false;
    }

    const std::string_view stage = fields[4];
    const bool validStage = stage == "resolve.received" || stage == "resolve.reply"
        || stage == "first-audio-rendered" || stage == "gateway.request" || stage == "gateway.first-byte";
    if (!validStage) return false;

    return fields[5] == "0" || fields[5] == "1";
}

void remember(std::unordered_map<std::int64_t, std::int64_t> &retired, std::int64_t id)
{
    if (retired.size() >= 256) {
        auto oldest = std::min_element(retired.begin(), retired.end(),
            [](const auto &a, const auto &b) { return a.second < b.second; });
        retired.erase(oldest);
    }
    retired[id] = now() + lateReplyMs;
}

void forgetExpired(std::unordered_map<std::int64_t, std::int64_t> &retired)
{
    const std::int64_t t = now();
    for (auto it = retired.begin(); it != retired.end();) {
        if (it->second <= t) it = retired.erase(it); else ++it;
    }
}

bool isSystemicOrUpstreamReason(std::string_view reason)
{
    return reason == "upstream_request_failed"
        || reason == "player_js_missing"
        || reason == "player_js_unsupported"
        || reason == "challenge_solver_unavailable"
        || reason == "sig_solve_failed"
        || reason == "n_solve_failed"
        || reason == "unexpected_response"
        || reason == "local_storage";
}

template <typename Map>
std::vector<std::int64_t> mapKeys(const Map &m)
{
    std::vector<std::int64_t> out;
    out.reserve(m.size());
    for (const auto &[k, v] : m) out.push_back(k);
    return out;
}
} // namespace

std::string ExtensionProcess::publicReason(const std::string &value)
{
    static constexpr std::array<std::string_view, 11> kPublicReasons = {
        "below_floor",
        "player_declined",
        "upstream_request_failed",
        "player_js_missing",
        "player_js_unsupported",
        "challenge_solver_unavailable",
        "sig_solve_failed",
        "n_solve_failed",
        "bad_signature_cipher",
        "unexpected_response",
        "local_storage",
    };
    for (const auto allowed : kPublicReasons) {
        if (value == allowed) return value;
    }
    return {};
}

std::string ExtensionProcess::requestError(const std::string &method, const muzaiten::native::Json &error,
                                           const std::optional<ExtensionConnectionRef> &scope)
{
    const bool resource = method == "resource.fetch" || method == "resource.consumed";
    const bool mediaOrLease = method == "media.resolve" || method == "lease.check" || method == "lease.release";
    const bool playlistWrite = method == "playlists.list" || method == "playlists.read"
        || method == "playlists.apply_diff" || method == "track.feedback";
    const bool radio = method == "radio.start" || method == "radio.next" || method == "radio.tune";
    const bool accounts = method == "accounts.list" || method == "accounts.switch";
    const bool actions = method == "actions.invoke";
    const bool catalogue = method == "catalogue.page" || method == "catalogue.search" || method == "catalogue.detail";
    if ((error.is_object() && (error.contains("connection") || error.contains("generation")))
        && ExtensionConnectionRef::read(error) != scope) return "stale_connection";
    const auto code = muzaiten::native::getString(error, "code");
    if (code == "needs_sign_in" || code == "auth_expired") return code;
    if (resource || mediaOrLease || playlistWrite || radio || accounts || actions || catalogue) {
        if (catalogue && code == "degraded") return code;
        if (resource && (code == "resource_unavailable" || code == "stale_ticket")) return code;
        if (mediaOrLease && (code == "rendition_unavailable" || code == "lease_unavailable"
                             || code == "source_unavailable" || code == "capacity_exhausted"
                             || code == "prefetch_declined" || code == "po_token_unavailable"
                             || code == "sabr_error" || code == "sabr_protection_blocked")) return code;
        if (playlistWrite && (code == "revision_conflict" || code == "playlist_not_found"
                              || code == "read_only_playlist" || code == "invalid_diff")) return code;
        if (radio && (code == "radio_unavailable" || code == "unknown_session"
                      || code == "invalid_chip")) return code;
        for (const std::string_view known : {"unknown_item", "stale_cursor", "stale_connection",
                 "upstream_unavailable", "storage_unavailable", "unavailable", "canceled",
                 "capability_denied", "busy", "unknown_destination"})
            if (code == known) return std::string(known);
    }
    return "extension_request_failed";
}

ExtensionProcess::Incoming::Incoming(std::int64_t deadlineMs) : deadline(now() + deadlineMs) {}
std::int64_t ExtensionProcess::Incoming::remainingMs() const { return std::max<std::int64_t>(0, deadline - now()); }
bool ExtensionProcess::Incoming::active() const { return !canceled && remainingMs() > 0; }
void ExtensionProcess::Incoming::retire()
{
    canceled = true;
    if (auto retired = std::exchange(onRetired, {})) retired();
}

struct ExtensionProcess::RunState {
    std::unique_ptr<muzaiten::native::AsyncProcess> proc;
    std::atomic<pid_t> pgid{0};
    std::atomic<bool> cancelled{false};
    std::atomic<bool> exited{false};
    std::atomic<std::size_t> pendingWriteBytes{0};
    std::mutex stdoutMutex;
    std::condition_variable stdoutCv;
    std::string stdoutPending;

    ~RunState() { wipeString(stdoutPending); }
};

ExtensionProcess::ExtensionProcess(ExtensionManifest manifest, std::string data, std::string state,
                                   std::string cache, std::shared_ptr<ExtensionDiagnostics> diagnostics,
                                   muzaiten::native::Json effectiveSettings, muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent()),
      m_manifest(std::move(manifest)), m_data(std::move(data)),
      m_state(std::move(state)), m_cache(std::move(cache)), m_timer(*m_loop),
      m_diagnostics(std::move(diagnostics))
{
    if (!m_manifest.status.settings.empty()) {
        m_effectiveSettings = ExtensionSettings::effectiveValues(m_manifest.status.settings, effectiveSettings);
    }
    m_timer.setInterval(100);
    m_timer.onTimeout([this]() { tick(); });
}

ExtensionProcess::~ExtensionProcess()
{
    m_alive.invalidate();
    m_timer.stop();
    clearIncoming();
    ++m_runGeneration;
    m_running = false;
    if (auto state = std::exchange(m_runState, {})) {
        state->cancelled.store(true, std::memory_order_release);
        {
            std::scoped_lock lk(state->stdoutMutex);
            wipeString(state->stdoutPending);
        }
        state->stdoutCv.notify_all();
        const pid_t pgid = state->pgid.exchange(0, std::memory_order_acq_rel);
        killPgidNow(pgid);
        ExtensionProcessLoop::instance().runBlocking([state](muzaiten::native::EventLoop &) {
            if (state->proc) {
                killPgidNow(state->proc->pid());
                state->proc.reset();
            }
        });
    } else if (m_processGroupId > 0) {
        killPgidNow(static_cast<pid_t>(m_processGroupId));
    }
    m_processGroupId = 0;
    wipeString(m_input);
}

void ExtensionProcess::killProcessGroup()
{
    pid_t pgid = static_cast<pid_t>(m_processGroupId);
    if (m_runState) {
        if (const pid_t live = m_runState->pgid.load(std::memory_order_acquire); live > 0) {
            pgid = live;
        }
        m_runState->cancelled.store(true, std::memory_order_release);
    }
    killPgidNow(pgid);
    if (auto state = m_runState) {
        ExtensionProcessLoop::instance().post([state](muzaiten::native::EventLoop &) {
            if (state->proc) {
                state->proc->killGroup(SIGTERM);
                state->proc->killGroup(SIGKILL);
            }
        });
    }
}

bool ExtensionProcess::running() const { return m_running; }
bool ExtensionProcess::idle() const
{
    return m_pending.empty() && m_cancelOutstanding.empty() && m_incoming.empty() && m_deferredResourceConsumed.empty();
}

bool ExtensionProcess::start()
{
    if (running()) return true;
    for (const auto &cap : m_manifest.status.granted) {
        if (std::ranges::find(m_manifest.status.capabilities, cap) == m_manifest.status.capabilities.end()
            && std::ranges::find(m_manifest.status.availableOptional, cap) == m_manifest.status.availableOptional.end()) {
            fail("undeclared_capability_grant");
            return false;
        }
    }
    for (const auto &directory : {m_data, m_state, m_cache}) {
        if (!muzaiten::native::ensureDir(std::filesystem::path(directory))) {
            fail("extension_directory_failed");
            return false;
        }
    }
    if (auto oldState = std::exchange(m_runState, {})) {
        oldState->cancelled.store(true, std::memory_order_release);
        killPgidNow(oldState->pgid.exchange(0, std::memory_order_acq_rel));
        ExtensionProcessLoop::instance().post([oldState](muzaiten::native::EventLoop &) {
            oldState->proc.reset();
        });
    }
    m_input.clear();
    m_inputOffset = 0;
    m_tombstones.clear();
    m_cancelOutstanding.clear();
    m_speculativeWire.clear();
    m_abandonedMedia.clear();
    m_deferredResourceConsumed.clear();
    clearIncoming();
    m_incomingRetired.clear();
    m_lastIncoming = m_nextId = 0;
    m_processGroupId = 0;
    m_logWindowStart = 0;
    m_logFrameCount = 0;
    m_stderrLine.clear();
    m_dropStderrLine = false;
    m_ready = m_stopping = m_failureReported = false;
    m_readScheduled = false;

    muzaiten::native::ProcessSpec spec;
    spec.executable = m_manifest.status.executable;
    spec.args = m_manifest.arguments;
    spec.workingDirectory = std::filesystem::path(m_data);
    spec.inheritEnvironment = false;
    spec.newProcessGroup = true;
    spec.killOnParentDeath = true;
    if (m_manifest.status.fileAccess() == "own") {
        auto limit = limitToOwnFiles(m_manifest, {m_data, m_state, m_cache});
        if (!limit) {
            fail("extension_file_limit_failed");
            return false;
        }
        spec.fileAccess = std::move(*limit);
        // The shared temporary directory is out of reach.
        spec.env.emplace_back("TMPDIR", m_cache);
    }
    if (environ != nullptr) {
        for (char **entry = environ; *entry != nullptr; ++entry) {
            const std::string_view sv(*entry);
            const size_t eq = sv.find('=');
            if (eq == std::string_view::npos || eq == 0) continue;
            const std::string_view key = sv.substr(0, eq);
            if (key == "HOME" || key == "PATH" || key == "LANG"
                || key.starts_with("LC_") || key.starts_with("XDG_")) {
                spec.env.emplace_back(std::string(key), std::string(sv.substr(eq + 1)));
            }
        }
    }
    spec.env.emplace_back("MUZAITEN_EXTENSION_DATA_DIR", m_data);
    spec.env.emplace_back("MUZAITEN_EXTENSION_STATE_DIR", m_state);
    spec.env.emplace_back("MUZAITEN_EXTENSION_CACHE_DIR", m_cache);
    static std::atomic<std::uint64_t> nextRun{0};
    m_timingRun = ++nextRun;
    if (PlaybackTiming::collecting || PlaybackTiming::enabled()) {
        spec.env.emplace_back("MUZAITEN_PLAYBACK_TIMING", "1");
    }

    auto state = std::make_shared<RunState>();
    m_runState = state;
    const std::uint64_t gen = ++m_runGeneration;
    m_running = true;
    m_helloDeadline = now() + 5000;
    m_timer.start();

    auto *ownerLoop = m_loop;
    const auto alive = m_alive.token();
    ExtensionProcessLoop::instance().post([this, ownerLoop, alive, state, gen, spec = std::move(spec)](muzaiten::native::EventLoop &loop) mutable {
        if (state->cancelled.load(std::memory_order_acquire)) {
            if (!alive.alive()) return;
            muzaiten::native::postGuarded(*ownerLoop, alive, [this, gen]() {
                if (m_runGeneration == gen) handleProcessExited();
            });
            return;
        }
        muzaiten::native::AsyncProcess::Callbacks callbacks;
        callbacks.onStdout = [this, ownerLoop, alive, state, gen](std::span<const uint8_t> data) {
            if (data.empty()) return;
            if (state->cancelled.load(std::memory_order_acquire)) return;
            {
                std::scoped_lock lk(state->stdoutMutex);
                if (state->cancelled.load(std::memory_order_acquire)) return;
                state->stdoutPending.append(reinterpret_cast<const char *>(data.data()), data.size());
            }
            state->stdoutCv.notify_all();
            if (!alive.alive()) {
                std::scoped_lock lk(state->stdoutMutex);
                wipeString(state->stdoutPending);
                return;
            }
            muzaiten::native::postGuarded(*ownerLoop, alive, [this, gen]() {
                if (m_runGeneration == gen) {
                    drainPendingStdout();
                }
            });
        };
        callbacks.onStderr = [this, ownerLoop, alive, state, gen](std::span<const uint8_t> data) {
            if (data.empty() || state->cancelled.load(std::memory_order_acquire)) return;
            std::string chunk(reinterpret_cast<const char *>(data.data()), data.size());
            if (!alive.alive()) return;
            muzaiten::native::postGuarded(*ownerLoop, alive, [this, gen, chunk = std::move(chunk)]() {
                if (m_runGeneration != gen) return;
                readTimingOutput(chunk);
            });
        };
        callbacks.onExit = [this, ownerLoop, alive, state, gen](int, int) {
            const pid_t pgid = state->pgid.exchange(0, std::memory_order_acq_rel);
            killPgidNow(pgid);
            state->exited.store(true, std::memory_order_release);
            state->stdoutCv.notify_all();
            ExtensionProcessLoop::instance().post([state](muzaiten::native::EventLoop &) {
                state->proc.reset();
            });
            if (!alive.alive()) return;
            muzaiten::native::postGuarded(*ownerLoop, alive, [this, gen]() {
                if (m_runGeneration == gen) handleProcessExited();
            });
        };

        auto started = muzaiten::native::AsyncProcess::start(loop, spec, std::move(callbacks));
        if (!started) {
            if (!alive.alive()) return;
            muzaiten::native::postGuarded(*ownerLoop, alive, [this, gen]() {
                if (m_runGeneration != gen) return;
                m_running = false;
                fail("extension_failed_to_start");
            });
            return;
        }
        const pid_t pid = (*started)->pid();
        state->pgid.store(pid, std::memory_order_release);
        state->proc = std::move(*started);
        if (state->cancelled.load(std::memory_order_acquire)) {
            killPgidNow(pid);
            state->proc->killGroup(SIGKILL);
            return;
        }
        if (!alive.alive()) return;
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, gen, pid]() {
            if (m_runGeneration != gen || !m_running || m_stopping || m_failureReported) {
                return;
            }
            if (pid > 0) m_processGroupId = static_cast<std::int64_t>(pid);
            using muzaiten::native::Json;
            Json hello{
                {"v", 1},
                {"type", "hello"},
                {"protocol_versions", ExtensionProtocol::versions},
                {"host_features", muzaiten::native::toJsonStringArray(ExtensionProtocol::features)},
                {"features", muzaiten::native::toJsonStringArray(m_manifest.negotiatedFeatures)},
                {"host", Json{{"name", "muzaiten"}, {"version", std::string(muzaiten::buildVersion)}}},
                {"granted", muzaiten::native::toJsonStringArray(m_manifest.status.granted)},
            };
            if (!m_manifest.status.settings.empty()) {
                hello["settings"] = m_effectiveSettings;
            }
            send(hello);
        });
    });
    return true;
}

void ExtensionProcess::drainPendingStdout()
{
    if (!m_runState) return;
    std::string chunk;
    {
        std::scoped_lock lk(m_runState->stdoutMutex);
        if (m_runState->stdoutPending.empty()) return;
        chunk = std::exchange(m_runState->stdoutPending, {});
    }
    handleStdoutChunk(std::move(chunk));
}

bool ExtensionProcess::waitForReadyRead(int timeoutMs)
{
    if (!m_runState || !m_running) return false;
    auto state = m_runState;
    bool hasData = false;
    {
        std::unique_lock lk(state->stdoutMutex);
        state->stdoutCv.wait_for(
            lk, std::chrono::milliseconds(std::max(0, timeoutMs)),
            [&] {
                return !state->stdoutPending.empty()
                    || state->cancelled.load(std::memory_order_acquire)
                    || state->exited.load(std::memory_order_acquire);
            });
        hasData = !state->stdoutPending.empty();
    }
    if (!hasData) return false;
    drainPendingStdout();
    return true;
}

void ExtensionProcess::handleProcessExited()
{
    m_running = false;
    m_ready = false;
    m_timer.stop();
    killProcessGroup();
    m_processGroupId = 0;
    clearIncoming();
    const auto ids = mapKeys(m_pending);
    for (const auto id : ids) finish(id, Async::Status::Failed, muzaiten::native::Json::object(), "extension_exited");
    failDeferredResourceConsumed(Async::Status::Failed, "extension_exited");
    if (!m_failureReported) {
        m_failureReported = true;
        if (stopped) stopped(m_stopping ? std::string() : std::string("extension_exited"), !m_stopping);
    }
}

void ExtensionProcess::readTimingOutput(std::string_view bytes)
{
    // Keep partial lines bounded and preserve record boundaries across pipe reads.
    const std::string &extIdUtf8 = m_manifest.status.id;
    for (char c : bytes) {
        if (c == '\n') {
            bool timingRecord = false;
            if (!m_dropStderrLine && m_stderrLine.starts_with("playback ")) {
                if (isValidTimingLine(m_stderrLine, extIdUtf8)) {
                    timingRecord = true;
                    if (PlaybackTiming::collecting) {
                        const auto fields = muzaiten::native::split(m_stderrLine, ' ', true);
                        double msVal = 0.0;
                        if (fields.size() >= 6) {
                            std::from_chars(fields[1].data(), fields[1].data() + fields[1].size(), msVal);
                            TimingHistory::instance().helper(m_timingRun, muzaiten::native::Json{
                                {"ms", msVal},
                                {"process", std::string(fields[2])},
                                {"correlation", std::string(fields[3])},
                                {"stage", std::string(fields[4])},
                                {"ok", fields[5] == "1"},
                            });
                        }
                    }
                    if (PlaybackTiming::enabled()) ::dprintf(PlaybackTiming::descriptor, "%s\n", m_stderrLine.c_str());
                }
            }
            if (!timingRecord && !m_dropStderrLine && !m_stderrLine.empty()) {
                std::string summary = "helper_stderr";
                for (const auto field : muzaiten::native::split(m_stderrLine, ' ', true)) {
                    if (!field.starts_with("reason=")) continue;
                    const auto reason = publicReason(std::string(field.substr(7)));
                    if (!reason.empty()) summary += " reason=" + reason;
                    break;
                }
                m_diagnostics->append(std::move(summary));
            }
            m_stderrLine.clear();
            m_dropStderrLine = false;
        } else if (m_stderrLine.size() >= 512) {
            m_dropStderrLine = true;
        } else if (!m_dropStderrLine) {
            m_stderrLine.push_back(c);
        }
    }
}

bool ExtensionProcess::send(const muzaiten::native::Json &message, std::uint64_t timingAttempt, bool sensitive)
{
    const auto dispatched = [timingAttempt, &message](bool ok) {
        if (timingAttempt) PlaybackTiming::record(timingAttempt,
            std::to_string(muzaiten::native::getInt64(message, "id", 0)),
            "resolve-dispatch", ok);
        return ok;
    };
    auto state = m_runState;
    if (!running() || !state) return dispatched(false);
    std::string line = muzaiten::native::dumpJson(message);
    line.push_back('\n');
    const std::size_t size = line.size();
    if (size > defaultLineLimit || state->pendingWriteBytes.load(std::memory_order_acquire) + size > 4 * defaultLineLimit) {
        if (sensitive) wipeString(line);
        dispatched(false);
        fail("extension_output_limit");
        return false;
    }
    state->pendingWriteBytes.fetch_add(size, std::memory_order_acq_rel);
    const std::uint64_t gen = m_runGeneration;
    auto *ownerLoop = m_loop;
    const auto alive = m_alive.token();
    ExtensionProcessLoop::instance().post(
        [this, ownerLoop, alive, state, gen, line = std::move(line), size, sensitive](muzaiten::native::EventLoop &) mutable {
            bool ok = false;
            bool processExited = false;
            if (!state->cancelled.load(std::memory_order_acquire) && state->proc) {
                if (!state->proc->isRunning()) {
                    processExited = true;
                } else {
                    ok = state->proc->writeStdin(line);
                    if (!ok && !state->proc->isRunning()) {
                        processExited = true;
                    }
                }
            }
            if (sensitive) wipeString(line);
            state->pendingWriteBytes.fetch_sub(size, std::memory_order_acq_rel);
            if (!ok && !processExited && !state->cancelled.load(std::memory_order_acquire) && alive.alive()) {
                // Allow a concurrent child exit to deliver extension_exited
                // before attributing a broken stdin pipe to extension_write_failed.
                muzaiten::native::postGuarded(*ownerLoop, alive, [this, ownerLoop, alive, gen]() {
                    if (m_runGeneration == gen && m_running && !m_stopping) {
                        ownerLoop->scheduleAfter(std::chrono::milliseconds(25), [this, alive, gen]() {
                            if (alive.alive() && m_runGeneration == gen && m_running && !m_stopping) {
                                fail("extension_write_failed");
                            }
                        });
                    }
                });
            }
        });
    return dispatched(true);
}

void ExtensionProcess::request(Async::RequestId id, std::string method, muzaiten::native::Json params, int timeoutMs,
                               Reply done, std::uint64_t timingAttempt, bool speculativeCleanup)
{
    if (m_stopping || m_failureReported) {
        done({id, 0, Async::Status::Failed, {}, {"extension_unavailable", "Extension is stopping or restarting"}});
        return;
    }
    if (!params.is_object()) params = muzaiten::native::Json::object();
    const auto purpose = muzaiten::native::getString(params, "purpose");
    const bool media = method == "media.resolve";
    const bool speculative = speculativeCleanup || (media && (purpose == "prefetch" || purpose == "prepare-next"));
    const auto leaseSlots = speculativeLeaseCount ? speculativeLeaseCount() : std::size_t{0};
    const bool protectPlay = speculative || !m_speculativeWire.empty() || leaseSlots > 0;
    const auto occupied = m_pending.size() + m_cancelOutstanding.size();
    const auto classification = classifyRequest(method, speculative, protectPlay);

    // Keep fire-and-forget staged-file cleanup bounded and deferred behind
    // foreground playback so it never crowds out media.resolve.
    if (method == "resource.consumed") {
        const bool defer = !m_ready
            || hasActiveForegroundPlayback()
            || !m_deferredResourceConsumed.empty()
            || inFlightResourceConsumedCount() >= maxInFlightResourceConsumed
            || occupied + leaseSlots + classification.reservedSlots >= pendingLimit;
        if (defer) {
            if (m_deferredResourceConsumed.size() >= maxDeferredResourceConsumed
                || m_nextId == extensionSafeInteger) {
                done({id, 0, Async::Status::Failed, {}, {"extension_busy", "Extension request limit reached"}});
                return;
            }
            m_deferredResourceConsumed.push_back(
                DeferredRequest{id, std::move(method), std::move(params), now() + timeoutMs, std::move(done)});
            return;
        }
    }

    if (occupied + leaseSlots + classification.reservedSlots >= pendingLimit
        || m_nextId == extensionSafeInteger) {
        const std::string code = speculative && !speculativeCleanup
            ? "capacity_exhausted" : "extension_busy";
        done({id, 0, Async::Status::Failed, {}, {code, "Extension request limit reached"}});
        return;
    }
    const std::int64_t wireId = ++m_nextId;
    if (speculative) m_speculativeWire.insert(wireId);
    if (timingAttempt) {
        if (PlaybackTiming::collecting)
            TimingHistory::instance().bind(timingAttempt, m_timingRun, std::to_string(wireId));
        PlaybackTiming::record(timingAttempt, PlaybackTiming::attemptToken(timingAttempt) + "/ext:" + m_manifest.status.id
                               + "/" + std::to_string(wireId), "resolve-link", true);
    }
    m_pending[wireId] = Pending{
        id, std::move(method), std::move(params), now() + timeoutMs, false, std::move(done),
        timingAttempt, static_cast<int>(classification.tier),
    };
    dispatch();
}

bool ExtensionProcess::hasActiveForegroundPlayback() const
{
    return std::ranges::any_of(m_pending, [](const auto &kv) {
        return kv.second.priorityTier == static_cast<int>(RequestPriorityTier::Playback)
            && kv.second.method == "media.resolve";
    });
}

std::size_t ExtensionProcess::inFlightResourceConsumedCount() const
{
    return static_cast<std::size_t>(std::ranges::count_if(m_pending, [](const auto &kv) {
        return kv.second.method == "resource.consumed";
    }));
}

void ExtensionProcess::flushDeferredResourceConsumed()
{
    if (!m_ready || m_stopping || m_failureReported || m_deferredResourceConsumed.empty()) return;
    if (hasActiveForegroundPlayback()) return;
    const auto alive = m_alive.token();
    const auto leaseSlots = speculativeLeaseCount ? speculativeLeaseCount() : std::size_t{0};
    bool promoted = false;
    while (!m_deferredResourceConsumed.empty()) {
        auto &front = m_deferredResourceConsumed.front();
        if (now() >= front.deadline) {
            auto expired = std::move(front);
            m_deferredResourceConsumed.pop_front();
            if (expired.done) {
                expired.done({expired.caller, 0, Async::Status::Failed, {},
                              {"timeout", "Extension request did not complete"}});
            }
            if (!alive.alive() || m_stopping || m_failureReported) return;
            continue;
        }
        const auto occupied = m_pending.size() + m_cancelOutstanding.size();
        if (inFlightResourceConsumedCount() >= maxInFlightResourceConsumed
            || occupied + leaseSlots + playbackReservedSlots >= pendingLimit
            || m_nextId == extensionSafeInteger) {
            break;
        }
        auto next = std::move(front);
        m_deferredResourceConsumed.pop_front();
        const std::int64_t wireId = ++m_nextId;
        m_pending[wireId] = Pending{
            next.caller, std::move(next.method), std::move(next.params), next.deadline, false,
            std::move(next.done), 0, static_cast<int>(RequestPriorityTier::Resource),
        };
        promoted = true;
    }
    if (promoted) dispatch();
}

void ExtensionProcess::failDeferredResourceConsumed(Async::Status status, const std::string &code)
{
    if (m_deferredResourceConsumed.empty()) return;
    auto queued = std::exchange(m_deferredResourceConsumed, {});
    const auto alive = m_alive.token();
    for (auto &item : queued) {
        if (item.done) {
            item.done({item.caller, 0, status, {}, {code, "Extension request did not complete"}});
        }
        if (!alive.alive()) return;
    }
}

void ExtensionProcess::dispatch()
{
    if (!m_ready) return;
    auto ids = mapKeys(m_pending);
    std::sort(ids.begin(), ids.end(), [this](std::int64_t a, std::int64_t b) {
        const auto &pa = m_pending.at(a);
        const auto &pb = m_pending.at(b);
        if (pa.priorityTier != pb.priorityTier) return pa.priorityTier < pb.priorityTier;
        return a < b;
    });
    for (const auto id : ids) {
        auto it = m_pending.find(id);
        if (it == m_pending.end() || it->second.sent) continue;
        if (now() >= it->second.deadline) {
            finish(id, Async::Status::Failed, muzaiten::native::Json::object(), "timeout");
            continue;
        }
        const muzaiten::native::Json message{
            {"v", 1},
            {"type", "request"},
            {"id", id},
            {"method", it->second.method},
            {"params", it->second.params},
            {"deadline_ms", std::max<std::int64_t>(1, it->second.deadline - now())},
        };
        it->second.sent = true;
        const bool isAuthAnswer = it->second.method == "auth.answer";
        if (isAuthAnswer && it->second.params.is_object()) it->second.params.erase("answer");
        if (!send(message, it->second.timingAttempt, isAuthAnswer)) return;
    }
}

void ExtensionProcess::finish(std::int64_t id, Async::Status status, muzaiten::native::Json value, std::string code,
                              std::string reason, std::optional<std::int64_t> retryAfterMs)
{
    auto it = m_pending.find(id);
    if (it == m_pending.end()) return;
    auto pending = std::move(it->second);
    m_pending.erase(it);
    if (pending.method == "auth.answer" && pending.params.is_object()) pending.params.erase("answer");
    if (!m_cancelOutstanding.contains(id)) m_speculativeWire.erase(id);
    if (pending.sent) remember(m_tombstones, id);
    if (pending.timingAttempt && PlaybackTiming::collecting && status == Async::Status::Ok) {
        const auto lease = extensionLeaseToken(value);
        if (!lease.empty()) {
            const std::string hex = muzaiten::native::sha256Hex(lease);
            TimingHistory::instance().bind(pending.timingAttempt, m_timingRun,
                                           "lease-" + hex.substr(0, 16));
        }
    }
    if (pending.timingAttempt)
        PlaybackTiming::record(pending.timingAttempt, std::to_string(id),
                               pending.sent ? "resolve-reply" : "resolve-dispatch",
                               status == Async::Status::Ok);
    Async::Result<muzaiten::native::Json> result;
    result.request = pending.caller;
    result.status = status;
    if (status == Async::Status::Ok) result.value = std::move(value);
    else {
        // Cleanup replaces the retired wire request before the callback can
        // claim its slot for another resolve.
        if ((code == "timeout" || code == "stale_connection")
            && pending.method == "media.resolve"
            && std::ranges::find(m_manifest.status.granted, std::string("lease")) != m_manifest.status.granted.end())
            releaseAbandonedMedia(pending.params, value);
        std::string message;
        if (code == "needs_sign_in" || code == "auth_expired")
            message = "Sign-in required. Open Accounts and activity to connect or sign in.";
        else if (pending.method == "media.resolve"
                 && (code != "extension_request_failed" || !reason.empty())) {
            if (code == "rendition_unavailable") {
                message = "Audio at the requested quality is unavailable";
                if (!reason.empty()) message += " (" + code + ": " + reason + ")";
                else message += " (" + code + ")";
            } else if (code == "unavailable" && isSystemicOrUpstreamReason(reason)) {
                message = "Extension playback is unavailable (" + reason + ")";
            } else if (code == "unavailable") {
                message = "This item is unavailable";
                if (!reason.empty()) message += " (" + code + ": " + reason + ")";
                else message += " (" + code + ")";
            } else {
                message = "Extension playback is unavailable";
                if (!reason.empty()) message += " (" + code + ": " + reason + ")";
                else message += " (" + code + ")";
            }
        } else message = "Extension request did not complete";
        result.error = {std::move(code), std::move(message)};
        result.error.reason = std::move(reason);
        result.error.retryAfterMs = retryAfterMs;
    }
    const auto alive = m_alive.token();
    if (pending.done) pending.done(std::move(result));
    if (alive.alive()) flushDeferredResourceConsumed();
}

void ExtensionProcess::terminate(std::int64_t id, Async::Status status, const std::string &code)
{
    const auto it = m_pending.find(id);
    if (it == m_pending.end()) return;
    const bool sent = it->second.sent;
    if (sent) {
        m_cancelOutstanding[id] = now() + 2000;
        if (it->second.method == "media.resolve"
            && std::ranges::find(m_manifest.status.granted, std::string("lease")) != m_manifest.status.granted.end())
            m_abandonedMedia[id] = it->second.params;
    }
    finish(id, status, muzaiten::native::Json::object(), code);
    if (sent && m_ready) send(muzaiten::native::Json{{"v", 1}, {"type", "cancel"}, {"id", id}});
}

void ExtensionProcess::releaseAbandonedMedia(const muzaiten::native::Json &params, const muzaiten::native::Json &value)
{
    using muzaiten::native::Json;
    if (!params.is_object() || params.empty() || !value.is_object() || value.empty()) return;
    const auto scope = ExtensionConnectionRef::read(params);
    const auto echoedScope = ExtensionConnectionRef::read(value);
    const auto occurrence = muzaiten::native::getString(params, "occurrence");
    if (occurrence.empty()) return;
    if (scope ? (echoedScope.has_value() && echoedScope != scope) : echoedScope.has_value()) return;
    const auto token = extensionLeaseToken(value);
    if (token.empty()) return;
    const auto purpose = muzaiten::native::getString(params, "purpose");
    const bool speculative = purpose == "prefetch" || purpose == "prepare-next";
    if (releaseAbandonedLease) {
        releaseAbandonedLease(token, occurrence, scope, speculative);
        return;
    }
    Json release = scope ? scope->toJson() : Json::object();
    release["lease"] = token;
    release["occurrence"] = occurrence;
    request(0, "lease.release", std::move(release), 2000, [](auto) {}, 0, speculative);
}

void ExtensionProcess::cancel(Async::RequestId request)
{
    for (const auto id : mapKeys(m_pending)) {
        const auto it = m_pending.find(id);
        if (it == m_pending.end() || it->second.caller != request) continue;
        terminate(id, Async::Status::Canceled, "canceled");
        return;
    }
    if (request == 0) return;
    for (auto it = m_deferredResourceConsumed.begin(); it != m_deferredResourceConsumed.end(); ++it) {
        if (it->caller != request) continue;
        auto canceled = std::move(*it);
        m_deferredResourceConsumed.erase(it);
        if (canceled.done) {
            canceled.done({canceled.caller, 0, Async::Status::Canceled, {},
                           {"canceled", "Extension request did not complete"}});
        }
        return;
    }
}

void ExtensionProcess::retireConnection(const ExtensionConnectionRef &connection)
{
    if (!m_ready) return;
    send(muzaiten::native::Json{{"v", 1}, {"type", "notify"}, {"name", "connection.retired"}, {"data", connection.toJson()}});
    for (const auto id : mapKeys(m_pending)) {
        const auto it = m_pending.find(id);
        if (it != m_pending.end() && ExtensionConnectionRef::read(it->second.params) == connection)
            terminate(id, Async::Status::Failed, "stale_connection");
    }
    std::vector<DeferredRequest> retired;
    std::deque<DeferredRequest> remaining;
    for (auto &item : m_deferredResourceConsumed) {
        if (ExtensionConnectionRef::read(item.params) == connection) retired.push_back(std::move(item));
        else remaining.push_back(std::move(item));
    }
    m_deferredResourceConsumed = std::move(remaining);
    const auto alive = m_alive.token();
    for (auto &item : retired) {
        if (item.done) {
            item.done({item.caller, 0, Async::Status::Failed, {},
                       {"stale_connection", "Extension request did not complete"}});
        }
        if (!alive.alive()) return;
    }
}

void ExtensionProcess::tick()
{
    if (!m_ready && now() >= m_helloDeadline) { fail("extension_hello_timeout"); return; }
    for (const auto id : mapKeys(m_pending)) {
        const auto it = m_pending.find(id);
        if (it != m_pending.end() && now() >= it->second.deadline)
            terminate(id, Async::Status::Failed, "timeout");
    }
    if (!m_deferredResourceConsumed.empty()) {
        const std::int64_t t = now();
        std::vector<DeferredRequest> expired;
        std::deque<DeferredRequest> remaining;
        for (auto &item : m_deferredResourceConsumed) {
            if (t >= item.deadline) expired.push_back(std::move(item));
            else remaining.push_back(std::move(item));
        }
        m_deferredResourceConsumed = std::move(remaining);
        const auto alive = m_alive.token();
        for (auto &item : expired) {
            if (item.done) {
                item.done({item.caller, 0, Async::Status::Failed, {},
                           {"timeout", "Extension request did not complete"}});
            }
            if (!alive.alive()) return;
        }
        flushDeferredResourceConsumed();
    }
    for (const auto id : mapKeys(m_incoming)) {
        const auto it = m_incoming.find(id);
        if (it != m_incoming.end() && it->second && !it->second->active())
            finishIncoming(id, muzaiten::native::Json::object(), "timeout");
    }
    forgetExpired(m_tombstones);
    forgetExpired(m_incomingRetired);
    for (const auto &[id, deadline] : m_cancelOutstanding) {
        if (deadline <= now()) { fail("extension_cancel_timeout"); return; }
    }
}

void ExtensionProcess::clearIncoming()
{
    for (const auto &[id, incoming] : m_incoming) incoming->retire();
    m_incoming.clear();
    m_sensitiveIncoming.clear();
}

void ExtensionProcess::finishIncoming(std::int64_t id, muzaiten::native::Json value, std::string code)
{
    using muzaiten::native::Json;
    const bool sensitive = m_sensitiveIncoming.erase(id) > 0;
    const auto it = m_incoming.find(id);
    if (it == m_incoming.end()) return;
    auto incoming = std::move(it->second);
    m_incoming.erase(it);
    if (!incoming) return;
    if (!incoming->active() && code != "canceled") code = "timeout";
    incoming->retire();
    remember(m_incomingRetired, id);
    Json reply{{"v", 1}, {"type", "reply"}, {"id", id}};
    if (code.empty()) reply["result"] = value.is_object() ? std::move(value) : Json::object();
    else reply["error"] = Json{{"code", code}};
    send(reply, 0, sensitive);
}

void ExtensionProcess::receiveRequest(const muzaiten::native::Json &message)
{
    using muzaiten::native::Json;
    std::int64_t id = 0, deadline = 0;
    const auto method = muzaiten::native::getString(message, "method");
    const Json *params = muzaiten::native::findField(message, "params");
    if (!extensionPositiveInteger(muzaiten::native::getValue(message, "id"), id) || id <= m_lastIncoming
        || !extensionPositiveInteger(muzaiten::native::getValue(message, "deadline_ms"), deadline)
        || method.empty() || method.size() > 128 || params == nullptr || !params->is_object() || m_incoming.size() >= pendingLimit) {
        fail("extension_protocol_error");
        return;
    }
    m_lastIncoming = id;
    auto incoming = std::make_shared<Incoming>(std::min<std::int64_t>(deadline, 8000));
    m_incoming[id] = incoming;
    if (method == "secrets.get" || method == "secrets.put")
        m_sensitiveIncoming.insert(id);
    if (!requested) { finishIncoming(id, Json::object(), "unknown_method"); return; }
    requested(method, *params, incoming, [this, alive = m_alive.token(), id, weak = std::weak_ptr(incoming)](Json data, std::string code) {
        if (!alive.alive()) return;
        const auto it = m_incoming.find(id);
        if (it != m_incoming.end() && it->second == weak.lock()) finishIncoming(id, std::move(data), std::move(code));
    });
}

void ExtensionProcess::handleStdoutChunk(std::string chunk)
{
    if (m_stopping || m_failureReported) {
        wipeString(chunk);
        wipeString(m_input);
        m_inputOffset = 0;
        return;
    }
    const auto activeLineLimit = [&] {
        for (const auto &[wireId, p] : m_pending) {
            if (p.sent && (p.method == "actions.invoke" || p.method == "playlists.read")) {
                return bulkLineLimit;
            }
        }
        return defaultLineLimit;
    };
    const std::size_t currentLimit = activeLineLimit();
    const std::size_t buffered = m_input.size() - m_inputOffset;
    if (chunk.size() + buffered > 2 * currentLimit) {
        wipeString(chunk);
        wipeString(m_input);
        m_inputOffset = 0;
        fail("extension_protocol_error");
        return;
    }
    m_input.append(chunk);
    wipeString(chunk);
    readOutput();
}

void ExtensionProcess::readOutput()
{
    if (m_stopping || m_failureReported) {
        wipeString(m_input);
        m_inputOffset = 0;
        return;
    }
    const auto activeLineLimit = [&] {
        for (const auto &[wireId, p] : m_pending) {
            if (p.sent && (p.method == "actions.invoke" || p.method == "playlists.read")) {
                return bulkLineLimit;
            }
        }
        return defaultLineLimit;
    };
    const auto compactInput = [&] {
        if (m_inputOffset == 0) return;
        if (m_inputOffset >= m_input.size()) {
            m_input.clear();
            m_inputOffset = 0;
        } else if (m_inputOffset >= 65536) {
            m_input.erase(0, m_inputOffset);
            m_inputOffset = 0;
        }
    };
    std::size_t consumed = 0;
    std::size_t newline = std::string::npos;
    while ((newline = m_input.find('\n', m_inputOffset)) != std::string::npos) {
        const std::size_t lineStart = m_inputOffset;
        const std::size_t lineLen = newline - lineStart;
        if (lineLen + 1 > activeLineLimit()) {
            wipeString(m_input);
            m_inputOffset = 0;
            fail("extension_protocol_error");
            return;
        }
        const std::string_view lineSv(m_input.data() + lineStart, lineLen);
        const bool validUtf8 = muzaiten::native::isValidUtf8(lineSv);
        auto parsed = validUtf8
            ? muzaiten::native::parseJson(lineSv)
            : std::expected<muzaiten::native::Json, std::string>(std::unexpected("invalid utf-8"));
        // Advance cursor before receive() so re-entrant reads never re-parse this frame.
        m_inputOffset = newline + 1;
        consumed += lineLen + 1;
        if (!parsed || !parsed->is_object()) {
            wipeString(m_input);
            m_inputOffset = 0;
            fail("extension_protocol_error");
            return;
        }
        const muzaiten::native::Json &obj = *parsed;
        if (muzaiten::native::getString(obj, "type") == "request"
            && muzaiten::native::getString(obj, "method") == "secrets.put"
            && lineStart + lineLen <= m_input.size()) {
            sodium_memzero(m_input.data() + lineStart, lineLen);
        }
        receive(obj, lineLen + 1);
        if (m_failureReported || m_stopping) {
            wipeString(m_input);
            m_inputOffset = 0;
            return;
        }
        if (consumed >= 256 * 1024 && m_input.find('\n', m_inputOffset) != std::string::npos) {
            compactInput();
            if (!m_readScheduled) {
                m_readScheduled = true;
                muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] {
                    m_readScheduled = false;
                    readOutput();
                });
            }
            return;
        }
    }
    compactInput();
    if (m_input.size() - m_inputOffset >= activeLineLimit()) {
        wipeString(m_input);
        m_inputOffset = 0;
        fail("extension_protocol_error");
        return;
    }
}

void ExtensionProcess::receive(const muzaiten::native::Json &message, std::size_t lineBytes)
{
    using muzaiten::native::Json;
    if (const Json *v = muzaiten::native::findField(message, "v");
        v == nullptr || !v->is_number() || muzaiten::native::getInt(*v) != 1) {
        fail("extension_protocol_error");
        return;
    }
    const std::string type = muzaiten::native::getString(message, "type");
    if (!m_ready) {
        if (lineBytes > defaultLineLimit) { fail("extension_protocol_error"); return; }
        const Json identity = muzaiten::native::getObjectOrEmpty(message, "extension");
        const Json *selectedPtr = muzaiten::native::findField(message, "protocol_version");
        const auto selectedInt = selectedPtr != nullptr ? muzaiten::native::getInt(*selectedPtr) : std::nullopt;
        const auto containsVersion = [](const Json &arr, int ver) {
            if (!arr.is_array()) return false;
            return std::ranges::any_of(arr, [ver](const Json &el) {
                return muzaiten::native::getInt(el) == ver;
            });
        };
        if (type != "hello" || !selectedInt.has_value()
            || !containsVersion(ExtensionProtocol::versions, *selectedInt)
            || !containsVersion(m_manifest.protocolVersions, *selectedInt)
            || muzaiten::native::getString(identity, "id") != m_manifest.status.id
            || muzaiten::native::getString(identity, "version") != m_manifest.status.version) {
            fail("protocol_mismatch"); return;
        }
        const Json *capsPtr = muzaiten::native::getArray(message, "capabilities");
        if (capsPtr == nullptr) { fail("protocol_mismatch"); return; }
        std::vector<std::string> capabilities;
        capabilities.reserve(capsPtr->size());
        for (const auto &v : *capsPtr) capabilities.push_back(muzaiten::native::getString(v).value_or(std::string{}));
        auto expected = m_manifest.status.granted;
        std::ranges::sort(capabilities);
        std::ranges::sort(expected);
        if (capabilities != expected) { fail("protocol_mismatch"); return; }
        m_ready = true;
        dispatch();
        flushDeferredResourceConsumed();
        if (m_ready && becameReady) becameReady();
        return;
    }
    if (type == "reply") {
        std::int64_t id = 0;
        if (!extensionPositiveInteger(muzaiten::native::getValue(message, "id"), id)) { fail("extension_protocol_error"); return; }
        const Json *resultField = muzaiten::native::findField(message, "result");
        const Json *errorField = muzaiten::native::findField(message, "error");
        if ((resultField != nullptr) == (errorField != nullptr)
            || (resultField != nullptr && !resultField->is_object())
            || (errorField != nullptr
                && (!errorField->is_object() || muzaiten::native::getString(*errorField, "code").empty()))) {
            fail("extension_protocol_error"); return;
        }
        const Json value = (resultField != nullptr && resultField->is_object()) ? *resultField : Json::object();
        if (m_tombstones.contains(id) || m_cancelOutstanding.contains(id)) {
            m_cancelOutstanding.erase(id);
            m_speculativeWire.erase(id);
            Json abandonedParams = Json::object();
            if (const auto abIt = m_abandonedMedia.find(id); abIt != m_abandonedMedia.end()) {
                abandonedParams = std::move(abIt->second);
                m_abandonedMedia.erase(abIt);
            }
            releaseAbandonedMedia(abandonedParams, value);
            flushDeferredResourceConsumed();
            return;
        }
        const auto pendingIt = m_pending.find(id);
        if (pendingIt == m_pending.end() || !pendingIt->second.sent) { fail("extension_protocol_error"); return; }
        const std::string pendingMethod = pendingIt->second.method;
        const std::int64_t pendingDeadline = pendingIt->second.deadline;
        const Json pendingParams = pendingIt->second.params;
        const bool isBulkMethod = pendingMethod == "actions.invoke" || pendingMethod == "playlists.read";
        if (lineBytes > defaultLineLimit && !isBulkMethod) {
            fail("extension_protocol_error");
            return;
        }
        if (now() >= pendingDeadline) {
            finish(id, Async::Status::Failed, value, "timeout");
            return;
        }
        const bool success = resultField != nullptr;
        const auto scope = ExtensionConnectionRef::read(pendingParams);
        if (success && scope && ExtensionConnectionRef::read(value) != scope) {
            finish(id, Async::Status::Failed, value, "stale_connection");
            return;
        }
        const Json wireError = (errorField != nullptr && errorField->is_object()) ? *errorField : Json::object();
        const auto code = success ? std::string() : requestError(pendingMethod, wireError, scope);
        std::optional<std::int64_t> retryAfter;
        if (!success && wireError.contains("retry_after_ms")) {
            std::int64_t delay = 0;
            if (code == "capacity_exhausted") {
                if (!extensionPositiveInteger(muzaiten::native::getValue(wireError, "retry_after_ms"), delay)
                    || delay > 60000) {
                    fail("extension_protocol_error");
                    return;
                }
                retryAfter = delay;
            } else if (extensionPositiveInteger(muzaiten::native::getValue(wireError, "retry_after_ms"), delay)) {
                constexpr std::int64_t kMaxNonCapacityRetryAfterMs = 300000;
                retryAfter = std::min(delay, kMaxNonCapacityRetryAfterMs);
            }
        }
        if (accountReply && (success || code == "needs_sign_in" || code == "auth_expired"))
            accountReply(pendingMethod, scope, code);
        finish(id, success ? Async::Status::Ok : Async::Status::Failed, value, code,
               success ? std::string() : publicReason(muzaiten::native::getString(wireError, "reason")), retryAfter);
    } else if (lineBytes > defaultLineLimit) {
        fail("extension_protocol_error");
    } else if (type == "ack") {
        std::int64_t sequence = 0;
        if (!extensionPositiveInteger(muzaiten::native::getValue(message, "seq"), sequence)) { fail("extension_protocol_error"); return; }
        if (acknowledged) acknowledged(sequence);
    } else if (type == "request") {
        receiveRequest(message);
    } else if (type == "cancel") {
        std::int64_t id = 0;
        if (!extensionPositiveInteger(muzaiten::native::getValue(message, "id"), id)
            || (!m_incoming.contains(id) && !m_incomingRetired.contains(id))) {
            fail("extension_protocol_error"); return;
        }
        finishIncoming(id, Json::object(), "canceled");
    } else if (type == "notify") {
        const auto name = muzaiten::native::getString(message, "name");
        const Json *data = muzaiten::native::getObject(message, "data");
        if (data == nullptr
            || (name != "status" && name != "work.status" && name != "lease.invalidated")) {
            fail("extension_protocol_error"); return;
        }
        if (name == "status" && !data->contains("capability")) {
            const auto state = muzaiten::native::getString(*data, "state");
            if (state != "ready" && state != "needs-attention" && state != "unavailable") {
                fail("extension_protocol_error"); return;
            }
        }
        if (notified) notified(name, *data);
    } else if (type == "log") {
        const std::int64_t t = now();
        if (m_logWindowStart == 0 || t - m_logWindowStart >= 1000) {
            m_logWindowStart = t;
            m_logFrameCount = 0;
        }
        if (++m_logFrameCount > maxLogFramesPerSecond) {
            fail("extension_protocol_error");
            return;
        }
    } else {
        fail("extension_protocol_error");
    }
}

bool ExtensionProcess::sendEvent(std::int64_t sequence, const muzaiten::native::Json &data)
{
    return m_ready && send(muzaiten::native::Json{
        {"v", 1},
        {"type", "event"},
        {"seq", sequence},
        {"name", "playback.session"},
        {"data", data.is_object() ? data : muzaiten::native::Json::object()},
    });
}

void ExtensionProcess::fail(const std::string &code)
{
    if (m_failureReported) return;
    diagnostic(code);
    m_failureReported = true;
    m_ready = false;
    m_timer.stop();
    clearIncoming();
    if (running()) killProcessGroup();
    const auto ids = mapKeys(m_pending);
    for (const auto id : ids) finish(id, Async::Status::Failed, muzaiten::native::Json::object(), code);
    failDeferredResourceConsumed(Async::Status::Failed, code);
    if (stopped) stopped(code, true);
}

void ExtensionProcess::diagnostic(const std::string &code)
{
    const auto logPath = std::filesystem::path(m_cache) / "host.log";
    std::string bytes;
    if (const int rfd = ::open(logPath.c_str(), O_RDONLY | O_CLOEXEC); rfd >= 0) {
        struct stat st{};
        if (::fstat(rfd, &st) == 0 && S_ISREG(st.st_mode)) {
            if (st.st_size > 64 * 1024) {
                (void)::lseek(rfd, st.st_size - 64 * 1024, SEEK_SET);
            }
            char buf[8192];
            while (bytes.size() < 64 * 1024) {
                const ssize_t n = ::read(rfd, buf, std::min(sizeof(buf), static_cast<size_t>(64 * 1024) - bytes.size()));
                if (n > 0) bytes.append(buf, static_cast<size_t>(n));
                else if (n < 0 && errno == EINTR) continue;
                else break;
            }
        }
        ::close(rfd);
    }
    bytes += std::to_string(wallNowMs()) + ' ' + code + '\n';
    if (bytes.size() > 64 * 1024) {
        bytes.erase(0, bytes.size() - 64 * 1024);
    }
    const int wfd = ::open(logPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (wfd >= 0) {
        (void)::fchmod(wfd, 0600);
        size_t off = 0;
        while (off < bytes.size()) {
            const ssize_t n = ::write(wfd, bytes.data() + off, bytes.size() - off);
            if (n > 0) off += static_cast<size_t>(n);
            else if (n < 0 && errno == EINTR) continue;
            else break;
        }
        ::close(wfd);
    }
}

void ExtensionProcess::stop()
{
    m_stopping = true;
    m_ready = false;
    m_timer.stop();
    clearIncoming();
    const auto ids = mapKeys(m_pending);
    for (const auto id : ids) finish(id, Async::Status::Canceled, muzaiten::native::Json::object(), "canceled");
    failDeferredResourceConsumed(Async::Status::Canceled, "canceled");
    if (running()) killProcessGroup();
}
