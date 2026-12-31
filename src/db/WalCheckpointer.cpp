#include "db/WalCheckpointer.h"
#include "core/ThreadGuard.h"
#include "db/SqlUtil.h"
#include "native/EventLoop.h"
#include "native/SqliteDb.h"
#include "native/Utf8.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <future>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <string>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

class WalCheckpointWorker;

namespace {

struct WatchSlot {
    std::mutex mutex;
    std::condition_variable cv;
    std::uint64_t requestedEpoch = 0;
    std::uint64_t attemptEpoch = 0;
    std::uint64_t checkpointedEpoch = 0;
    int lastLogFrames = 0;
    int lastCheckpointedFrames = 0;
    WalCheckpointer::CommitOutcome lastOutcome = WalCheckpointer::CommitOutcome::BelowThreshold;
    std::chrono::steady_clock::time_point lastBlockedWaitEnd{};
    std::chrono::steady_clock::time_point blockedWaitDeadline{};
    bool blockedWaitInFlight = false;
    bool retryPending = false;
    bool wakePosted = false;
    bool stopped = false;
    WalCheckpointWorker *worker = nullptr;
    muzaiten::native::EventLoop *workerLoop = nullptr;
    std::thread::id workerThreadId{};
};

struct WatchRegistry {
    std::mutex mutex;
    std::unordered_map<std::string, std::vector<std::shared_ptr<WatchSlot>>> byPath;
    std::function<void(const std::string &, bool)> afterCheckpointHook;
};

WatchRegistry &watchRegistry()
{
    static WatchRegistry registry;
    return registry;
}

void invokeAfterCheckpointHook(const std::string &canonicalPath, bool fromPoll)
{
    std::function<void(const std::string &, bool)> hook;
    {
        auto &registry = watchRegistry();
        std::lock_guard lock(registry.mutex);
        hook = registry.afterCheckpointHook;
    }
    if (hook) hook(canonicalPath, fromPoll);
}

std::string canonicalDbPath(std::string_view path)
{
    const std::filesystem::path raw(path);
    std::error_code ec;
    std::filesystem::path resolved = std::filesystem::canonical(raw, ec);
    if (ec) {
        ec.clear();
        resolved = std::filesystem::absolute(raw, ec).lexically_normal();
    }
    return (ec ? raw : resolved).string();
}

void registerWatchSlot(const std::string &canonicalPath, const std::shared_ptr<WatchSlot> &slot)
{
    auto &registry = watchRegistry();
    std::lock_guard lock(registry.mutex);
    registry.byPath[canonicalPath].push_back(slot);
}

void unregisterWatchSlot(const std::string &canonicalPath, const std::shared_ptr<WatchSlot> &slot)
{
    auto &registry = watchRegistry();
    std::lock_guard lock(registry.mutex);
    const auto it = registry.byPath.find(canonicalPath);
    if (it == registry.byPath.end()) return;
    auto &entries = it->second;
    entries.erase(std::remove(entries.begin(), entries.end(), slot), entries.end());
    if (entries.empty()) registry.byPath.erase(it);
}

std::shared_ptr<WatchSlot> findWatchSlot(const std::string &canonicalPath)
{
    auto &registry = watchRegistry();
    std::lock_guard lock(registry.mutex);
    const auto it = registry.byPath.find(canonicalPath);
    if (it == registry.byPath.end() || it->second.empty()) return {};
    return it->second.back();
}

} // namespace

// Lives on the checkpointer's thread; every connection it holds is opened,
// used and closed there.
class WalCheckpointWorker final {
public:
    WalCheckpointWorker(muzaiten::native::EventLoop &loop,
                        std::chrono::milliseconds pollInterval,
                        std::shared_ptr<std::atomic<bool>> idleTimerActive)
        : m_loop(loop)
        , m_pollInterval(pollInterval)
        , m_idleTimerActive(std::move(idleTimerActive))
        , m_timer(loop)
        , m_retryTimer(loop)
    {
        m_timer.setSingleShot(true);
        m_timer.setInterval(static_cast<int>(m_pollInterval.count()));
        m_timer.onTimeout([this] { poll(); });

        m_retryTimer.setSingleShot(false);
        m_retryTimer.setInterval(15);
        m_retryTimer.onTimeout([this] { retryBlockedSlots(); });
    }

