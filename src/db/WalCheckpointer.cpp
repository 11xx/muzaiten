#include "db/WalCheckpointer.h"
#include "db/SqlUtil.h"
#include "core/ThreadGuard.h"

#include <QFileInfo>
#include <QObject>
#include <QPointer>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTimer>
#include <QVariant>

#include <algorithm>
#include <optional>
#include <vector>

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
        watched.walPath = path + QStringLiteral("-wal");
        watched.dataVersion = *version;
        m_watched.push_back(watched);
        if (m_timer == nullptr) {
            m_timer = new QTimer(this);
            m_timer->setTimerType(Qt::CoarseTimer);
            m_timer->setInterval(m_pollInterval);
            connect(m_timer, &QTimer::timeout, this, [this] { poll(); });
            m_timer->start();
        }
        return true;
    }

    void shutdown()
    {
        delete m_timer;
        m_timer = nullptr;
        for (const Watched &watched : m_watched) {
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
        QString walPath;
        qint64 frameBytes = 0;
        qint64 dataVersion = 0;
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
        const bool complete = query.value(0).toInt() == 0 && query.value(1).toInt() == query.value(2).toInt();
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
