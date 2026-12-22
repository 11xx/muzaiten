#pragma once

#include "app/StoreFile.h"
#include "core/Track.h"
#include "native/EventLoop.h"
#include "native/Signal.h"

#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <thread>

class ScanDelivery;

// Commits library and playlist availability writes on its own thread. The
// owner's thread receives commit and failure receipts. Connections open on
// demand and close at the session's end.
class ScanIngestService final {
public:
    struct Options {
        qint64 walBrakeBytes = 64LL * 1024 * 1024;
        std::chrono::milliseconds walBrakeRetry{100};
        StoreFile playlists = {};
    };

    explicit ScanIngestService(StoreFile databasePath);
    ScanIngestService(StoreFile databasePath, Options options);
    ~ScanIngestService();

    ScanIngestService(const ScanIngestService &) = delete;
    ScanIngestService &operator=(const ScanIngestService &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    // Callable from any thread; each write waits for the ones submitted before.
    quint64 newRun();
    void submitPlaceholders(quint64 run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery);
    void submitTracks(quint64 run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery);
    void submitMissing(quint64 run, QStringList paths, std::shared_ptr<ScanDelivery> delivery);
    void submitPresent(quint64 run, QStringList paths, std::shared_ptr<ScanDelivery> delivery);
    void reconcileAvailability(quint64 run, QString root, std::shared_ptr<ScanDelivery> delivery);

    void beginSession();
    void endSession();
    void stampScanRoot(quint64 run, int scanRootId, QString lastError);
    void whenCommitted(std::function<void()> done);

    // Stops accepting producer work and closes the worker connection asynchronously.
    void shutdown();
    bool isStopped() const;

    // Number of held releases since construction, for diagnostics and tests.
    int walBrakeHolds() const { return m_walBrakeHolds.load(); }

    muzaiten::native::Signal<> stopped;
    muzaiten::native::Signal<quint64, qsizetype> placeholdersCommitted;
    muzaiten::native::Signal<quint64, QVector<Track>> tracksCommitted;
    muzaiten::native::Signal<quint64, QStringList> missingMarked;
    muzaiten::native::Signal<quint64, QStringList> presentMarked;
    muzaiten::native::Signal<> playlistsChanged;
    muzaiten::native::Signal<quint64, QString> failed;

private:
    class Worker;

    void post(std::function<void(Worker &)> work);

    muzaiten::native::EventLoop *m_ownerLoop = nullptr;
    muzaiten::native::EventLoop m_workerLoop;
    std::unique_ptr<Worker> m_worker;
    std::jthread m_thread;
    std::atomic<quint64> m_lastRun = 0;
    std::atomic_bool m_stopping = false;
    std::atomic_bool m_stopped = false;
    std::atomic_int m_walBrakeHolds = 0;
    muzaiten::native::AliveGuard m_alive;
};