    ~WalCheckpointWorker()
    {
        closeInotify();
    }

    bool watch(const std::string &path)
    {
        using muzaiten::native::SqliteDb;
        using muzaiten::native::SqliteOpenOptions;
        Watched watched;
        SqliteOpenOptions opts;
        opts.readOnly = false;
        opts.createIfMissing = true;
        opts.walMode = false;
        opts.foreignKeys = false;
        opts.synchronousNormal = false;
        // No busy timeout: a checkpoint never waits, and a WAL restart
        // that finds a writer leaves the restart to that writer.
        opts.busyTimeoutMs = 0;
        auto opened = SqliteDb::open(std::filesystem::path(path), opts);
        bool ready = opened.has_value();
        if (ready) {
            watched.db = std::move(*opened);
            ready = watched.db.exec("PRAGMA busy_timeout=0;").has_value()
                && watched.db.exec("PRAGMA synchronous=NORMAL;").has_value()
                // A restart committed here truncates the WAL to its new frames.
                && watched.db.exec("PRAGMA journal_size_limit=0;").has_value();
            if (ready) {
                auto jm = watched.db.prepare("PRAGMA journal_mode;");
                if (!jm) {
                    ready = false;
                } else {
                    auto row = jm->step();
                    ready = row.has_value() && *row
                        && muzaiten::native::toLowerAscii(jm->columnTextView(0)) == "wal";
                }
            }
            if (ready) {
                auto ps = watched.db.prepare("PRAGMA page_size;");
                if (ps) {
                    auto row = ps->step();
                    if (row.has_value() && *row) {
                        watched.frameBytes = ps->columnInt64(0) + 24;
                    }
                }
            }
            ready = ready && watched.frameBytes > 24;
        }
        const std::optional<std::int64_t> version = ready ? dataVersion(watched.db) : std::nullopt;
        if (!version) {
            watched.db.close();
            return false;
        }
        watched.canonicalPath = canonicalDbPath(path);
        watched.walPath = std::filesystem::path(path + "-wal");
        watched.dataVersion = *version;
        watched.slot = std::make_shared<WatchSlot>();
        watched.slot->worker = this;
        watched.slot->workerLoop = &m_loop;
        watched.slot->workerThreadId = std::this_thread::get_id();
        registerWatchSlot(watched.canonicalPath, watched.slot);
        const std::filesystem::path walPath = watched.walPath;
        std::error_code ec;
        const std::filesystem::path parentDir = std::filesystem::absolute(walPath, ec).parent_path();
        m_watched.push_back(std::move(watched));
        ensureWatcher();
        if (!parentDir.empty()) {
            addDirWatch(parentDir);
        }
        if (std::filesystem::exists(walPath, ec) && !ec) {
            addFileWatch(walPath);
        }
        checkAndArmIdlePoll();
        return true;
    }

    void checkpointSlot(const std::shared_ptr<WatchSlot> &slot)
    {
        for (;;) {
            std::uint64_t epochToServe = 0;
            {
                std::lock_guard lock(slot->mutex);
                if (slot->stopped) {
                    slot->wakePosted = false;
                    slot->retryPending = false;
                    slot->cv.notify_all();
                    return;
                }
                if (slot->attemptEpoch >= slot->requestedEpoch && !slot->retryPending) {
                    slot->wakePosted = false;
                    return;
                }
                epochToServe = slot->requestedEpoch;
            }
            const CheckpointResult res = runCheckpointForSlot(slot, /*fromPoll=*/false);
            const bool done = publishCheckpointResult(slot, epochToServe, res, /*armRetryOnBlock=*/true,
                                                      /*clearWakeIfDone=*/true);
            if (done) return;
        }
    }

