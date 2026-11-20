#pragma once

#include "app/StoreFile.h"

#include "core/Track.h"

#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>

class QThread;
class ScanDelivery;
class ScanPipeline;

// Commits the library writes of scans and metadata fills on its own thread,
// over its own read-write connection to the library, so the thread that owns
// this object only receives notifications of what was committed. The
// connection is opened by the first write after a session begins and closed
// when the session ends, so an idle service holds no connection or cache.
//
// Writes run in the order they were submitted, from every producer, each in
// its own immediate transaction: a writer on another connection (the window's
// ratings, playlists and settings) waits at most one chunk or batch for the
// lock, and the service waits for that writer's statement in turn. Every
// submission carries the producer's ScanDelivery and keeps its contract: a
// closed gate skips the write, a rejected write rolls back, reports `failed`
// once and closes the gate, and the slot is released only after the commit.
// Placeholder chunks are released on the service thread; tag batches and
// missing marks after their notification has been delivered on the owner's
// thread, so a busy owner still holds at most one unapplied batch.
//
// While the WAL holds more than Options::walBrakeBytes that a reader keeps from
// being checkpointed, the release of a committed write is held and a PASSIVE
// checkpoint retried, which brakes the producer instead of growing the file.
//
// Producers should be stopped before the service is destroyed. Destruction
// finishes the running transaction, skips the writes still queued, closing and
// releasing their gates, and closes the connection on the service thread.
class ScanIngestService final : public QObject {
    Q_OBJECT

public:
    struct Options {
        qint64 walBrakeBytes = 64LL * 1024 * 1024;
        std::chrono::milliseconds walBrakeRetry{100};
    };

    explicit ScanIngestService(StoreFile databasePath, QObject *parent = nullptr);
    ScanIngestService(StoreFile databasePath, Options options, QObject *parent = nullptr);
    ~ScanIngestService() override;

    ScanIngestService(const ScanIngestService &) = delete;
    ScanIngestService &operator=(const ScanIngestService &) = delete;

    // Routes the producer's placeholder chunks, tag batches and missing-path
    // list straight to the service thread. Returns the run id its
    // notifications carry.
    quint64 attach(ScanPipeline *pipeline, std::shared_ptr<ScanDelivery> delivery);

    // The entry points attach() uses, for producers that are not pipelines.
    // Callable from any thread; each write waits for the ones submitted before.
    quint64 newRun();
    void submitPlaceholders(quint64 run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery);
    void submitTracks(quint64 run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery);
    void submitMissing(quint64 run, QStringList paths, std::shared_ptr<ScanDelivery> delivery);

    // Brackets a scan and fill run: tag batches reuse artist and album ids
    // within it, and its end closes the connection.
    void beginSession();
    void endSession();
    // Records a scan root's last scan, with its error text or empty on success.
    void stampScanRoot(int scanRootId, QString lastError);
    // Calls `done` on the owner's thread once every write submitted before this
    // call has been committed, rejected or skipped.
    void whenCommitted(std::function<void()> done);

    // Stops accepting producer work and closes the worker connection asynchronously.
    void shutdown();
    bool isStopped() const;

    // Number of held releases since construction, for diagnostics and tests.
    int walBrakeHolds() const { return m_walBrakeHolds.load(); }

signals:
    void stopped();
    void placeholdersCommitted(quint64 run, qsizetype rows);
    void tracksCommitted(quint64 run, QVector<Track> tracks);
    void missingMarked(quint64 run, QStringList paths, int marked);
    // The first write of the run the library rejected; its gate is closed.
    void failed(quint64 run, QString error);

private:
    class Worker;

    void post(std::function<void(Worker &)> work);

    QThread *m_thread = nullptr;
    Worker *m_worker = nullptr;
    std::atomic<quint64> m_lastRun = 0;
    std::atomic_bool m_stopping = false;
    std::atomic_int m_walBrakeHolds = 0;
};
