#include "db/WalCheckpointer.h"
#include "db/SqlUtil.h"
#include "core/ThreadGuard.h"

#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QHash>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTimer>
#include <QVariant>

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <vector>

namespace {

struct WatchSlot {
    std::mutex mutex;
    std::condition_variable cv;
    quint64 requestedEpoch = 0;
    quint64 attemptEpoch = 0;
    quint64 checkpointedEpoch = 0;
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
    QThread *workerThread = nullptr;
    QString connectionName;
};

struct WatchRegistry {
    std::mutex mutex;
    QHash<QString, std::vector<std::shared_ptr<WatchSlot>>> byPath;
    std::function<void(const QString &, bool)> afterCheckpointHook;
};

WatchRegistry &watchRegistry()
{
    static WatchRegistry registry;
    return registry;
}

void invokeAfterCheckpointHook(const QString &canonicalPath, bool fromPoll)
{
    std::function<void(const QString &, bool)> hook;
    {
        auto &registry = watchRegistry();
        std::lock_guard lock(registry.mutex);
        hook = registry.afterCheckpointHook;
    }
    if (hook) hook(canonicalPath, fromPoll);
}

QString canonicalDbPath(const QString &path)
{
    const QFileInfo info(path);
    const QString canonical = info.canonicalFilePath();
    return canonical.isEmpty() ? info.absoluteFilePath() : canonical;
}

void registerWatchSlot(const QString &canonicalPath, const std::shared_ptr<WatchSlot> &slot)
{
    auto &registry = watchRegistry();
    std::lock_guard lock(registry.mutex);
    registry.byPath[canonicalPath].push_back(slot);
}

void unregisterWatchSlot(const QString &canonicalPath, const std::shared_ptr<WatchSlot> &slot)
{
    auto &registry = watchRegistry();
    std::lock_guard lock(registry.mutex);
    const auto it = registry.byPath.find(canonicalPath);
    if (it == registry.byPath.end()) return;
    auto &entries = it.value();
    entries.erase(std::remove(entries.begin(), entries.end(), slot), entries.end());
    if (entries.empty()) registry.byPath.erase(it);
}

std::shared_ptr<WatchSlot> findWatchSlot(const QString &canonicalPath)
{
    auto &registry = watchRegistry();
    std::lock_guard lock(registry.mutex);
    const auto it = registry.byPath.constFind(canonicalPath);
    if (it == registry.byPath.cend() || it.value().empty()) return {};
    return it.value().back();
}

} // namespace

// Lives on the checkpointer's thread; every connection it holds is opened,
// used and closed there.
class WalCheckpointWorker final : public QObject {
public:
    WalCheckpointWorker(std::chrono::milliseconds pollInterval,
                        std::shared_ptr<std::atomic<bool>> idleTimerActive)
        : m_pollInterval(pollInterval),
          m_idleTimerActive(std::move(idleTimerActive))
    {
    }