    void shutdown()
    {
        closeInotify();
        m_timer.stop();
        if (m_idleTimerActive) m_idleTimerActive->store(false, std::memory_order_release);
        m_retryTimer.stop();
        for (Watched &watched : m_watched) {
            unregisterWatchSlot(watched.canonicalPath, watched.slot);
            if (watched.slot) {
                std::lock_guard lock(watched.slot->mutex);
                watched.slot->stopped = true;
                watched.slot->retryPending = false;
                watched.slot->worker = nullptr;
                watched.slot->workerLoop = nullptr;
                watched.slot->cv.notify_all();
            }
            watched.db.close();
        }
        m_watched.clear();
    }

private:
    struct CheckpointResult {
        bool executed = false;
        bool busy = false;
        int logFrames = 0;
        int checkpointedFrames = 0;
        bool restarted = false;
    };

    struct Watched {
        muzaiten::native::SqliteDb db;
        std::string canonicalPath;
        std::filesystem::path walPath;
        std::int64_t frameBytes = 0;
        std::int64_t dataVersion = 0;
        std::shared_ptr<WatchSlot> slot;
    };

    static WalCheckpointer::CommitOutcome classifyOutcome(const CheckpointResult &res)
    {
        if (!res.executed || res.logFrames < 0) return WalCheckpointer::CommitOutcome::Unavailable;
        if (!res.busy && res.checkpointedFrames >= res.logFrames) return WalCheckpointer::CommitOutcome::Checkpointed;
        return WalCheckpointer::CommitOutcome::BlockedByReader;
    }

    CheckpointResult runCheckpointForSlot(const std::shared_ptr<WatchSlot> &slot, bool fromPoll)
    {
        Watched *target = nullptr;
        for (Watched &watched : m_watched) {
            if (watched.slot == slot) {
                target = &watched;
                break;
            }
        }
        if (target == nullptr || !target->db.isOpen()) return {};
        const CheckpointResult res = checkpoint(target->db);
        if (const std::optional<std::int64_t> version = dataVersion(target->db)) {
            target->dataVersion = *version;
        }
        if (!target->canonicalPath.empty()) invokeAfterCheckpointHook(target->canonicalPath, fromPoll);
        return res;
    }

    void ensureRetryTimerRunning()
    {
        if (!m_retryTimer.isActive()) m_retryTimer.start();
    }

    bool publishCheckpointResult(const std::shared_ptr<WatchSlot> &slot, std::uint64_t epochToServe,
                                 const CheckpointResult &res, bool armRetryOnBlock,
                                 bool clearWakeIfDone = false)
    {
        const WalCheckpointer::CommitOutcome outcome = classifyOutcome(res);
        bool armRetry = false;
        bool done = false;
        {
            std::lock_guard lock(slot->mutex);
            if (epochToServe >= slot->attemptEpoch) {
                slot->attemptEpoch = epochToServe;
                slot->lastLogFrames = res.logFrames;
                slot->lastCheckpointedFrames = res.checkpointedFrames;
                slot->lastOutcome = outcome;
            }
            if (outcome == WalCheckpointer::CommitOutcome::Checkpointed) {
                slot->checkpointedEpoch = std::max(slot->checkpointedEpoch, epochToServe);
                if (slot->requestedEpoch <= epochToServe) {
                    slot->lastBlockedWaitEnd = {};
                    slot->retryPending = false;
                }
            } else if (outcome == WalCheckpointer::CommitOutcome::BlockedByReader && !slot->stopped) {
                if (armRetryOnBlock) {
                    slot->retryPending = true;
                    armRetry = true;
                }
            } else if (slot->requestedEpoch <= epochToServe) {
                slot->retryPending = false;
            }
            slot->cv.notify_all();
            done = slot->stopped || slot->attemptEpoch >= slot->requestedEpoch;
            if (clearWakeIfDone && done) {
                slot->wakePosted = false;
            }
        }
        if (armRetry) ensureRetryTimerRunning();
        return done;
    }

