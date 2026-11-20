#include "scanner/ScanIngestService.h"

#include "db/Database.h"
#include "scanner/ScanDelivery.h"

#include <QFileInfo>
#include <QLoggingCategory>
#include <QThread>
#include <QUuid>

#include <thread>

Q_LOGGING_CATEGORY(scanIngestLog, "muzaiten.scan.ingest")

namespace {

// Releases a committed write's slot once its notification has been delivered.
// A notification dropped undelivered (the service destroyed first) closes the
// gate instead, so the producer never waits for it.
class Acknowledgement final {
public:
    explicit Acknowledgement(std::shared_ptr<ScanDelivery> delivery) : m_delivery(std::move(delivery)) {}
    ~Acknowledgement()
    {
        if (!m_released) {
            m_delivery->close();
            m_delivery->release();
        }
    }
    Acknowledgement(const Acknowledgement &) = delete;
    Acknowledgement &operator=(const Acknowledgement &) = delete;

    void release()
    {
        m_released = true;
        m_delivery->release();
    }

private:
    std::shared_ptr<ScanDelivery> m_delivery;
    bool m_released = false;
};

} // namespace

// Lives on the service thread and owns the connection; every member runs there.
class ScanIngestService::Worker final : public QObject {
public:
    Worker(ScanIngestService &service, StoreFile databasePath, Options options)
        : m_service(service)
        , m_databasePath(std::move(databasePath))
        , m_options(options)
    {
    }

    void placeholders(quint64 run, const QVector<Track> &tracks, const std::shared_ptr<ScanDelivery> &delivery)
    {
        if (!admit(*delivery)) {
            return;
        }
        if (!open() || !m_database->insertEnumeratedPlaceholders(tracks)) {
            fail(run, *delivery, false);
            return;
        }
        holdForWalBrake(*delivery);
        const qsizetype rows = tracks.size();
        notify([run, rows](ScanIngestService &service) { emit service.placeholdersCommitted(run, rows); });
        delivery->release();
    }

    void tags(quint64 run, const QVector<Track> &tracks, const std::shared_ptr<ScanDelivery> &delivery)
    {
        if (!admit(*delivery)) {
            return;
        }
        if (tracks.isEmpty()) {
            delivery->release();
            return;
        }
        if (!open() || !m_database->beginImmediateTransaction()) {
            fail(run, *delivery, false);
            return;
        }
        for (const Track &track : tracks) {
            if (!m_database->upsertTrack(track)) {
                fail(run, *delivery, true);
                return;
            }
        }
        if (!m_database->commitTransaction()) {
            fail(run, *delivery, true);
            return;
        }
        holdForWalBrake(*delivery);
        notify([run, tracks, ack = std::make_shared<Acknowledgement>(delivery)](ScanIngestService &service) {
            emit service.tracksCommitted(run, tracks);
            ack->release();
        });
    }

    void availability(quint64 run, const QStringList &paths, bool missing, const std::shared_ptr<ScanDelivery> &delivery)
    {
        if (!admit(*delivery)) {
            return;
        }
        if (!open() || !m_database->beginImmediateTransaction()) {
            fail(run, *delivery, false);
            return;
        }
        auto changed = m_database->setTracksMissing(paths, missing);
        if (!changed || !m_database->commitTransaction()) {
            fail(run, *delivery, true);
            return;
        }
        holdForWalBrake(*delivery);
        notify([run, paths = std::move(*changed), missing, delivery, ack = std::make_shared<Acknowledgement>(delivery)](ScanIngestService &service) {
            if (missing) emit service.missingMarked(run, paths, delivery);
            else emit service.presentMarked(run, paths, delivery);
            ack->release();
        });
    }

    void beginSession()
    {
        m_session = true;
        if (m_database) {
            m_database->beginScanSession();
        }
    }

    // The connection, and its page cache, lives from a session's first write
    // to the session's end; a later write opens a fresh one.
    void endSession()
    {
        m_session = false;
        m_database.reset();
        m_error.clear();
    }

    void stamp(quint64 run, int scanRootId, const QString &lastError)
    {
        if (m_service.m_stopping) {
            return;
        }
        if (!open() || !m_database->setScanRootLastScanned(scanRootId, lastError)) {
            const QString error = m_database ? m_database->lastError() : m_error;
            notify([run, error](ScanIngestService &service) { emit service.failed(run, error); });
        }
    }

    void barrier(std::function<void()> done)
    {
        notify([done = std::move(done)](ScanIngestService &) { done(); });
    }

    void shutdown()
    {
        m_database.reset();
    }

private:
    // A write is skipped, and its slot released, once the gate is closed or the
    // service is stopping; a stopping service closes the gate for the producer.
    bool admit(ScanDelivery &delivery)
    {
        if (m_service.m_stopping) {
            delivery.close();
        }
        if (delivery.state().closed) {
            delivery.release();
            return false;
        }
        return true;
    }