    bool watch(const QString &path)
    {
        Watched watched;
        watched.connectionName = QStringLiteral("muzaiten-wal-checkpoint-%1-%2")
                                     .arg(reinterpret_cast<quintptr>(this))
                                     .arg(m_watched.size());
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), watched.connectionName);
        db.setDatabaseName(path);
        bool ready = db.open();
        if (ready) {
            QSqlQuery query(db);
            // No busy timeout: a checkpoint never waits, and a WAL restart
            // that finds a writer leaves the restart to that writer.
            ready = query.exec(QStringLiteral("PRAGMA busy_timeout=0"))
                && query.exec(QStringLiteral("PRAGMA synchronous=NORMAL"))
                // A restart committed here truncates the WAL to its new frames.
                && query.exec(QStringLiteral("PRAGMA journal_size_limit=0"))
                && query.exec(QStringLiteral("PRAGMA journal_mode")) && query.next()
                && query.value(0).toString().compare(QLatin1String("wal"), Qt::CaseInsensitive) == 0;
            query.finish();
            if (ready && query.exec(QStringLiteral("PRAGMA page_size")) && query.next()) {
                watched.frameBytes = query.value(0).toLongLong() + 24;
            }
            ready = ready && watched.frameBytes > 24;
        }
        const std::optional<qint64> version = ready ? dataVersion(db) : std::nullopt;
        if (!version) {
            db.close();
            db = QSqlDatabase();
            QSqlDatabase::removeDatabase(watched.connectionName);
            return false;
        }
        watched.canonicalPath = canonicalDbPath(path);
        watched.walPath = path + QStringLiteral("-wal");
        watched.dataVersion = *version;
        watched.slot = std::make_shared<WatchSlot>();
        watched.slot->worker = this;
        watched.slot->workerThread = QThread::currentThread();
        watched.slot->connectionName = watched.connectionName;
        registerWatchSlot(watched.canonicalPath, watched.slot);
        const QString walPath = watched.walPath;
        const QString parentDir = QFileInfo(walPath).absolutePath();
        m_watched.push_back(std::move(watched));
        ensureWatcher();
        if (!parentDir.isEmpty() && !m_fsWatcher->directories().contains(parentDir)) {
            m_fsWatcher->addPath(parentDir);
        }
        if (QFileInfo::exists(walPath) && !m_fsWatcher->files().contains(walPath)) {
            m_fsWatcher->addPath(walPath);
        }
        if (m_timer == nullptr) {
            m_timer = new QTimer(this);
            m_timer->setSingleShot(true);
            m_timer->setTimerType(Qt::CoarseTimer);
            m_timer->setInterval(m_pollInterval);
            connect(m_timer, &QTimer::timeout, this, [this] { poll(); });
        }
        checkAndArmIdlePoll();
        return true;
    }

    void checkpointSlot(const std::shared_ptr<WatchSlot> &slot)
    {
        for (;;) {
            quint64 epochToServe = 0;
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
        delete m_fsWatcher;
        m_fsWatcher = nullptr;
        delete m_timer;
        m_timer = nullptr;
        if (m_idleTimerActive) m_idleTimerActive->store(false, std::memory_order_release);
        delete m_retryTimer;
        m_retryTimer = nullptr;
        for (const Watched &watched : m_watched) {
            unregisterWatchSlot(watched.canonicalPath, watched.slot);
            if (watched.slot) {
                std::lock_guard lock(watched.slot->mutex);
                watched.slot->stopped = true;
                watched.slot->retryPending = false;
                watched.slot->worker = nullptr;
                watched.slot->cv.notify_all();
            }
            {
                QSqlDatabase db = QSqlDatabase::database(watched.connectionName, false);
                db.close();
            }
            QSqlDatabase::removeDatabase(watched.connectionName);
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
        QString connectionName;
        QString canonicalPath;
        QString walPath;
        qint64 frameBytes = 0;
        qint64 dataVersion = 0;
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
        QSqlDatabase db = QSqlDatabase::database(slot->connectionName, false);
        if (!db.isOpen()) return {};
        const CheckpointResult res = checkpoint(db);
        QString canonicalPath;
        for (Watched &watched : m_watched) {
            if (watched.slot == slot) {
                canonicalPath = watched.canonicalPath;
                if (const std::optional<qint64> version = dataVersion(db)) {
                    watched.dataVersion = *version;
                }
                break;
            }
        }
        if (!canonicalPath.isEmpty()) invokeAfterCheckpointHook(canonicalPath, fromPoll);
        return res;
    }

    void ensureRetryTimerRunning()
    {
        if (m_retryTimer == nullptr) {
            m_retryTimer = new QTimer(this);
            m_retryTimer->setTimerType(Qt::PreciseTimer);
            m_retryTimer->setInterval(std::chrono::milliseconds(15));
            connect(m_retryTimer, &QTimer::timeout, this, [this] { retryBlockedSlots(); });
        }
        if (!m_retryTimer->isActive()) m_retryTimer->start();
    }

    bool publishCheckpointResult(const std::shared_ptr<WatchSlot> &slot, quint64 epochToServe,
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
            quint64 epochToServe = 0;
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
        if (!anyPending && m_retryTimer != nullptr) {
            m_retryTimer->stop();
        }
    }

    static std::optional<qint64> dataVersion(const QSqlDatabase &db)
    {
        QSqlQuery query(db);
        if (!query.exec(QStringLiteral("PRAGMA data_version")) || !query.next()) return std::nullopt;
        return query.value(0).toLongLong();
    }

    static qint64 walFrames(const Watched &watched)
    {
        return std::max<qint64>(0, QFileInfo(watched.walPath).size() - 32) / watched.frameBytes;
    }

    void ensureWatcher()
    {
        if (m_fsWatcher != nullptr) return;
        m_fsWatcher = new QFileSystemWatcher(this);
        connect(m_fsWatcher, &QFileSystemWatcher::fileChanged, this, [this](const QString &) {
            onFilesystemActivity();
        });
        connect(m_fsWatcher, &QFileSystemWatcher::directoryChanged, this, [this](const QString &) {
            onFilesystemActivity();
        });
    }

    void onFilesystemActivity()
    {
        if (m_fsWatcher != nullptr) {
            const QStringList tracked = m_fsWatcher->files();
            for (const Watched &watched : m_watched) {
                if (QFileInfo::exists(watched.walPath) && !tracked.contains(watched.walPath)) {
                    m_fsWatcher->addPath(watched.walPath);
                }
            }
        }
        checkAndArmIdlePoll();
    }

    void checkAndArmIdlePoll()
    {
        if (m_timer == nullptr) return;
        bool anyDirty = false;
        for (const Watched &watched : m_watched) {
            if (walFrames(watched) >= WalCheckpointer::kIdleCheckpointFrames) {
                anyDirty = true;
                break;
            }
        }
        if (anyDirty) {
            if (!m_timer->isActive()) {
                m_timer->start();
            }
            if (m_idleTimerActive) m_idleTimerActive->store(true, std::memory_order_release);
        } else if (!m_timer->isActive()) {
            if (m_idleTimerActive) m_idleTimerActive->store(false, std::memory_order_release);
        }
    }

    void poll()
    {
        if (m_idleTimerActive) m_idleTimerActive->store(false, std::memory_order_release);
        for (Watched &watched : m_watched) {
            // The WAL file holds a 32-byte header and then whole frames; this
            // connection's restarts truncate it, so its size counts the frames
            // written since. A restart by a writer that checkpoints its own
            // commits leaves the size behind, which keeps this count high
            // until the next restart here truncates the file.
            const qint64 frames = walFrames(watched);
            if (frames < WalCheckpointer::kIdleCheckpointFrames) continue;
            const QSqlDatabase db = QSqlDatabase::database(watched.connectionName, false);
            const std::optional<qint64> version = dataVersion(db);
            if (!version) continue;
            const bool paused = *version == watched.dataVersion;
            watched.dataVersion = *version;
            if (paused || frames >= WalCheckpointer::kForcedCheckpointFrames) {
                quint64 epochBefore = 0;
                if (watched.slot) {
                    std::lock_guard lock(watched.slot->mutex);
                    epochBefore = watched.slot->requestedEpoch;
                }
                const CheckpointResult res = checkpoint(db);
                if (const std::optional<qint64> updatedVersion = dataVersion(db)) {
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

    static CheckpointResult checkpoint(QSqlDatabase db)
    {
        CheckpointResult res;
        QSqlQuery query(db);
        if (!query.exec(QStringLiteral("PRAGMA wal_checkpoint(PASSIVE)")) || !query.next()) return res;
        res.executed = true;
        res.busy = query.value(0).toInt() != 0;
        res.logFrames = query.value(1).toInt();
        res.checkpointedFrames = query.value(2).toInt();
        const bool complete = !res.busy && res.logFrames >= 0 && res.checkpointedFrames >= res.logFrames;
        query.finish();
        // A writer that holds the lock restarts the WAL itself.
        if (!complete || res.logFrames <= 1 || !query.exec(QStringLiteral("BEGIN IMMEDIATE"))) return res;
        if (SqlUtil::writeWalFrame(db, nullptr) && db.commit()) {
            res.restarted = true;
        } else {
            db.rollback();
        }
        return res;
    }

    std::chrono::milliseconds m_pollInterval;
    std::shared_ptr<std::atomic<bool>> m_idleTimerActive;
    std::vector<Watched> m_watched;
    QFileSystemWatcher *m_fsWatcher = nullptr;
    QTimer *m_timer = nullptr;
    QTimer *m_retryTimer = nullptr;
};

struct WalCheckpointer::State {
    std::atomic<bool> stopped{false};
    std::shared_ptr<std::atomic<bool>> idleTimerActive = std::make_shared<std::atomic<bool>>(false);
};

WalCheckpointer::CommitOutcome WalCheckpointer::notifyWalCommit(const QString &databasePath, int walFrames)
{
    if (walFrames < kForcedCheckpointFrames || databasePath.isEmpty()) return CommitOutcome::BelowThreshold;
    const std::shared_ptr<WatchSlot> slot = findWatchSlot(canonicalDbPath(databasePath));
    if (!slot || QThread::currentThread() == slot->workerThread) return CommitOutcome::Unavailable;
    const bool onGui = ThreadGuard::onGuiThread();
    const bool waitForCheckpoint = walFrames >= kMaxWalFrames && !onGui;
    std::unique_lock lock(slot->mutex);
    if (slot->stopped || slot->worker == nullptr) return CommitOutcome::Unavailable;
    const quint64 targetEpoch = ++slot->requestedEpoch;
    if (!slot->wakePosted) {
        slot->wakePosted = true;
        WalCheckpointWorker *worker = slot->worker;
        QMetaObject::invokeMethod(worker, [worker, slot] { worker->checkpointSlot(slot); }, Qt::QueuedConnection);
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

void WalCheckpointer::setAfterCheckpointHookForTest(std::function<void(const QString &databasePath, bool fromPoll)> hook)
{
    auto &registry = watchRegistry();
    std::lock_guard lock(registry.mutex);
    registry.afterCheckpointHook = std::move(hook);
}

WalCheckpointer::SlotStatus WalCheckpointer::slotStatus(const StoreFile &file)
{
    SlotStatus status;
    if (file.path().isEmpty()) return status;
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
    : m_state(std::make_shared<State>()), m_thread(new QThread),
      m_worker(new WalCheckpointWorker(pollInterval, m_state->idleTimerActive))
{
    MUZAITEN_ASSERT_NOT_GUI("WalCheckpointer::WalCheckpointer");
    m_thread->setObjectName(QStringLiteral("WalCheckpointer"));
    m_worker->moveToThread(m_thread);
    QObject::connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    QObject::connect(m_thread, &QThread::finished, m_thread,
                     [state = m_state] { state->stopped.store(true, std::memory_order_release); }, Qt::DirectConnection);
    QObject::connect(m_thread, &QThread::finished, m_thread, &QObject::deleteLater);
    m_thread->start(QThread::LowPriority);
}

WalCheckpointer::~WalCheckpointer()
{
    shutdown(nullptr);
}

bool WalCheckpointer::isStopped() const
{
    return m_state->stopped.load(std::memory_order_acquire);
}

bool WalCheckpointer::isIdleTimerActiveForTest() const
{
    return m_state->idleTimerActive->load(std::memory_order_acquire);
}

void WalCheckpointer::shutdown(QObject *context, std::function<void()> done)
{
    if (isStopped()) {
        if (context && done) QMetaObject::invokeMethod(context, std::move(done), Qt::QueuedConnection);
        return;
    }
    if (context && done) {
        QPointer<QObject> guard(context);
        const auto delivered = std::make_shared<std::atomic<bool>>(false);
        const auto finish = [guard, delivered, done = std::move(done)] {
            if (!delivered->exchange(true) && guard && done) done();
        };
        QObject::connect(m_thread, &QThread::finished, context, finish, Qt::QueuedConnection);
        if (isStopped()) QMetaObject::invokeMethod(context, finish, Qt::QueuedConnection);
    }
    if (m_shutdownRequested) return;
    m_shutdownRequested = true;
    QMetaObject::invokeMethod(m_worker, [worker = m_worker, thread = m_thread] {
        worker->shutdown();
        thread->quit();
    }, Qt::QueuedConnection);
}

bool WalCheckpointer::watch(const StoreFile &file)
{
    MUZAITEN_ASSERT_NOT_GUI("WalCheckpointer::watch");
    if (m_shutdownRequested || isStopped()) return false;
    bool watching = false;
    QMetaObject::invokeMethod(m_worker, [worker = m_worker, &file, &watching] { watching = worker->watch(file.path()); },
                              Qt::BlockingQueuedConnection);
    return watching;
}