    void retryBlockedSlots()
    {
        bool anyPending = false;
        for (Watched &watched : m_watched) {
            const auto &slot = watched.slot;
            if (!slot) continue;
            std::uint64_t epochToServe = 0;
            {
                std::lock_guard lock(slot->mutex);
                if (slot->stopped || !slot->retryPending) continue;
                epochToServe = slot->requestedEpoch;
            }
            const CheckpointResult res = runCheckpointForSlot(slot, /*fromPoll=*/false);
            publishCheckpointResult(slot, epochToServe, res, /*armRetryOnBlock=*/true);
            std::lock_guard lock(slot->mutex);
            if (!slot->stopped && slot->retryPending) anyPending = true;
        }
        if (!anyPending) {
            m_retryTimer.stop();
        }
    }

    static std::optional<std::int64_t> dataVersion(const muzaiten::native::SqliteDb &db)
    {
        auto stmt = db.prepare("PRAGMA data_version;");
        if (!stmt) return std::nullopt;
        auto row = stmt->step();
        if (!row || !*row) return std::nullopt;
        return stmt->columnInt64(0);
    }

    static std::int64_t walFrames(const Watched &watched)
    {
        std::error_code ec;
        const auto sz = std::filesystem::file_size(watched.walPath, ec);
        const std::int64_t walBytes = ec ? 0 : static_cast<std::int64_t>(sz);
        return std::max<std::int64_t>(0, walBytes - 32) / watched.frameBytes;
    }

    void closeInotify()
    {
        if (m_inotifyFd >= 0) {
            m_loop.removeFd(m_inotifyFd);
            ::close(m_inotifyFd);
            m_inotifyFd = -1;
        }
        m_dirWatches.clear();
        m_fileWatches.clear();
    }

    void ensureWatcher()
    {
        if (m_inotifyFd >= 0) return;
        m_inotifyFd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (m_inotifyFd < 0) return;
        if (!m_loop.addFd(m_inotifyFd, EPOLLIN, [this](uint32_t) { handleInotifyReadable(); })) {
            ::close(m_inotifyFd);
            m_inotifyFd = -1;
        }
    }

    void addDirWatch(const std::filesystem::path &dir)
    {
        if (m_inotifyFd < 0) return;
        const std::string key = dir.string();
        if (key.empty() || m_dirWatches.contains(key)) return;
        constexpr uint32_t kDirMask =
            IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE | IN_MOVED_FROM | IN_MOVED_TO
            | IN_CREATE | IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF;
        const int wd = ::inotify_add_watch(m_inotifyFd, key.c_str(), kDirMask);
        if (wd >= 0) {
            m_dirWatches.emplace(key, wd);
        }
    }

    void addFileWatch(const std::filesystem::path &file)
    {
        if (m_inotifyFd < 0) return;
        const std::string key = file.string();
        if (key.empty() || m_fileWatches.contains(key)) return;
        constexpr uint32_t kFileMask =
            IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF;
        const int wd = ::inotify_add_watch(m_inotifyFd, key.c_str(), kFileMask);
        if (wd >= 0) {
            m_fileWatches.emplace(key, wd);
        }
    }

    void handleInotifyReadable()
    {
        if (m_inotifyFd < 0) return;
        alignas(struct inotify_event) char buffer[4096];
        for (;;) {
            const ssize_t n = ::read(m_inotifyFd, buffer, sizeof(buffer));
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (n == 0) break;
            std::size_t offset = 0;
            while (offset + sizeof(struct inotify_event) <= static_cast<std::size_t>(n)) {
                struct inotify_event ev{};
                std::memcpy(&ev, buffer + offset, sizeof(ev));
                if ((ev.mask & IN_IGNORED) != 0) {
                    const auto ignored = [watch = ev.wd](const auto &entry) { return entry.second == watch; };
                    std::erase_if(m_fileWatches, ignored);
                    std::erase_if(m_dirWatches, ignored);
                }
                offset += sizeof(struct inotify_event) + ev.len;
            }
        }
        onFilesystemActivity();
    }