    bool open()
    {
        if (m_database) {
            return true;
        }
        if (!m_error.isEmpty()) {
            return false;
        }
        auto database = std::make_unique<Database>(
            QStringLiteral("scan-ingest-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        if (!database->open(m_databasePath.path())) {
            m_error = database->lastError();
            return false;
        }
        if (m_session) {
            database->beginScanSession();
        }
        m_database = std::move(database);
        return true;
    }

    // Rolls back the open transaction, if any, reports the run's failure on the
    // owner's thread, then closes the gate so the producer stops.
    void fail(quint64 run, ScanDelivery &delivery, bool inTransaction)
    {
        const QString error = m_database ? m_database->lastError() : m_error;
        if (inTransaction) {
            m_database->rollbackTransaction();
        }
        qCWarning(scanIngestLog).noquote() << "scan write rejected:" << error;
        notify([run, error](ScanIngestService &service) { emit service.failed(run, error); });
        delivery.close(true);
        delivery.release();
    }

    void holdForWalBrake(const ScanDelivery &delivery)
    {
        if (QFileInfo(m_databasePath.path() + QStringLiteral("-wal")).size() <= m_options.walBrakeBytes) {
            return;
        }
        for (;;) {
            const Database::WalCheckpoint wal = m_database->checkpointWalPassive();
            if (!wal.ok || wal.checkpointedFrames >= wal.logFrames
                || wal.logFrames * wal.frameBytes <= m_options.walBrakeBytes) {
                return;
            }
            if (delivery.state().closed || m_service.m_stopping) {
                return;
            }
            ++m_service.m_walBrakeHolds;
            std::this_thread::sleep_for(m_options.walBrakeRetry);
        }
    }

    template <typename Fn>
    void notify(Fn fn)
    {
        ScanIngestService *service = &m_service;
        QMetaObject::invokeMethod(service, [service, fn = std::move(fn)] { fn(*service); }, Qt::QueuedConnection);
    }

    ScanIngestService &m_service;
    StoreFile m_databasePath;
    Options m_options;
    std::unique_ptr<Database> m_database;
    QString m_error;
    bool m_session = false;
};

ScanIngestService::ScanIngestService(StoreFile databasePath, QObject *parent)
    : ScanIngestService(std::move(databasePath), Options{}, parent)
{
}

ScanIngestService::ScanIngestService(StoreFile databasePath, Options options, QObject *parent)
    : QObject(parent)
    , m_thread(new QThread)
    , m_worker(new Worker(*this, std::move(databasePath), options))
{
    m_thread->setObjectName(QStringLiteral("scan-ingest"));
    m_worker->moveToThread(m_thread);
    connect(m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    connect(m_thread, &QThread::finished, this, &ScanIngestService::stopped);
    m_thread->start();
}

ScanIngestService::~ScanIngestService()
{
    shutdown();
    m_thread->wait();
    delete m_thread;
}

void ScanIngestService::post(std::function<void(Worker &)> work)
{
    Worker *worker = m_worker;
    QMetaObject::invokeMethod(worker, [worker, work = std::move(work)] { work(*worker); }, Qt::QueuedConnection);
}

quint64 ScanIngestService::newRun()
{
    return ++m_lastRun;
}

void ScanIngestService::submitPlaceholders(quint64 run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery)
{
    post([run, tracks = std::move(tracks), delivery = std::move(delivery)](Worker &worker) {
        worker.placeholders(run, tracks, delivery);
    });
}

void ScanIngestService::submitTracks(quint64 run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery)
{
    post([run, tracks = std::move(tracks), delivery = std::move(delivery)](Worker &worker) {
        worker.tags(run, tracks, delivery);
    });
}

void ScanIngestService::submitMissing(quint64 run, QStringList paths, std::shared_ptr<ScanDelivery> delivery)
{
    post([run, paths = std::move(paths), delivery = std::move(delivery)](Worker &worker) {
        worker.availability(run, paths, true, delivery);
    });
}

void ScanIngestService::submitPresent(quint64 run, QStringList paths, std::shared_ptr<ScanDelivery> delivery)
{
    post([run, paths = std::move(paths), delivery = std::move(delivery)](Worker &worker) {
        worker.availability(run, paths, false, delivery);
    });
}

void ScanIngestService::beginSession()
{
    post([](Worker &worker) { worker.beginSession(); });
}

void ScanIngestService::endSession()
{
    post([](Worker &worker) { worker.endSession(); });
}

void ScanIngestService::stampScanRoot(quint64 run, int scanRootId, QString lastError)
{
    post([run, scanRootId, lastError = std::move(lastError)](Worker &worker) { worker.stamp(run, scanRootId, lastError); });
}

void ScanIngestService::whenCommitted(std::function<void()> done)
{
    post([done = std::move(done)](Worker &worker) mutable { worker.barrier(std::move(done)); });
}

void ScanIngestService::shutdown()
{
    if (m_stopping.exchange(true)) return;
    QThread *thread = m_thread;
    post([thread](Worker &worker) {
        worker.shutdown();
        thread->quit();
    });
}

bool ScanIngestService::isStopped() const
{
    return m_stopping && !m_thread->isRunning();
}
