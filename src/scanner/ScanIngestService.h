#pragma once

#include "app/StoreFile.h"
#include "core/Track.h"
#include "native/EventLoop.h"
#include "native/Signal.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

class ScanDelivery;

// Commits library and playlist availability writes on its own thread. The
// owner's thread receives commit and failure receipts. Connections open on
// demand and close at the session's end.
class ScanIngestService final {
public:
    struct Options {
        std::int64_t walBrakeBytes = 64LL * 1024 * 1024;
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
    std::uint64_t newRun();
    void submitPlaceholders(std::uint64_t run, std::vector<Track> tracks, std::shared_ptr<ScanDelivery> delivery);
    void submitTracks(std::uint64_t run, std::vector<Track> tracks, std::shared_ptr<ScanDelivery> delivery);
    void submitMissing(std::uint64_t run, std::vector<std::string> paths, std::shared_ptr<ScanDelivery> delivery);
    void submitPresent(std::uint64_t run, std::vector<std::string> paths, std::shared_ptr<ScanDelivery> delivery);
    void reconcileAvailability(std::uint64_t run, std::string root, std::shared_ptr<ScanDelivery> delivery);

    void beginSession();
    void endSession();
    void stampScanRoot(std::uint64_t run, int scanRootId, std::string lastError);
    void whenCommitted(std::function<void()> done);

    // Stops accepting producer work and closes the worker connection asynchronously.
    void shutdown();
    bool isStopped() const;

    // Number of held releases since construction, for diagnostics and tests.
    int walBrakeHolds() const { return m_walBrakeHolds.load(); }

    muzaiten::native::Signal<> stopped;
    muzaiten::native::Signal<std::uint64_t, std::size_t> placeholdersCommitted;
    muzaiten::native::Signal<std::uint64_t, std::vector<Track>> tracksCommitted;
    muzaiten::native::Signal<std::uint64_t, std::vector<std::string>> missingMarked;
    muzaiten::native::Signal<std::uint64_t, std::vector<std::string>> presentMarked;
    muzaiten::native::Signal<> playlistsChanged;
    muzaiten::native::Signal<std::uint64_t, std::string> failed;

private:
    class Worker;

    void post(std::function<void(Worker &)> work);

    muzaiten::native::EventLoop *m_ownerLoop = nullptr;
    muzaiten::native::EventLoop m_workerLoop;
    std::unique_ptr<Worker> m_worker;
    std::jthread m_thread;
    std::atomic<std::uint64_t> m_lastRun = 0;
    std::atomic_bool m_stopping = false;
    std::atomic_bool m_stopped = false;
    std::atomic_int m_walBrakeHolds = 0;
    muzaiten::native::AliveGuard m_alive;
};
