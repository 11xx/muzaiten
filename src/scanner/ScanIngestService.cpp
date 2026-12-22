#include "scanner/ScanIngestService.h"

#include "core/QtEventLoopBridge.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "native/Crypto.h"
#include "native/Log.h"
#include "scanner/ScanDelivery.h"

#include <filesystem>
#include <pthread.h>
#include <string>
#include <thread>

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
class ScanIngestService::Worker final {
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
        if (tracks.isEmpty()) {
            delivery->release();
            return;
        }
        if (!beginAdmittedTransaction(run, *delivery)) {
            return;
        }
        if (!m_database->insertEnumeratedPlaceholdersInTransaction(tracks)) {
            if (abortIfClosed(*delivery)) {
                return;
            }
            fail(run, *delivery, true);
            return;
        }
        if (abortIfClosed(*delivery)) {
            return;
        }
        if (!m_database->commitTransaction()) {
            fail(run, *delivery, true);
            return;
        }
        holdForWalBrake(*delivery);
        const qsizetype rows = tracks.size();
        notify([run, rows](ScanIngestService &service) { service.placeholdersCommitted(run, rows); });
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
        if (!beginAdmittedTransaction(run, *delivery)) {
            return;
        }
        for (const Track &track : tracks) {
            if (abortIfClosed(*delivery)) {
                return;
            }
            if (!m_database->upsertTrack(track)) {
                if (abortIfClosed(*delivery)) {
                    return;
                }
                fail(run, *delivery, true);
                return;
            }
        }
        if (abortIfClosed(*delivery)) {
            return;
        }
        if (!m_database->commitTransaction()) {
            fail(run, *delivery, true);
            return;
        }
        holdForWalBrake(*delivery);
        notify([run, tracks, ack = std::make_shared<Acknowledgement>(delivery)](ScanIngestService &service) {
            service.tracksCommitted(run, tracks);
            ack->release();
        });
    }

    void availability(quint64 run, const QStringList &paths, bool missing, const std::shared_ptr<ScanDelivery> &delivery)
    {
        if (!admit(*delivery)) {
            return;
        }
        if (!beginAdmittedTransaction(run, *delivery)) {
            return;
        }
        auto changed = m_database->setTracksMissing(paths, missing);
        if (!changed) {
            if (abortIfClosed(*delivery)) {
                return;
            }
            fail(run, *delivery, true);
            return;
        }
        if (abortIfClosed(*delivery)) {
            return;
        }
        if (!m_database->commitTransaction()) {
            fail(run, *delivery, true);
            return;
        }
        holdForWalBrake(*delivery);
        int playlistChanges = 0;
        QString playlistError;
        if (!m_options.playlists.isEmpty() && !changed->isEmpty()) {
            playlistChanges = openPlaylists() ? m_playlists->reconcileScanPresence(*changed, missing) : -1;
            if (playlistChanges < 0) {
                playlistError = m_playlists->lastError();
                delivery->close(true);
            }
        }
        notify([run, paths = std::move(*changed), missing, playlistChanges, playlistError,
                ack = std::make_shared<Acknowledgement>(delivery)](ScanIngestService &service) {
            if (playlistChanges > 0) service.playlistsChanged();
            if (missing) service.missingMarked(run, paths);
            else service.presentMarked(run, paths);
            if (playlistChanges < 0) service.failed(run, playlistError);
            ack->release();
        });
    }

    void reconcileAvailability(quint64 run, QString root, ScanDelivery &delivery)
    {
        if (m_service.m_stopping || delivery.state().closed || m_options.playlists.isEmpty()) return;

        if (!root.endsWith(QLatin1Char('/'))) root += QLatin1Char('/');
        QString end = root;
        // In binary path order all descendants fall between these bounds.
        end.back() = QLatin1Char('0');
        bool changed = false;
        const bool ok = openPlaylists() && reconcile(root, end, true, delivery, changed)
            && reconcile(root, end, false, delivery, changed);
        if (ok && !changed) return;
        if (!ok) delivery.close(true);
        notify([run, changed, ok, error = ok ? QString{} : m_playlists->lastError()](ScanIngestService &service) {
            if (changed) service.playlistsChanged();
            if (!ok) service.failed(run, error);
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
        m_playlists.reset();
        m_error.clear();
    }

    void stamp(quint64 run, int scanRootId, const QString &lastError)
    {
        if (m_service.m_stopping) {
            return;
        }
        if (!open() || !m_database->setScanRootLastScanned(scanRootId, lastError)) {
            const QString error = m_database ? m_database->lastError() : m_error;
            notify([run, error](ScanIngestService &service) { service.failed(run, error); });
        }
    }

    void barrier(std::function<void()> done)
    {
        notify([done = std::move(done)](ScanIngestService &) { done(); });
    }

    void shutdown()
    {
        m_database.reset();
        m_playlists.reset();
    }

private:
    bool openPlaylists()
    {
        if (!m_playlists) {
            m_playlists = std::make_unique<PlaylistDatabase>(
                QStringLiteral("scan-playlists-%1").arg(QString::fromStdString(muzaiten::native::randomUuidV4())));
            m_playlistsOpen = m_playlists->openForScan(m_options.playlists.path(), m_databasePath.path());
        }
        return m_playlistsOpen;
    }

    bool reconcile(QString after, const QString &end, bool missing, const ScanDelivery &delivery, bool &changed)
    {
        constexpr int batchSize = 256;
        while (!m_service.m_stopping && !delivery.state().closed) {
            const auto paths = m_playlists->scanPresenceMismatches(after, end, missing, batchSize);
            if (!paths) return false;
            if (paths->isEmpty() || delivery.state().closed) return true;
            const int rows = m_playlists->reconcileScanPresence(*paths, missing);
            if (rows < 0) return false;
            changed |= rows > 0;
            if (paths->size() < batchSize) return true;
            after = paths->last();
        }
        return true;
    }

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

    // Revalidates the delivery gate after acquiring the SQLite write lock so a
    // run canceled while blocked on another writer never mutates rows.
    bool beginAdmittedTransaction(quint64 run, ScanDelivery &delivery)
    {
        if (!open() || !m_database->beginImmediateTransaction()) {
            if (delivery.state().closed) {
                delivery.release();
                return false;
            }
            fail(run, delivery, false);
            return false;
        }
        if (abortIfClosed(delivery)) {
            return false;
        }
        return true;
    }

    bool abortIfClosed(ScanDelivery &delivery)
    {
        if (!delivery.state().closed) {
            return false;
        }
        m_database->rollbackTransaction();
        delivery.release();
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
            QStringLiteral("scan-ingest-%1").arg(QString::fromStdString(muzaiten::native::randomUuidV4())));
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
        muzaiten::native::logWarn("muzaiten.scan.ingest", "scan write rejected: " + error.toStdString());
        notify([run, error](ScanIngestService &service) { service.failed(run, error); });
        delivery.close(true);
        delivery.release();
    }

    void holdForWalBrake(const ScanDelivery &delivery)
    {
        const QByteArray walBytes = (m_databasePath.path() + QStringLiteral("-wal")).toUtf8();
        const std::filesystem::path walPath(
            std::string(walBytes.constData(), static_cast<std::size_t>(walBytes.size())));
        std::error_code ec;
        const auto sz = std::filesystem::file_size(walPath, ec);
        if ((ec ? 0 : static_cast<qint64>(sz)) <= m_options.walBrakeBytes) {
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
        muzaiten::native::postGuarded(*m_service.m_ownerLoop, m_service.m_alive.token(),
                                      [service, fn = std::move(fn)]() mutable { fn(*service); });
    }

    ScanIngestService &m_service;
    StoreFile m_databasePath;
    Options m_options;
    std::unique_ptr<Database> m_database;
    std::unique_ptr<PlaylistDatabase> m_playlists;
    bool m_playlistsOpen = false;
    QString m_error;
    bool m_session = false;
};

ScanIngestService::ScanIngestService(StoreFile databasePath)
    : ScanIngestService(std::move(databasePath), Options{})
{
}

ScanIngestService::ScanIngestService(StoreFile databasePath, Options options)
    : m_ownerLoop(&muzaiten::core::currentOrQtBridgedEventLoop())
    , m_worker(std::make_unique<Worker>(*this, std::move(databasePath), options))
{
    m_thread = std::jthread([this]() {
        ::pthread_setname_np(::pthread_self(), "scan-ingest");
        m_workerLoop.run();
        m_worker->shutdown();
        m_stopped.store(true, std::memory_order_release);
        muzaiten::native::postGuarded(*m_ownerLoop, m_alive.token(), [this]() { stopped(); });
    });
}

ScanIngestService::~ScanIngestService()
{
    m_alive.invalidate();
    shutdown();
    if (m_thread.joinable() && std::this_thread::get_id() != m_thread.get_id()) {
        m_thread.join();
    }
    m_worker.reset();
}

void ScanIngestService::post(std::function<void(Worker &)> work)
{
    Worker *worker = m_worker.get();
    m_workerLoop.post([worker, work = std::move(work)]() { work(*worker); });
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

void ScanIngestService::reconcileAvailability(quint64 run, QString root, std::shared_ptr<ScanDelivery> delivery)
{
    post([run, root = std::move(root), delivery = std::move(delivery)](Worker &worker) {
        worker.reconcileAvailability(run, root, *delivery);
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
    post([this](Worker &worker) {
        worker.shutdown();
        m_workerLoop.quit();
    });
}

bool ScanIngestService::isStopped() const
{
    return m_stopped.load(std::memory_order_acquire);
}