    void onFilesystemActivity()
    {
        if (m_inotifyFd >= 0) {
            for (const Watched &watched : m_watched) {
                std::error_code ec;
                if (std::filesystem::exists(watched.walPath, ec) && !ec) {
                    addFileWatch(watched.walPath);
                }
            }
        }
        checkAndArmIdlePoll();
    }

    void checkAndArmIdlePoll()
    {
        if (m_watched.empty()) return;
        bool anyDirty = false;
        for (const Watched &watched : m_watched) {
            if (walFrames(watched) >= WalCheckpointer::kIdleCheckpointFrames) {
                anyDirty = true;
                break;
            }
        }
        if (anyDirty) {
            if (!m_timer.isActive()) {
                m_timer.start();
            }
            if (m_idleTimerActive) m_idleTimerActive->store(true, std::memory_order_release);
        } else if (!m_timer.isActive()) {
            if (m_idleTimerActive) m_idleTimerActive->store(false, std::memory_order_release);
        }
    }

    void poll()
    {
        if (m_idleTimerActive) m_idleTimerActive->store(false, std::memory_order_release);
        for (Watched &watched : m_watched) {
            const std::int64_t frames = walFrames(watched);
            if (frames < WalCheckpointer::kIdleCheckpointFrames) continue;
            if (!watched.db.isOpen()) continue;
            const std::optional<std::int64_t> version = dataVersion(watched.db);
            if (!version) continue;
            const bool paused = *version == watched.dataVersion;
            watched.dataVersion = *version;
            if (paused || frames >= WalCheckpointer::kForcedCheckpointFrames) {
                std::uint64_t epochBefore = 0;
                if (watched.slot) {
                    std::lock_guard lock(watched.slot->mutex);
                    epochBefore = watched.slot->requestedEpoch;
                }
                const CheckpointResult res = checkpoint(watched.db);
                if (const std::optional<std::int64_t> updatedVersion = dataVersion(watched.db)) {
                    watched.dataVersion = *updatedVersion;
                }
                invokeAfterCheckpointHook(watched.canonicalPath, /*fromPoll=*/true);
                if (watched.slot) {
                    publishCheckpointResult(watched.slot, epochBefore, res,
                                            /*armRetryOnBlock=*/frames >= WalCheckpointer::kForcedCheckpointFrames);
                }
            }
        }
        checkAndArmIdlePoll();
    }

    static CheckpointResult checkpoint(muzaiten::native::SqliteDb &db)
    {
        CheckpointResult res;
        {
            auto stmt = db.prepare("PRAGMA wal_checkpoint(PASSIVE);");
            if (!stmt) return res;
            auto row = stmt->step();
            if (!row || !*row) return res;
            res.executed = true;
            res.busy = stmt->columnInt(0) != 0;
            res.logFrames = stmt->columnInt(1);
            res.checkpointedFrames = stmt->columnInt(2);
        }
        const bool complete = !res.busy && res.logFrames >= 0 && res.checkpointedFrames >= res.logFrames;
        // A writer that holds the lock restarts the WAL itself.
        if (!complete || res.logFrames <= 1 || !db.exec("BEGIN IMMEDIATE;")) return res;
        if (SqlUtil::writeWalFrame(db, nullptr) && db.exec("COMMIT;")) {
            res.restarted = true;
        } else {
            (void)db.exec("ROLLBACK;");
        }
        return res;
    }

    muzaiten::native::EventLoop &m_loop;
    std::chrono::milliseconds m_pollInterval;
    std::shared_ptr<std::atomic<bool>> m_idleTimerActive;
    std::vector<Watched> m_watched;
    int m_inotifyFd = -1;
    std::unordered_map<std::string, int> m_dirWatches;
    std::unordered_map<std::string, int> m_fileWatches;
    muzaiten::native::NativeTimer m_timer;
    muzaiten::native::NativeTimer m_retryTimer;
};

