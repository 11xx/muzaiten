#include "extensions/ExtensionActivationCheck.h"

#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Process.h"
#include "native/Utf8.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QPointer>
#include <QSet>
#include <QTimer>

#include <atomic>
#include <charconv>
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
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {
using namespace Qt::StringLiterals;

constexpr qsizetype maxStdoutBytes = 64 * 1024;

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

bool isAllowedDeferredReason(const QString &reason)
{
    static const QSet<QString> allowed{
        u"offline"_s,
        u"upstream_unavailable"_s,
        u"player_js_missing"_s,
        u"http_timeout"_s,
    };
    return allowed.contains(reason);
}

bool isValidReasonToken(QStringView s) noexcept
{
    if (s.isEmpty() || s.size() > 64) return false;
    for (const QChar c : s) {
        const char16_t u = c.unicode();
        const bool ok = (u >= u'a' && u <= u'z') || (u >= u'0' && u <= u'9') || u == u'_';
        if (!ok) return false;
    }
    return true;
}

bool isValidRevisionToken(QStringView s) noexcept
{
    if (s.isEmpty() || s.size() > 64) return false;
    for (const QChar c : s) {
        const char16_t u = c.unicode();
        const bool ok = (u >= u'A' && u <= u'Z') || (u >= u'a' && u <= u'z')
            || (u >= u'0' && u <= u'9') || u == u'.' || u == u'_' || u == u'-';
        if (!ok) return false;
    }
    return true;
}

#ifdef MUZAITEN_RELEASE_FIXTURES
bool isValidLoopbackBaseUrl(const QString &raw) noexcept
{
    const std::string utf8 = raw.toStdString();
    constexpr std::string_view kPrefix = "http://127.0.0.1:";
    if (!std::string_view(utf8).starts_with(kPrefix)) return false;
    const std::string_view portPart = std::string_view(utf8).substr(kPrefix.size());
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
    return {ExtensionActivationCheckResult::Outcome::Failed, u"protocol_error"_s,
            u"self_check_protocol_error"_s, {}, exitCode};
}

bool makePrivateDirectory(const std::filesystem::path &path)
{
    return muzaiten::native::ensurePrivateDir(path).has_value();
}

void killPgidNow(pid_t pgid) noexcept
{
#ifdef Q_OS_UNIX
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

ExtensionActivationCheckRunner::ExtensionActivationCheckRunner(QObject *parent)
    : QObject(parent), m_timer(new QTimer(this))
{
    m_timer->setSingleShot(true);
    connect(m_timer, &QTimer::timeout, this, [this] {
        if (!m_running || m_canceled) return;
        m_timedOut = true;
        killProcessGroup();
    });
}

ExtensionActivationCheckRunner::~ExtensionActivationCheckRunner()
{
    m_done = {};
    cancel();
}

ExtensionActivationCheckResult ExtensionActivationCheckRunner::parseOutput(
    int exitCode, ExitStatus exitStatus, QByteArrayView stdoutBytes)
{
    if (exitStatus != ExitStatus::Normal) {
        return {ExtensionActivationCheckResult::Outcome::Failed, u"crashed"_s,
                u"self_check_crashed"_s, {}, exitCode};
    }
    if (stdoutBytes.isEmpty() || stdoutBytes.size() > maxStdoutBytes)
        return protocolFailure(exitCode);

    if (!muzaiten::native::isValidUtf8(
            std::string_view(stdoutBytes.data(), static_cast<size_t>(stdoutBytes.size())))) {
        return protocolFailure(exitCode);
    }

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(
        QByteArray::fromRawData(stdoutBytes.data(), stdoutBytes.size()), &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject())
        return protocolFailure(exitCode);

    const QJsonObject obj = doc.object();
    const QJsonValue versionVal = obj.value(u"v"_s);
    if (!versionVal.isDouble() || versionVal.toDouble() != 1.0)
        return protocolFailure(exitCode);

    const QJsonValue statusVal = obj.value(u"status"_s);
    const QJsonValue reasonVal = obj.value(u"reason"_s);
    if (!statusVal.isString() || !reasonVal.isString())
        return protocolFailure(exitCode);

    const QString status = statusVal.toString();
    const QString reason = reasonVal.toString();
    if (!isValidReasonToken(reason))
        return protocolFailure(exitCode);

    QString playerRevision;
    const QJsonValue revisionVal = obj.value(u"player_revision"_s);
    if (revisionVal.isString()) {
        const QString rev = revisionVal.toString();
        if (isValidRevisionToken(rev)) playerRevision = rev;
    }

    if (exitCode == 0) {
        if (status != u"ok"_s) return protocolFailure(exitCode);
        return {ExtensionActivationCheckResult::Outcome::Passed, reason, {}, playerRevision, exitCode};
    }
    if (exitCode == 75) {
        if (status != u"deferred"_s || !isAllowedDeferredReason(reason))
            return protocolFailure(exitCode);
        return {ExtensionActivationCheckResult::Outcome::Deferred, reason, {}, playerRevision, exitCode};
    }
    if (status != u"failed"_s) return protocolFailure(exitCode);
    return {ExtensionActivationCheckResult::Outcome::Failed, reason,
            u"self_check_"_s + reason, playerRevision, exitCode};
}

void ExtensionActivationCheckRunner::start(const QString &executable, const ExtensionActivationCheck &check,
                                           int timeoutOverrideMs,
                                           std::function<void(ExtensionActivationCheckResult)> done)
{
    if (m_running) cancel();
    m_done = std::move(done);
    m_stdout.clear();
    m_processGroupId = 0;
    m_timedOut = false;
    m_stdoutOverflow = false;
    m_canceled = false;

    if (!check.declared || executable.isEmpty()) {
        complete({ExtensionActivationCheckResult::Outcome::Failed, u"launch_failed"_s,
                  u"self_check_launch_failed"_s, {}, -1});
        return;
    }

    std::error_code tmpEc;
    const auto tmpRoot = std::filesystem::temp_directory_path(tmpEc);
    auto scopedTmp = tmpEc
        ? std::nullopt
        : muzaiten::native::ScopedTempDir::create(tmpRoot, "muzaiten-ext-check-");
    if (!scopedTmp || !scopedTmp->isValid()) {
        complete({ExtensionActivationCheckResult::Outcome::Failed, u"launch_failed"_s,
                  u"self_check_launch_failed"_s, {}, -1});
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
        complete({ExtensionActivationCheckResult::Outcome::Failed, u"launch_failed"_s,
                  u"self_check_launch_failed"_s, {}, -1});
        return;
    }

    muzaiten::native::ProcessSpec spec;
    spec.executable = executable.toStdString();
    spec.args.reserve(static_cast<size_t>(check.arguments.size()));
    for (const QString &arg : check.arguments) {
        spec.args.push_back(arg.toStdString());
    }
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
#ifdef MUZAITEN_RELEASE_FIXTURES
    const QString fixtureBaseUrl = qEnvironmentVariable("MUZAITEN_FIXTURE_SELF_CHECK_BASE_URL");
    if (isValidLoopbackBaseUrl(fixtureBaseUrl)) {
        spec.env.emplace_back("MUZAITEN_FIXTURE_SELF_CHECK_BASE_URL", fixtureBaseUrl.toStdString());
    }
#endif

    auto state = std::make_shared<RunState>();
    m_runState = state;
    const quint64 gen = ++m_runGeneration;
    m_running = true;

    const int effectiveTimeoutMs = timeoutOverrideMs > 0 ? timeoutOverrideMs : check.timeoutMs;
    m_timer->start(effectiveTimeoutMs);

    QPointer<ExtensionActivationCheckRunner> self(this);
    CheckProcessLoop::instance().post([self, state, gen, spec = std::move(spec)](muzaiten::native::EventLoop &loop) mutable {
        if (state->cancelled.load(std::memory_order_acquire)) {
            return;
        }
        muzaiten::native::AsyncProcess::Callbacks callbacks;
        callbacks.onStdout = [self, state, gen](std::span<const uint8_t> data) {
            if (state->cancelled.load(std::memory_order_acquire) || data.empty()) return;
            QByteArray chunk(reinterpret_cast<const char *>(data.data()), static_cast<qsizetype>(data.size()));
            if (!self) return;
            QMetaObject::invokeMethod(self, [self, gen, chunk = std::move(chunk)]() {
                if (!self || self->m_runGeneration != gen || !self->m_running) return;
                if (self->m_stdoutOverflow) return;
                if (self->m_stdout.size() + chunk.size() > maxStdoutBytes) {
                    self->m_stdoutOverflow = true;
                    self->m_stdout.clear();
                    self->killProcessGroup();
                    return;
                }
                self->m_stdout.append(chunk);
            }, Qt::QueuedConnection);
        };
        callbacks.onStderr = [](std::span<const uint8_t>) {
            // Drain stderr silently so the child cannot block on a full stderr pipe.
        };
        callbacks.onExit = [self, state, gen](int exitCode, int termSignal) {
            const pid_t pgid = state->pgid.exchange(0, std::memory_order_acq_rel);
            killPgidNow(pgid);
            CheckProcessLoop::instance().post([state](muzaiten::native::EventLoop &) {
                state->proc.reset();
            });
            if (!self) return;
            QMetaObject::invokeMethod(self, [self, gen, exitCode, termSignal]() {
                if (!self || self->m_runGeneration != gen || !self->m_running) return;
                self->m_processGroupId = 0;
                if (self->m_canceled) {
                    self->complete({ExtensionActivationCheckResult::Outcome::Canceled, u"canceled"_s, {}, {}, exitCode});
                    return;
                }
                if (self->m_timedOut) {
                    self->complete({ExtensionActivationCheckResult::Outcome::Failed, u"timeout"_s,
                                    u"self_check_timeout"_s, {}, exitCode});
                    return;
                }
                if (self->m_stdoutOverflow) {
                    self->complete(protocolFailure(exitCode));
                    return;
                }
                const ExitStatus status = termSignal != 0 ? ExitStatus::Crashed : ExitStatus::Normal;
                self->complete(parseOutput(exitCode, status, self->m_stdout));
            }, Qt::QueuedConnection);
        };

        auto started = muzaiten::native::AsyncProcess::start(loop, spec, std::move(callbacks));
        if (!started) {
            if (!self) return;
            QMetaObject::invokeMethod(self, [self, gen]() {
                if (!self || self->m_runGeneration != gen || !self->m_running) return;
                self->complete({ExtensionActivationCheckResult::Outcome::Failed, u"launch_failed"_s,
                                u"self_check_launch_failed"_s, {}, -1});
            }, Qt::QueuedConnection);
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
        if (!self) return;
        QMetaObject::invokeMethod(self, [self, gen, pid]() {
            if (self && self->m_runGeneration == gen && self->m_running && pid > 0) {
                self->m_processGroupId = static_cast<qint64>(pid);
            }
        }, Qt::QueuedConnection);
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
    m_timer->stop();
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
        done({ExtensionActivationCheckResult::Outcome::Canceled, u"canceled"_s, {}, {}, -1});
    }
}

void ExtensionActivationCheckRunner::complete(ExtensionActivationCheckResult result)
{
    m_timer->stop();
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
