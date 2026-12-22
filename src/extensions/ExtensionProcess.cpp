#include "extensions/ExtensionProcess.h"
#include "core/JsonQt.h"
#include "extensions/ExtensionSecrets.h"
#include "core/PlaybackTiming.h"
#include "core/Version.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Process.h"
#include "native/Utf8.h"

#include <sodium.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <future>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#ifdef Q_OS_UNIX
#include <csignal>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

extern char **environ;

namespace {
constexpr qsizetype defaultLineLimit = 1024 * 1024;
constexpr qsizetype bulkLineLimit = 16 * 1024 * 1024;
constexpr int pendingLimit = 16;
constexpr qint64 lateReplyMs = 120000;
constexpr int maxLogFramesPerSecond = 256;

qint64 now() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
qint64 wallNowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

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
            loop->post([loop, fn = std::move(fn), done = std::move(done)]() mutable {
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
#ifdef Q_OS_UNIX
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
void remember(QHash<qint64, qint64> &retired, qint64 id)
{
    if (retired.size() >= 256) {
        auto oldest = std::min_element(retired.begin(), retired.end());
        retired.erase(oldest);
    }
    retired.insert(id, now() + lateReplyMs);
}
void forgetExpired(QHash<qint64, qint64> &retired)
{
    for (auto it = retired.begin(); it != retired.end();) {
        if (it.value() <= now()) it = retired.erase(it); else ++it;
    }
}
bool isSystemicOrUpstreamReason(const QString &reason)
{
    using namespace Qt::StringLiterals;
    return reason == "upstream_request_failed"_L1
        || reason == "player_js_missing"_L1
        || reason == "player_js_unsupported"_L1
        || reason == "challenge_solver_unavailable"_L1
        || reason == "sig_solve_failed"_L1
        || reason == "n_solve_failed"_L1
        || reason == "unexpected_response"_L1
        || reason == "local_storage"_L1;
}
}

QString ExtensionProcess::publicReason(const QString &value)
{
    static constexpr std::array kPublicReasons = {
        QLatin1StringView("below_floor"),
        QLatin1StringView("player_declined"),
        QLatin1StringView("upstream_request_failed"),
        QLatin1StringView("player_js_missing"),
        QLatin1StringView("player_js_unsupported"),
        QLatin1StringView("challenge_solver_unavailable"),
        QLatin1StringView("sig_solve_failed"),
        QLatin1StringView("n_solve_failed"),
        QLatin1StringView("bad_signature_cipher"),
        QLatin1StringView("unexpected_response"),
        QLatin1StringView("local_storage"),
    };
    for (const auto allowed : kPublicReasons) {
        if (value == allowed) return value;
    }
    return {};
}

QString ExtensionProcess::requestError(const QString &method, const muzaiten::native::Json &error,
                                       const std::optional<ExtensionConnectionRef> &scope)
{
    using namespace Qt::StringLiterals;
    namespace jsonqt = muzaiten::jsonqt;
    const bool resource = method == "resource.fetch"_L1 || method == "resource.consumed"_L1;
    const bool mediaOrLease = method == "media.resolve"_L1 || method == "lease.check"_L1 || method == "lease.release"_L1;
    const bool playlistWrite = method == "playlists.list"_L1 || method == "playlists.read"_L1
        || method == "playlists.apply_diff"_L1 || method == "track.feedback"_L1;
    const bool radio = method == "radio.start"_L1 || method == "radio.next"_L1 || method == "radio.tune"_L1;
    const bool accounts = method == "accounts.list"_L1 || method == "accounts.switch"_L1;
    const bool actions = method == "actions.invoke"_L1;
    const bool catalogue = method == "catalogue.page"_L1 || method == "catalogue.search"_L1 || method == "catalogue.detail"_L1;
    if ((jsonqt::hasField(error, "connection") || jsonqt::hasField(error, "generation"))
        && ExtensionConnectionRef::read(error) != scope) return QStringLiteral("stale_connection");
    const auto code = jsonqt::qstr(error, "code");
    if (code == "needs_sign_in"_L1 || code == "auth_expired"_L1) return code;
    if (resource || mediaOrLease || playlistWrite || radio || accounts || actions || catalogue) {
        if (catalogue && code == "degraded"_L1) return code;
        if (resource && (code == "resource_unavailable"_L1 || code == "stale_ticket"_L1)) return code;
        if (mediaOrLease && (code == "rendition_unavailable"_L1 || code == "lease_unavailable"_L1
                             || code == "source_unavailable"_L1 || code == "capacity_exhausted"_L1
                             || code == "prefetch_declined"_L1 || code == "po_token_unavailable"_L1
                             || code == "sabr_error"_L1 || code == "sabr_protection_blocked"_L1)) return code;
        if (playlistWrite && (code == "revision_conflict"_L1 || code == "playlist_not_found"_L1
                              || code == "read_only_playlist"_L1 || code == "invalid_diff"_L1)) return code;
        if (radio && (code == "radio_unavailable"_L1 || code == "unknown_session"_L1
                      || code == "invalid_chip"_L1)) return code;
        for (const auto &known : {QStringLiteral("unknown_item"), QStringLiteral("stale_cursor"),
                 QStringLiteral("stale_connection"),
                 QStringLiteral("upstream_unavailable"),
                 QStringLiteral("storage_unavailable"), QStringLiteral("unavailable"), QStringLiteral("canceled"),
                 QStringLiteral("capability_denied"), QStringLiteral("busy"), QStringLiteral("unknown_destination")})
            if (code == known) return known;
    }
    return QStringLiteral("extension_request_failed");
}
ExtensionProcess::Incoming::Incoming(qint64 deadlineMs) : deadline(now() + deadlineMs) {}
qint64 ExtensionProcess::Incoming::remainingMs() const { return std::max<qint64>(0, deadline - now()); }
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
    std::atomic<qsizetype> pendingWriteBytes{0};
    std::mutex stdoutMutex;
    std::condition_variable stdoutCv;
    QByteArray stdoutPending;

    ~RunState() { ExtensionSecrets::wipe(stdoutPending); }
};

ExtensionProcess::ExtensionProcess(ExtensionManifest manifest, QString data, QString state,
                                   QString cache, std::shared_ptr<ExtensionDiagnostics> diagnostics,
                                   muzaiten::native::Json effectiveSettings, muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent()),
      m_manifest(std::move(manifest)), m_data(std::move(data)),
      m_state(std::move(state)), m_cache(std::move(cache)), m_timer(*m_loop),
      m_diagnostics(std::move(diagnostics))
{
    if (!m_manifest.status.settings.isEmpty()) {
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
            ExtensionSecrets::wipe(state->stdoutPending);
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
    ExtensionSecrets::wipe(m_input);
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
bool ExtensionProcess::idle() const { return m_pending.isEmpty() && m_cancelOutstanding.isEmpty() && m_incoming.isEmpty(); }
bool ExtensionProcess::start()
{
    if (running()) return true;
    for (const auto &cap : m_manifest.status.granted) {
        if (!m_manifest.status.capabilities.contains(cap)
            && !m_manifest.status.availableOptional.contains(cap)) {
            fail(QStringLiteral("undeclared_capability_grant"));
            return false;
        }
    }
    for (const auto &directory : {m_data, m_state, m_cache}) {
        if (!muzaiten::native::ensureDir(std::filesystem::path(directory.toStdString()))) {
            fail(QStringLiteral("extension_directory_failed"));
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
    spec.executable = m_manifest.status.executable.toStdString();
    spec.args.reserve(static_cast<size_t>(m_manifest.arguments.size()));
    for (const QString &arg : m_manifest.arguments) {
        spec.args.push_back(arg.toStdString());
    }
    spec.workingDirectory = std::filesystem::path(m_data.toStdString());
    spec.inheritEnvironment = false;
    spec.newProcessGroup = true;
    spec.killOnParentDeath = true;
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
    spec.env.emplace_back("MUZAITEN_EXTENSION_DATA_DIR", m_data.toStdString());
    spec.env.emplace_back("MUZAITEN_EXTENSION_STATE_DIR", m_state.toStdString());
    spec.env.emplace_back("MUZAITEN_EXTENSION_CACHE_DIR", m_cache.toStdString());
    static std::atomic<quint64> nextRun{0};
    m_timingRun = ++nextRun;
    if (PlaybackTiming::collecting || PlaybackTiming::enabled()) {
        spec.env.emplace_back("MUZAITEN_PLAYBACK_TIMING", "1");
    }

    auto state = std::make_shared<RunState>();
    m_runState = state;
    const quint64 gen = ++m_runGeneration;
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
                state->stdoutPending.append(reinterpret_cast<const char *>(data.data()),
                                            static_cast<qsizetype>(data.size()));
            }
            state->stdoutCv.notify_all();
            if (!alive.alive()) {
                std::scoped_lock lk(state->stdoutMutex);
                ExtensionSecrets::wipe(state->stdoutPending);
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
            QByteArray chunk(reinterpret_cast<const char *>(data.data()), static_cast<qsizetype>(data.size()));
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
                fail(QStringLiteral("extension_failed_to_start"));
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
            if (pid > 0) m_processGroupId = static_cast<qint64>(pid);
            namespace jsonqt = muzaiten::jsonqt;
            using muzaiten::native::Json;
            Json hello{
                {"v", 1},
                {"type", "hello"},
                {"protocol_versions", ExtensionProtocol::versions},
                {"host_features", jsonqt::toJsonStringArray(ExtensionProtocol::features)},
                {"features", jsonqt::toJsonStringArray(m_manifest.negotiatedFeatures)},
                {"host", Json{{"name", "muzaiten"}, {"version", std::string(muzaiten::buildVersion)}}},
                {"granted", jsonqt::toJsonStringArray(m_manifest.status.granted)},
            };
            if (!m_manifest.status.settings.isEmpty()) {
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
    QByteArray chunk;
    {
        std::scoped_lock lk(m_runState->stdoutMutex);
        if (m_runState->stdoutPending.isEmpty()) return;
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
                return !state->stdoutPending.isEmpty()
                    || state->cancelled.load(std::memory_order_acquire)
                    || state->exited.load(std::memory_order_acquire);
            });
        hasData = !state->stdoutPending.isEmpty();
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
    const auto ids = m_pending.keys();
    for (const auto id : ids) finish(id, Async::Status::Failed, muzaiten::native::Json::object(), QStringLiteral("extension_exited"));
    if (!m_failureReported) {
        m_failureReported = true;
        if (stopped) stopped(m_stopping ? QString() : QStringLiteral("extension_exited"), !m_stopping);
    }
}

void ExtensionProcess::readTimingOutput(const QByteArray &bytes)
{
    // Keep partial lines bounded and preserve record boundaries across pipe reads.
    const std::string extIdUtf8 = m_manifest.status.id.toStdString();
    for (char c : bytes) {
        if (c == '\n') {
            bool timingRecord = false;
            if (!m_dropStderrLine && m_stderrLine.startsWith("playback ")) {
                const std::string_view lineView(m_stderrLine.constData(), static_cast<size_t>(m_stderrLine.size()));
                if (isValidTimingLine(lineView, extIdUtf8)) {
                    timingRecord = true;
                    if (PlaybackTiming::collecting) {
                        const auto fields = m_stderrLine.split(' ');
                        TimingHistory::instance().helper(m_timingRun, muzaiten::native::Json{
                            {"ms", fields[1].toDouble()},
                            {"process", muzaiten::jsonqt::jstr(fields[2])},
                            {"correlation", muzaiten::jsonqt::jstr(fields[3])},
                            {"stage", muzaiten::jsonqt::jstr(fields[4])},
                            {"ok", fields[5] == "1"},
                        });
                    }
                    if (PlaybackTiming::enabled()) ::dprintf(PlaybackTiming::descriptor, "%s\n", m_stderrLine.constData());
                }
            }
            if (!timingRecord && !m_dropStderrLine && !m_stderrLine.isEmpty()) {
                QString summary = QStringLiteral("helper_stderr");
                for (const auto &field : m_stderrLine.split(' ')) {
                    if (!field.startsWith("reason=")) continue;
                    const auto reason = publicReason(QString::fromLatin1(field.sliced(7)));
                    if (!reason.isEmpty()) summary += QStringLiteral(" reason=") + reason;
                    break;
                }
                m_diagnostics->append(std::move(summary));
            }
            m_stderrLine.clear();
            m_dropStderrLine = false;
        } else if (m_stderrLine.size() >= 512) {
            m_dropStderrLine = true;
        } else if (!m_dropStderrLine) {
            m_stderrLine.append(c);
        }
    }
}

bool ExtensionProcess::send(const muzaiten::native::Json &message, quint64 timingAttempt, bool sensitive)
{
    const auto dispatched = [timingAttempt, &message](bool ok) {
        if (timingAttempt) PlaybackTiming::record(timingAttempt, QByteArray::number(muzaiten::jsonqt::int64Field(message, "id", 0)),
                                                 "resolve-dispatch", ok);
        return ok;
    };
    auto state = m_runState;
    if (!running() || !state) return dispatched(false);
    QByteArray line = muzaiten::jsonqt::toJsonBytes(message);
    line.append('\n');
    const qsizetype size = line.size();
    if (size > defaultLineLimit || state->pendingWriteBytes.load(std::memory_order_acquire) + size > 4 * defaultLineLimit) {
        if (sensitive) ExtensionSecrets::wipe(line);
        dispatched(false);
        fail(QStringLiteral("extension_output_limit"));
        return false;
    }
    state->pendingWriteBytes.fetch_add(size, std::memory_order_acq_rel);
    const quint64 gen = m_runGeneration;
    auto *ownerLoop = m_loop;
    const auto alive = m_alive.token();
    ExtensionProcessLoop::instance().post(
        [this, ownerLoop, alive, state, gen, line = std::move(line), size, sensitive](muzaiten::native::EventLoop &) mutable {
            bool ok = false;
            if (!state->cancelled.load(std::memory_order_acquire) && state->proc) {
                ok = state->proc->writeStdin(
                    std::string_view(line.constData(), static_cast<size_t>(line.size())));
            }
            if (sensitive) ExtensionSecrets::wipe(line);
            state->pendingWriteBytes.fetch_sub(size, std::memory_order_acq_rel);
            if (!ok && !state->cancelled.load(std::memory_order_acquire) && alive.alive()) {
                muzaiten::native::postGuarded(*ownerLoop, alive, [this, gen]() {
                    if (m_runGeneration == gen && m_running && !m_stopping) {
                        fail(QStringLiteral("extension_write_failed"));
                    }
                });
            }
        });
    return dispatched(true);
}
void ExtensionProcess::request(Async::RequestId id, QString method, muzaiten::native::Json params, int timeoutMs, Reply done, quint64 timingAttempt, bool speculativeCleanup)
{
    if (m_stopping || m_failureReported) {
        done({id, 0, Async::Status::Failed, {}, {QStringLiteral("extension_unavailable"), QStringLiteral("Extension is stopping or restarting")}});
        return;
    }
    if (!params.is_object()) params = muzaiten::native::Json::object();
    const auto purpose = muzaiten::jsonqt::qstr(params, "purpose");
    const bool media = method == QStringLiteral("media.resolve");
    const bool speculative = speculativeCleanup || (media && (purpose == QStringLiteral("prefetch")
        || purpose == QStringLiteral("prepare-next")));
    const bool foreground = media && !speculative;
    const auto leaseSlots = speculativeLeaseCount ? speculativeLeaseCount() : 0;
    // Each speculative lease can exchange its credit for a release. One further
    // wire ID is available for playback while those releases or cancels settle.
    const bool protectPlay = speculative || !m_speculativeWire.isEmpty() || leaseSlots > 0;
    const auto occupied = m_pending.size() + m_cancelOutstanding.size();
    if (occupied + leaseSlots + (protectPlay && !foreground && !speculativeCleanup ? 1 : 0) >= pendingLimit
        || m_nextId == extensionSafeInteger) {
        const auto code = speculative && !speculativeCleanup
            ? QStringLiteral("capacity_exhausted") : QStringLiteral("extension_busy");
        done({id, 0, Async::Status::Failed, {}, {code, QStringLiteral("Extension request limit reached")}});
        return;
    }
    const qint64 wireId = ++m_nextId;
    if (speculative) m_speculativeWire.insert(wireId);
    if (timingAttempt) {
        if (PlaybackTiming::collecting)
            TimingHistory::instance().bind(timingAttempt, m_timingRun, QByteArray::number(wireId));
        PlaybackTiming::record(timingAttempt, PlaybackTiming::attemptToken(timingAttempt) + "/ext:" + m_manifest.status.id.toUtf8()
                               + "/" + QByteArray::number(wireId), "resolve-link", true);
    }
    m_pending.insert(wireId, Pending{id, std::move(method), std::move(params), now() + timeoutMs, false, std::move(done), timingAttempt});
    dispatch();
}
void ExtensionProcess::dispatch()
{
    if (!m_ready) return;
    auto ids = m_pending.keys();
    std::sort(ids.begin(), ids.end());
    for (const auto id : ids) {
        auto it = m_pending.find(id);
        if (it == m_pending.end() || it->sent) continue;
        if (now() >= it->deadline) {
            finish(id, Async::Status::Failed, muzaiten::native::Json::object(), QStringLiteral("timeout"));
            continue;
        }
        const muzaiten::native::Json message{
            {"v", 1},
            {"type", "request"},
            {"id", id},
            {"method", muzaiten::jsonqt::jstr(it->method)},
            {"params", it->params},
            {"deadline_ms", std::max<qint64>(1, it->deadline - now())},
        };
        it->sent = true;
        const bool isAuthAnswer = it->method == QStringLiteral("auth.answer");
        if (isAuthAnswer && it->params.is_object()) it->params.erase("answer");
        if (!send(message, it->timingAttempt, isAuthAnswer)) return;
    }
}
void ExtensionProcess::finish(qint64 id, Async::Status status, muzaiten::native::Json value, QString code, QString reason,
                              std::optional<qint64> retryAfterMs)
{
    auto it = m_pending.find(id);
    if (it == m_pending.end()) return;
    auto pending = std::move(it.value());
    m_pending.erase(it);
    if (pending.method == QStringLiteral("auth.answer") && pending.params.is_object()) pending.params.erase("answer");
    if (!m_cancelOutstanding.contains(id)) m_speculativeWire.remove(id);
    if (pending.sent) remember(m_tombstones, id);
    if (pending.timingAttempt && PlaybackTiming::collecting && status == Async::Status::Ok) {
        const auto lease = extensionLeaseToken(value);
        if (!lease.isEmpty()) {
            const QByteArray leaseUtf8 = lease.toUtf8();
            const std::string hex = muzaiten::native::sha256Hex(
                std::string_view(leaseUtf8.constData(), static_cast<size_t>(leaseUtf8.size())));
            TimingHistory::instance().bind(pending.timingAttempt, m_timingRun,
                                           "lease-" + QByteArray(hex.data(), 16));
        }
    }
    if (pending.timingAttempt)
        PlaybackTiming::record(pending.timingAttempt, QByteArray::number(id), pending.sent ? "resolve-reply" : "resolve-dispatch",
                               status == Async::Status::Ok);
    Async::Result<muzaiten::native::Json> result;
    result.request = pending.caller;
    result.status = status;
    if (status == Async::Status::Ok) result.value = std::move(value);
    else {
        // Cleanup replaces the retired wire request before the callback can
        // claim its slot for another resolve.
        if ((code == QStringLiteral("timeout") || code == QStringLiteral("stale_connection"))
            && pending.method == QStringLiteral("media.resolve")
            && m_manifest.status.granted.contains(QStringLiteral("lease")))
            releaseAbandonedMedia(pending.params, value);
        QString message;
        if (code == QStringLiteral("needs_sign_in") || code == QStringLiteral("auth_expired"))
            message = QStringLiteral("Sign-in required. Open Accounts and activity to connect or sign in.");
        else if (pending.method == QStringLiteral("media.resolve")
                 && (code != QStringLiteral("extension_request_failed") || !reason.isEmpty())) {
            if (code == QStringLiteral("rendition_unavailable")) {
                message = QStringLiteral("Audio at the requested quality is unavailable");
                if (!reason.isEmpty()) message += QStringLiteral(" (%1: %2)").arg(code, reason);
                else message += QStringLiteral(" (%1)").arg(code);
            } else if (code == QStringLiteral("unavailable") && isSystemicOrUpstreamReason(reason)) {
                message = QStringLiteral("Extension playback is unavailable (%1)").arg(reason);
            } else if (code == QStringLiteral("unavailable")) {
                message = QStringLiteral("This item is unavailable");
                if (!reason.isEmpty()) message += QStringLiteral(" (%1: %2)").arg(code, reason);
                else message += QStringLiteral(" (%1)").arg(code);
            } else {
                message = QStringLiteral("Extension playback is unavailable");
                if (!reason.isEmpty()) message += QStringLiteral(" (%1: %2)").arg(code, reason);
                else message += QStringLiteral(" (%1)").arg(code);
            }
        } else message = QStringLiteral("Extension request did not complete");
        result.error = {std::move(code), message};
        result.error.reason = std::move(reason);
        result.error.retryAfterMs = retryAfterMs;
    }
    if (pending.done) pending.done(std::move(result));
}
void ExtensionProcess::terminate(qint64 id, Async::Status status, const QString &code)
{
    const auto it = m_pending.constFind(id);
    if (it == m_pending.cend()) return;
    const bool sent = it->sent;
    if (sent) {
        m_cancelOutstanding.insert(id, now() + 2000);
        if (it->method == QStringLiteral("media.resolve")
            && m_manifest.status.granted.contains(QStringLiteral("lease")))
            m_abandonedMedia.insert(id, it->params);
    }
    finish(id, status, muzaiten::native::Json::object(), code);
    if (sent && m_ready) send(muzaiten::native::Json{{"v", 1}, {"type", "cancel"}, {"id", id}});
}
void ExtensionProcess::releaseAbandonedMedia(const muzaiten::native::Json &params, const muzaiten::native::Json &value)
{
    namespace jsonqt = muzaiten::jsonqt;
    using muzaiten::native::Json;
    if (!params.is_object() || params.empty() || !value.is_object() || value.empty()) return;
    const auto scope = ExtensionConnectionRef::read(params);
    const auto echoedScope = ExtensionConnectionRef::read(value);
    const auto occurrence = jsonqt::qstr(params, "occurrence");
    if (occurrence.isEmpty()) return;
    if (scope ? (echoedScope.has_value() && echoedScope != scope) : echoedScope.has_value()) return;
    const auto token = extensionLeaseToken(value);
    if (token.isEmpty()) return;
    const auto purpose = jsonqt::qstr(params, "purpose");
    const bool speculative = purpose == QStringLiteral("prefetch") || purpose == QStringLiteral("prepare-next");
    if (releaseAbandonedLease) {
        releaseAbandonedLease(token, occurrence, scope, speculative);
        return;
    }
    Json release = scope ? scope->toJson() : Json::object();
    release["lease"] = jsonqt::jstr(token);
    release["occurrence"] = jsonqt::jstr(occurrence);
    request(0, QStringLiteral("lease.release"), std::move(release), 2000, [](auto) {}, 0, speculative);
}
void ExtensionProcess::cancel(Async::RequestId request)
{
    for (const auto id : m_pending.keys()) {
        if (m_pending.value(id).caller != request) continue;
        terminate(id, Async::Status::Canceled, QStringLiteral("canceled"));
        return;
    }
}
void ExtensionProcess::retireConnection(const ExtensionConnectionRef &connection)
{
    if (!m_ready) return;
    send(muzaiten::native::Json{{"v", 1}, {"type", "notify"}, {"name", "connection.retired"}, {"data", connection.toJson()}});
    for (const auto id : m_pending.keys()) {
        if (ExtensionConnectionRef::read(m_pending.value(id).params) == connection)
            terminate(id, Async::Status::Failed, QStringLiteral("stale_connection"));
    }
}
void ExtensionProcess::tick()
{
    if (!m_ready && now() >= m_helloDeadline) { fail(QStringLiteral("extension_hello_timeout")); return; }
    for (const auto id : m_pending.keys()) {
        const auto it = m_pending.constFind(id);
        if (it != m_pending.cend() && now() >= it->deadline)
            terminate(id, Async::Status::Failed, QStringLiteral("timeout"));
    }
    for (const auto id : m_incoming.keys()) {
        const auto incoming = m_incoming.value(id);
        if (incoming && !incoming->active()) finishIncoming(id, muzaiten::native::Json::object(), QStringLiteral("timeout"));
    }
    forgetExpired(m_tombstones);
    forgetExpired(m_incomingRetired);
    for (const auto deadline : std::as_const(m_cancelOutstanding)) {
        if (deadline <= now()) { fail(QStringLiteral("extension_cancel_timeout")); return; }
    }
}
void ExtensionProcess::clearIncoming()
{
    for (const auto &incoming : std::as_const(m_incoming)) incoming->retire();
    m_incoming.clear();
    m_sensitiveIncoming.clear();
}
void ExtensionProcess::finishIncoming(qint64 id, muzaiten::native::Json value, QString code)
{
    using muzaiten::native::Json;
    const bool sensitive = m_sensitiveIncoming.remove(id);
    const auto incoming = m_incoming.take(id);
    if (!incoming) return;
    if (!incoming->active() && code != QStringLiteral("canceled")) code = QStringLiteral("timeout");
    incoming->retire();
    remember(m_incomingRetired, id);
    Json reply{{"v", 1}, {"type", "reply"}, {"id", id}};
    if (code.isEmpty()) reply["result"] = value.is_object() ? std::move(value) : Json::object();
    else reply["error"] = Json{{"code", muzaiten::jsonqt::jstr(code)}};
    send(reply, 0, sensitive);
}
void ExtensionProcess::receiveRequest(const muzaiten::native::Json &message)
{
    namespace jsonqt = muzaiten::jsonqt;
    using muzaiten::native::Json;
    qint64 id = 0, deadline = 0;
    const auto method = jsonqt::qstr(message, "method");
    const Json *params = muzaiten::native::findField(message, "params");
    if (!extensionPositiveInteger(jsonqt::fieldValue(message, "id"), id) || id <= m_lastIncoming
        || !extensionPositiveInteger(jsonqt::fieldValue(message, "deadline_ms"), deadline)
        || method.isEmpty() || method.size() > 128 || params == nullptr || !params->is_object() || m_incoming.size() >= pendingLimit) {
        fail(QStringLiteral("extension_protocol_error"));
        return;
    }
    m_lastIncoming = id;
    auto incoming = std::make_shared<Incoming>(std::min<qint64>(deadline, 8000));
    m_incoming.insert(id, incoming);
    if (method == QStringLiteral("secrets.get") || method == QStringLiteral("secrets.put"))
        m_sensitiveIncoming.insert(id);
    if (!requested) { finishIncoming(id, Json::object(), QStringLiteral("unknown_method")); return; }
    requested(method, *params, incoming, [this, alive = m_alive.token(), id, weak = std::weak_ptr(incoming)](Json data, QString code) {
        if (alive.alive() && m_incoming.value(id) == weak.lock()) finishIncoming(id, std::move(data), std::move(code));
    });
}
void ExtensionProcess::handleStdoutChunk(QByteArray chunk)
{
    if (m_stopping || m_failureReported) {
        ExtensionSecrets::wipe(chunk);
        ExtensionSecrets::wipe(m_input);
        m_inputOffset = 0;
        return;
    }
    const auto activeLineLimit = [&] {
        for (const auto &p : m_pending) {
            if (p.sent && (p.method == QStringLiteral("actions.invoke")
                           || p.method == QStringLiteral("playlists.read"))) {
                return bulkLineLimit;
            }
        }
        return defaultLineLimit;
    };
    const qsizetype currentLimit = activeLineLimit();
    const qsizetype buffered = m_input.size() - m_inputOffset;
    if (chunk.size() + buffered > 2 * currentLimit) {
        ExtensionSecrets::wipe(chunk);
        ExtensionSecrets::wipe(m_input);
        m_inputOffset = 0;
        fail(QStringLiteral("extension_protocol_error"));
        return;
    }
    m_input.append(chunk);
    ExtensionSecrets::wipe(chunk);
    readOutput();
}

void ExtensionProcess::readOutput()
{
    if (m_stopping || m_failureReported) {
        ExtensionSecrets::wipe(m_input);
        m_inputOffset = 0;
        return;
    }
    const auto activeLineLimit = [&] {
        for (const auto &p : m_pending) {
            if (p.sent && (p.method == QStringLiteral("actions.invoke")
                           || p.method == QStringLiteral("playlists.read"))) {
                return bulkLineLimit;
            }
        }
        return defaultLineLimit;
    };
    const auto compactInput = [&] {
        if (m_inputOffset <= 0) return;
        if (m_inputOffset >= m_input.size()) {
            m_input.clear();
            m_inputOffset = 0;
        } else if (m_inputOffset >= 65536) {
            m_input.remove(0, m_inputOffset);
            m_inputOffset = 0;
        }
    };
    qsizetype consumed = 0;
    qsizetype newline = -1;
    while ((newline = m_input.indexOf('\n', m_inputOffset)) >= 0) {
        const qsizetype lineStart = m_inputOffset;
        const qsizetype lineLen = newline - lineStart;
        if (lineLen + 1 > activeLineLimit()) {
            ExtensionSecrets::wipe(m_input);
            m_inputOffset = 0;
            fail(QStringLiteral("extension_protocol_error"));
            return;
        }
        const std::string_view lineSv(m_input.constData() + lineStart, static_cast<size_t>(lineLen));
        const bool validUtf8 = muzaiten::native::isValidUtf8(lineSv);
        auto parsed = validUtf8
            ? muzaiten::native::parseJson(lineSv)
            : std::expected<muzaiten::native::Json, std::string>(std::unexpected("invalid utf-8"));
        // Advance cursor before receive() so re-entrant reads never re-parse this frame.
        m_inputOffset = newline + 1;
        consumed += lineLen + 1;
        if (!parsed || !parsed->is_object()) {
            ExtensionSecrets::wipe(m_input);
            m_inputOffset = 0;
            fail(QStringLiteral("extension_protocol_error"));
            return;
        }
        const muzaiten::native::Json &obj = *parsed;
        if (muzaiten::native::getString(obj, "type") == "request"
            && muzaiten::native::getString(obj, "method") == "secrets.put"
            && m_input.isDetached() && lineStart + lineLen <= m_input.size()) {
            sodium_memzero(m_input.data() + lineStart, static_cast<size_t>(lineLen));
        }
        receive(obj, lineLen + 1);
        if (m_failureReported || m_stopping) {
            ExtensionSecrets::wipe(m_input);
            m_inputOffset = 0;
            return;
        }
        if (consumed >= 256 * 1024 && m_input.indexOf('\n', m_inputOffset) >= 0) {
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
        ExtensionSecrets::wipe(m_input);
        m_inputOffset = 0;
        fail(QStringLiteral("extension_protocol_error"));
        return;
    }
}
void ExtensionProcess::receive(const muzaiten::native::Json &message, qsizetype lineBytes)
{
    namespace jsonqt = muzaiten::jsonqt;
    using muzaiten::native::Json;
    if (const Json *v = muzaiten::native::findField(message, "v");
        v == nullptr || !v->is_number() || muzaiten::native::getInt(*v) != 1) {
        fail(QStringLiteral("extension_protocol_error"));
        return;
    }
    const QString type = jsonqt::qstr(message, "type");
    if (!m_ready) {
        if (lineBytes > defaultLineLimit) { fail(QStringLiteral("extension_protocol_error")); return; }
        const Json identity = jsonqt::fieldObject(message, "extension");
        const Json *selectedPtr = muzaiten::native::findField(message, "protocol_version");
        const auto selectedInt = selectedPtr != nullptr ? muzaiten::native::getInt(*selectedPtr) : std::nullopt;
        const auto containsVersion = [](const Json &arr, int ver) {
            if (!arr.is_array()) return false;
            return std::ranges::any_of(arr, [ver](const Json &el) {
                return muzaiten::native::getInt(el) == ver;
            });
        };
        if (type != QStringLiteral("hello") || !selectedInt.has_value()
            || !containsVersion(ExtensionProtocol::versions, *selectedInt)
            || !containsVersion(m_manifest.protocolVersions, *selectedInt)
            || jsonqt::qstr(identity, "id") != m_manifest.status.id
            || jsonqt::qstr(identity, "version") != m_manifest.status.version) {
            fail(QStringLiteral("protocol_mismatch")); return;
        }
        const Json *capsPtr = muzaiten::native::getArray(message, "capabilities");
        if (capsPtr == nullptr) { fail(QStringLiteral("protocol_mismatch")); return; }
        QStringList capabilities;
        for (const auto &v : *capsPtr) capabilities.append(jsonqt::qstrVal(v));
        auto expected = m_manifest.status.granted;
        capabilities.sort(); expected.sort();
        if (capabilities != expected) { fail(QStringLiteral("protocol_mismatch")); return; }
        m_ready = true;
        dispatch();
        if (m_ready && becameReady) becameReady();
        return;
    }
    if (type == QStringLiteral("reply")) {
        qint64 id = 0;
        if (!extensionPositiveInteger(jsonqt::fieldValue(message, "id"), id)) { fail(QStringLiteral("extension_protocol_error")); return; }
        const Json *resultField = muzaiten::native::findField(message, "result");
        const Json *errorField = muzaiten::native::findField(message, "error");
        if ((resultField != nullptr) == (errorField != nullptr)
            || (resultField != nullptr && !resultField->is_object())
            || (errorField != nullptr
                && (!errorField->is_object() || jsonqt::qstr(*errorField, "code").isEmpty()))) {
            fail(QStringLiteral("extension_protocol_error")); return;
        }
        const Json value = (resultField != nullptr && resultField->is_object()) ? *resultField : Json::object();
        if (m_tombstones.contains(id) || m_cancelOutstanding.contains(id)) {
            m_cancelOutstanding.remove(id);
            m_speculativeWire.remove(id);
            releaseAbandonedMedia(m_abandonedMedia.take(id), value);
            return;
        }
        const auto pending = m_pending.value(id);
        if (!pending.sent) { fail(QStringLiteral("extension_protocol_error")); return; }
        const bool isBulkMethod = pending.method == QStringLiteral("actions.invoke")
            || pending.method == QStringLiteral("playlists.read");
        if (lineBytes > defaultLineLimit && !isBulkMethod) {
            fail(QStringLiteral("extension_protocol_error"));
            return;
        }
        if (now() >= pending.deadline) {
            finish(id, Async::Status::Failed, value, QStringLiteral("timeout"));
            return;
        }
        const bool success = resultField != nullptr;
        const auto scope = ExtensionConnectionRef::read(pending.params);
        if (success && scope && ExtensionConnectionRef::read(value) != scope) {
            finish(id, Async::Status::Failed, value, QStringLiteral("stale_connection"));
            return;
        }
        const Json wireError = (errorField != nullptr && errorField->is_object()) ? *errorField : Json::object();
        const auto code = success ? QString() : requestError(pending.method, wireError, scope);
        std::optional<qint64> retryAfter;
        if (!success && wireError.contains("retry_after_ms")) {
            qint64 delay = 0;
            if (code == QStringLiteral("capacity_exhausted")) {
                if (!extensionPositiveInteger(jsonqt::fieldValue(wireError, "retry_after_ms"), delay)
                    || delay > 60000) {
                    fail(QStringLiteral("extension_protocol_error"));
                    return;
                }
                retryAfter = delay;
            } else if (extensionPositiveInteger(jsonqt::fieldValue(wireError, "retry_after_ms"), delay)) {
                constexpr qint64 kMaxNonCapacityRetryAfterMs = 300000;
                retryAfter = std::min(delay, kMaxNonCapacityRetryAfterMs);
            }
        }
        if (accountReply && (success || code == QStringLiteral("needs_sign_in") || code == QStringLiteral("auth_expired")))
            accountReply(pending.method, scope, code);
        finish(id, success ? Async::Status::Ok : Async::Status::Failed, value, code,
               success ? QString() : publicReason(jsonqt::qstr(wireError, "reason")), retryAfter);
    } else if (lineBytes > defaultLineLimit) {
        fail(QStringLiteral("extension_protocol_error"));
    } else if (type == QStringLiteral("ack")) {
        qint64 sequence = 0;
        if (!extensionPositiveInteger(jsonqt::fieldValue(message, "seq"), sequence)) { fail(QStringLiteral("extension_protocol_error")); return; }
        if (acknowledged) acknowledged(sequence);
    } else if (type == QStringLiteral("request")) {
        receiveRequest(message);
    } else if (type == QStringLiteral("cancel")) {
        qint64 id = 0;
        if (!extensionPositiveInteger(jsonqt::fieldValue(message, "id"), id)
            || (!m_incoming.contains(id) && !m_incomingRetired.contains(id))) {
            fail(QStringLiteral("extension_protocol_error")); return;
        }
        finishIncoming(id, Json::object(), QStringLiteral("canceled"));
    } else if (type == QStringLiteral("notify")) {
        const auto name = jsonqt::qstr(message, "name");
        const Json *data = muzaiten::native::getObject(message, "data");
        if (data == nullptr
            || (name != QStringLiteral("status") && name != QStringLiteral("work.status")
                && name != QStringLiteral("lease.invalidated"))) {
            fail(QStringLiteral("extension_protocol_error")); return;
        }
        if (name == QStringLiteral("status") && !data->contains("capability")) {
            const auto state = jsonqt::qstr(*data, "state");
            if (state != QStringLiteral("ready") && state != QStringLiteral("needs-attention") && state != QStringLiteral("unavailable")) {
                fail(QStringLiteral("extension_protocol_error")); return;
            }
        }
        if (notified) notified(name, *data);
    } else if (type == QStringLiteral("log")) {
        const qint64 t = now();
        if (m_logWindowStart == 0 || t - m_logWindowStart >= 1000) {
            m_logWindowStart = t;
            m_logFrameCount = 0;
        }
        if (++m_logFrameCount > maxLogFramesPerSecond) {
            fail(QStringLiteral("extension_protocol_error"));
            return;
        }
    } else {
        fail(QStringLiteral("extension_protocol_error"));
    }
}
bool ExtensionProcess::sendEvent(qint64 sequence, const muzaiten::native::Json &data)
{
    return m_ready && send(muzaiten::native::Json{
        {"v", 1},
        {"type", "event"},
        {"seq", sequence},
        {"name", "playback.session"},
        {"data", data.is_object() ? data : muzaiten::native::Json::object()},
    });
}
void ExtensionProcess::fail(const QString &code)
{
    if (m_failureReported) return;
    diagnostic(code);
    m_failureReported = true;
    m_ready = false;
    m_timer.stop();
    clearIncoming();
    if (running()) killProcessGroup();
    const auto ids = m_pending.keys();
    for (const auto id : ids) finish(id, Async::Status::Failed, muzaiten::native::Json::object(), code);
    if (stopped) stopped(code, true);
}
void ExtensionProcess::diagnostic(const QString &code)
{
    const auto logPath = std::filesystem::path(m_cache.toStdString()) / "host.log";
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
    bytes += std::to_string(wallNowMs()) + ' ' + code.toStdString() + '\n';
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
    const auto ids = m_pending.keys();
    for (const auto id : ids) finish(id, Async::Status::Canceled, muzaiten::native::Json::object(), QStringLiteral("canceled"));
    if (running()) killProcessGroup();
}