struct WalCheckpointer::State {
    std::atomic<bool> stopped{false};
    std::shared_ptr<std::atomic<bool>> idleTimerActive = std::make_shared<std::atomic<bool>>(false);
    muzaiten::native::EventLoop workerLoop;
    std::unique_ptr<WalCheckpointWorker> worker;
    std::mutex waitersMutex;
    std::vector<std::function<void()>> stopWaiters;
    std::jthread thread;
};

WalCheckpointer::CommitOutcome WalCheckpointer::notifyWalCommit(std::string_view databasePath, int walFrames)
{
    if (walFrames < kForcedCheckpointFrames || databasePath.empty()) return CommitOutcome::BelowThreshold;
    const std::shared_ptr<WatchSlot> slot = findWatchSlot(canonicalDbPath(databasePath));
    if (!slot) return CommitOutcome::Unavailable;
    {
        std::lock_guard lock(slot->mutex);
        if (std::this_thread::get_id() == slot->workerThreadId) return CommitOutcome::Unavailable;
    }
    const bool onGui = ThreadGuard::onGuiThread();
    const bool waitForCheckpoint = walFrames >= kMaxWalFrames && !onGui;
    std::unique_lock lock(slot->mutex);
    if (slot->stopped || slot->worker == nullptr || slot->workerLoop == nullptr) return CommitOutcome::Unavailable;
    const std::uint64_t targetEpoch = ++slot->requestedEpoch;
    if (!slot->wakePosted) {
        slot->wakePosted = true;
        WalCheckpointWorker *worker = slot->worker;
        slot->workerLoop->post([worker, slot]() { worker->checkpointSlot(slot); });
    }
    if (onGui) return CommitOutcome::DeferredGui;
    if (!waitForCheckpoint) return CommitOutcome::BelowThreshold;

    slot->cv.wait(lock, [&] { return slot->stopped || slot->attemptEpoch >= targetEpoch; });
    if (slot->stopped) return CommitOutcome::Unavailable;
    if (slot->checkpointedEpoch >= targetEpoch) return CommitOutcome::Checkpointed;
    if (slot->lastOutcome == CommitOutcome::Unavailable) return CommitOutcome::Unavailable;

    // A concurrent reader prevented PASSIVE from copying through this commit.
    // Wait briefly (rate-limited across bursts so a reader-dependent caller
    // cannot deadlock or stall per row) while the worker retries.
    const auto now = std::chrono::steady_clock::now();
    constexpr auto kBlockedRetryBudget = std::chrono::milliseconds(120);
    constexpr auto kBlockedWaitCooldown = std::chrono::milliseconds(250);
    if (slot->blockedWaitInFlight) {
        const auto deadline = slot->blockedWaitDeadline;
        slot->cv.wait_until(lock, deadline, [&] {
            return slot->stopped || slot->checkpointedEpoch >= targetEpoch || !slot->blockedWaitInFlight;
        });
    } else if (slot->lastBlockedWaitEnd == std::chrono::steady_clock::time_point{}
               || now >= slot->lastBlockedWaitEnd + kBlockedWaitCooldown) {
        slot->blockedWaitInFlight = true;
        slot->blockedWaitDeadline = now + kBlockedRetryBudget;
        const auto deadline = slot->blockedWaitDeadline;
        slot->cv.wait_until(lock, deadline, [&] {
            return slot->stopped || slot->checkpointedEpoch >= targetEpoch;
        });
        slot->blockedWaitInFlight = false;
        if (!slot->stopped && slot->checkpointedEpoch < targetEpoch) {
            slot->lastBlockedWaitEnd = std::chrono::steady_clock::now();
        }
        slot->cv.notify_all();
    }
    if (slot->stopped) return CommitOutcome::Unavailable;
    if (slot->checkpointedEpoch >= targetEpoch) return CommitOutcome::Checkpointed;
    return slot->lastOutcome == CommitOutcome::Unavailable
        ? CommitOutcome::Unavailable
        : CommitOutcome::BlockedByReader;
}

void WalCheckpointer::setAfterCheckpointHookForTest(std::function<void(const std::string &databasePath, bool fromPoll)> hook)
{
    auto &registry = watchRegistry();
    std::lock_guard lock(registry.mutex);
    registry.afterCheckpointHook = std::move(hook);
}

