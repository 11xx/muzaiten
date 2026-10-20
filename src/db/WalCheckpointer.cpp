#include "db/WalCheckpointer.h"
#include "db/SqlUtil.h"

#include <QObject>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTimer>
#include <QVariant>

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
                && query.exec(QStringLiteral("PRAGMA journal_mode")) && query.next()
                && query.value(0).toString().compare(QLatin1String("wal"), Qt::CaseInsensitive) == 0;
        }
        const std::optional<qint64> version = ready ? dataVersion(db) : std::nullopt;
        if (!version) {
            db.close();
            db = QSqlDatabase();
            QSqlDatabase::removeDatabase(watched.connectionName);
            return false;
        }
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
        qint64 dataVersion = 0;
        // Consecutive polls that found new commits since the last checkpoint.
        int dirtyPolls = 0;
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
            const QSqlDatabase db = QSqlDatabase::database(watched.connectionName, false);
            const std::optional<qint64> version = dataVersion(db);
            if (!version) continue;
            const bool changed = *version != watched.dataVersion;
            watched.dataVersion = *version;
            if (changed) {
                if (++watched.dirtyPolls < WalCheckpointer::kMaxDeferredPolls) continue;
            } else if (watched.dirtyPolls == 0) {
                continue;
            }
            if (checkpoint(db)) watched.dirtyPolls = 0;
        }
    }

    // True when every frame was copied; false leaves the database dirty for
    // the next poll to retry.
    static bool checkpoint(QSqlDatabase db)
    {
        QSqlQuery query(db);
        if (!query.exec(QStringLiteral("PRAGMA wal_checkpoint(PASSIVE)")) || !query.next()) return false;
        const bool complete = query.value(0).toInt() == 0 && query.value(1).toInt() == query.value(2).toInt();
        query.finish();
        if (!complete) return false;
        // A busy writer restarts the WAL itself, so a refused transaction is
        // not retried.
        if (!query.exec(QStringLiteral("BEGIN IMMEDIATE"))) return true;
        if (!SqlUtil::writeWalFrame(db, nullptr) || !db.commit()) db.rollback();
        return true;
    }

    std::chrono::milliseconds m_pollInterval;
    std::vector<Watched> m_watched;
    QTimer *m_timer = nullptr;
};

WalCheckpointer::WalCheckpointer(std::chrono::milliseconds pollInterval)
    : m_worker(new WalCheckpointWorker(pollInterval))
{
    m_thread.setObjectName(QStringLiteral("WalCheckpointer"));
    m_worker->moveToThread(&m_thread);
    QObject::connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    m_thread.start(QThread::LowPriority);
}

WalCheckpointer::~WalCheckpointer()
{
    QMetaObject::invokeMethod(m_worker, [worker = m_worker] { worker->shutdown(); }, Qt::BlockingQueuedConnection);
    m_thread.quit();
    m_thread.wait();
}

bool WalCheckpointer::watch(const QString &path)
{
    bool watching = false;
    QMetaObject::invokeMethod(m_worker, [worker = m_worker, &path, &watching] { watching = worker->watch(path); },
                              Qt::BlockingQueuedConnection);
    return watching;
}
