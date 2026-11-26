#include "db/WalCheckpointer.h"
#include "db/SqlUtil.h"
#include "core/ThreadGuard.h"

#include <QFileInfo>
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
    quint64 completedEpoch = 0;
    bool wakePosted = false;
    bool stopped = false;
    WalCheckpointWorker *worker = nullptr;
    QThread *workerThread = nullptr;
    QString connectionName;
};

struct WatchRegistry {
    std::mutex mutex;
    QHash<QString, std::vector<std::shared_ptr<WatchSlot>>> byPath;
};

WatchRegistry &watchRegistry()
{
    static WatchRegistry registry;
    return registry;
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
    explicit WalCheckpointWorker(std::chrono::milliseconds pollInterval)
        : m_pollInterval(pollInterval)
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
        m_watched.push_back(std::move(watched));
        if (m_timer == nullptr) {
            m_timer = new QTimer(this);
            m_timer->setTimerType(Qt::CoarseTimer);
            m_timer->setInterval(m_pollInterval);
            connect(m_timer, &QTimer::timeout, this, [this] { poll(); });
            m_timer->start();
        }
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
                    slot->cv.notify_all();
                    return;
                }
                if (slot->completedEpoch >= slot->requestedEpoch) {
                    slot->wakePosted = false;
                    return;
                }
                epochToServe = slot->requestedEpoch;
            }
            QSqlDatabase db = QSqlDatabase::database(slot->connectionName, false);
            if (db.isOpen()) {
                checkpoint(db);
                for (Watched &watched : m_watched) {
                    if (watched.slot == slot) {
                        if (const std::optional<qint64> version = dataVersion(db)) {
                            watched.dataVersion = *version;
                        }
                        break;
                    }
                }
            }
            {
                std::lock_guard lock(slot->mutex);
                slot->completedEpoch = std::max(slot->completedEpoch, epochToServe);
                slot->cv.notify_all();
                if (slot->completedEpoch >= slot->requestedEpoch || slot->stopped) {
                    slot->wakePosted = false;
                    return;
                }
            }
        }
    }

    void shutdown()
    {
        delete m_timer;
        m_timer = nullptr;
        for (const Watched &watched : m_watched) {
            unregisterWatchSlot(watched.canonicalPath, watched.slot);
            if (watched.slot) {
                std::lock_guard lock(watched.slot->mutex);
                watched.slot->stopped = true;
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
    struct Watched {
        QString connectionName;
        QString canonicalPath;
        QString walPath;
        qint64 frameBytes = 0;
        qint64 dataVersion = 0;
        std::shared_ptr<WatchSlot> slot;
    };

    static std::optional<qint64> dataVersion(const QSqlDatabase &db)
    {
        QSqlQuery query(db);
        if (!query.exec(QStringLiteral("PRAGMA data_version")) || !query.next()) return std::nullopt;
        return query.value(0).toLongLong();
    }

    void poll()
    {
        for (Watched &watched : m_watched) {
            // The WAL file holds a 32-byte header and then whole frames; this
            // connection's restarts truncate it, so its size counts the frames
            // written since. A restart by a writer that checkpoints its own
            // commits leaves the size behind, which keeps this count high
            // until the next restart here truncates the file.
            const qint64 frames = std::max<qint64>(0, QFileInfo(watched.walPath).size() - 32) / watched.frameBytes;
            if (frames < WalCheckpointer::kIdleCheckpointFrames) continue;
            const QSqlDatabase db = QSqlDatabase::database(watched.connectionName, false);
            const std::optional<qint64> version = dataVersion(db);
            if (!version) continue;
            const bool paused = *version == watched.dataVersion;
            watched.dataVersion = *version;
            if (paused || frames >= WalCheckpointer::kForcedCheckpointFrames) checkpoint(db);
        }
    }

    static void checkpoint(QSqlDatabase db)
    {
        QSqlQuery query(db);
        if (!query.exec(QStringLiteral("PRAGMA wal_checkpoint(PASSIVE)")) || !query.next()) return;
        const int logFrames = query.value(1).toInt();
        const bool complete = query.value(0).toInt() == 0 && logFrames > 1 && logFrames == query.value(2).toInt();
        query.finish();
        // A writer that holds the lock restarts the WAL itself.
        if (!complete || !query.exec(QStringLiteral("BEGIN IMMEDIATE"))) return;
        if (!SqlUtil::writeWalFrame(db, nullptr) || !db.commit()) db.rollback();
    }

    std::chrono::milliseconds m_pollInterval;
    std::vector<Watched> m_watched;
    QTimer *m_timer = nullptr;
};

struct WalCheckpointer::State {
    std::atomic<bool> stopped{false};
};

void WalCheckpointer::notifyWalCommit(const QString &databasePath, int walFrames)
{
    if (walFrames < kForcedCheckpointFrames || databasePath.isEmpty()) return;
    const std::shared_ptr<WatchSlot> slot = findWatchSlot(canonicalDbPath(databasePath));
    if (!slot || QThread::currentThread() == slot->workerThread) return;
    const bool waitForCheckpoint = walFrames >= kMaxWalFrames && !ThreadGuard::onGuiThread();
    std::unique_lock lock(slot->mutex);
    if (slot->stopped || slot->worker == nullptr) return;
    const quint64 targetEpoch = ++slot->requestedEpoch;
    if (!slot->wakePosted) {
        slot->wakePosted = true;
        WalCheckpointWorker *worker = slot->worker;
        QMetaObject::invokeMethod(worker, [worker, slot] { worker->checkpointSlot(slot); }, Qt::QueuedConnection);
    }
    if (waitForCheckpoint) {
        slot->cv.wait(lock, [&] { return slot->stopped || slot->completedEpoch >= targetEpoch; });
    }
}

WalCheckpointer::WalCheckpointer(std::chrono::milliseconds pollInterval)
    : m_state(std::make_shared<State>()), m_thread(new QThread),
      m_worker(new WalCheckpointWorker(pollInterval))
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