WalCheckpointer::SlotStatus WalCheckpointer::slotStatus(const StoreFile &file)
{
    SlotStatus status;
    if (file.path().empty()) return status;
    const std::shared_ptr<WatchSlot> slot = findWatchSlot(canonicalDbPath(file.path()));
    if (!slot) return status;
    std::lock_guard lock(slot->mutex);
    status.watched = !slot->stopped;
    status.lastLogFrames = slot->lastLogFrames;
    status.lastCheckpointedFrames = slot->lastCheckpointedFrames;
    status.lastOutcome = slot->lastOutcome;
    status.requestedEpoch = slot->requestedEpoch;
    status.attemptEpoch = slot->attemptEpoch;
    status.checkpointedEpoch = slot->checkpointedEpoch;
    return status;
}

WalCheckpointer::WalCheckpointer(std::chrono::milliseconds pollInterval)
    : m_state(std::make_shared<State>())
{
    MUZAITEN_ASSERT_NOT_GUI("WalCheckpointer::WalCheckpointer");
    m_state->worker = std::make_unique<WalCheckpointWorker>(m_state->workerLoop, pollInterval, m_state->idleTimerActive);
    auto state = m_state;
    m_state->thread = std::jthread([state]() {
        ::pthread_setname_np(::pthread_self(), "WalCheckpointer");
        state->workerLoop.run();
        state->worker->shutdown();
        state->stopped.store(true, std::memory_order_release);
        std::vector<std::function<void()>> waiters;
        {
            std::lock_guard lock(state->waitersMutex);
            waiters.swap(state->stopWaiters);
        }
        for (auto &w : waiters) {
            if (w) w();
        }
    });
}

WalCheckpointer::~WalCheckpointer()
{
    shutdown({});
    if (m_state && m_state->thread.joinable() && std::this_thread::get_id() != m_state->thread.get_id()) {
        m_state->thread.join();
    }
}

bool WalCheckpointer::isStopped() const
{
    return m_state->stopped.load(std::memory_order_acquire);
}

bool WalCheckpointer::isIdleTimerActiveForTest() const
{
    return m_state->idleTimerActive->load(std::memory_order_acquire);
}

void WalCheckpointer::shutdown(muzaiten::native::AliveToken guard, std::function<void()> done)
{
    auto *callerLoop = &muzaiten::native::EventLoop::requireCurrent();
    if (done) {
        auto delivered = std::make_shared<std::atomic<bool>>(false);
        auto notify = [guard = std::move(guard), callerLoop, delivered, done = std::move(done)]() mutable {
            if (delivered->exchange(true, std::memory_order_acq_rel)) return;
            if (!guard.isEmpty()) {
                muzaiten::native::postGuarded(*callerLoop, guard, std::move(done));
            } else {
                callerLoop->post(std::move(done));
            }
        };
        if (isStopped()) {
            notify();
        } else {
            bool alreadyStopped = false;
            {
                std::lock_guard lock(m_state->waitersMutex);
                if (isStopped()) {
                    alreadyStopped = true;
                } else {
                    m_state->stopWaiters.push_back(notify);
                }
            }
            if (alreadyStopped) {
                notify();
            }
        }
    }
    if (m_shutdownRequested) return;
    m_shutdownRequested = true;
    auto state = m_state;
    m_state->workerLoop.post([state]() {
        state->worker->shutdown();
        state->workerLoop.quit();
    });
}

bool WalCheckpointer::watch(const StoreFile &file)
{
    MUZAITEN_ASSERT_NOT_GUI("WalCheckpointer::watch");
    if (m_shutdownRequested || isStopped()) return false;
    std::promise<bool> promise;
    auto future = promise.get_future();
    const std::string path = file.path();
    auto state = m_state;
    m_state->workerLoop.post([state, path, promise = std::move(promise)]() mutable {
        promise.set_value(state->worker->watch(path));
    });
    return future.get();
}
