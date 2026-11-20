#pragma once

#include "domain/DomainCommands.h"

#include <QObject>
#include <atomic>

namespace muzaiten::domain {

enum class DomainOpen { ExistingPair, InitializePair };

class DomainRequest {
public:
    // A cancellation observed before commit rolls back. Cancellation after
    // commit does not undo a durable result.
    void cancel() const { cancelled->store(true); }

private:
    friend class DomainCoordinator;
    explicit DomainRequest(std::shared_ptr<std::atomic_bool> flag) : cancelled(std::move(flag)) {}
    std::shared_ptr<std::atomic_bool> cancelled;
};

// Frontend-thread client for one private generation. Runtime and offline
// callers use the same lease and commands. Open, writes and connection
// teardown run on the two owner lanes.
class DomainCoordinator final : public QObject {
public:
    using Ready = std::function<void(CoreResult<void>)>;
    using CoreReply = std::function<void(CoreResult<CoreCommandOutcome>)>;
    using ListenReply = std::function<void(CoreResult<NativeListenOutcome>)>;

    DomainCoordinator(HistoryPath path, DomainOpen mode, Ready ready);
    ~DomainCoordinator() override;

    // Admission failures are synchronous. An admitted command gets exactly
    // one outcome if its requester and coordinator are still alive.
    CoreResult<DomainRequest> submit(QObject *requester, CoreCommand command, CoreReply reply);
    CoreResult<DomainRequest> submit(QObject *requester, ListenCommand command, ListenReply reply);

    // Fences admitted work on each lane, independently. Close first stops
    // admission, then drains work and releases the generation lease.
    void flush(QObject *requester, std::function<void(bool)> done);
    void close(std::function<void()> done = {});

private:
    enum class Phase { Starting, Ready, Closing, Closed };

    template<class Outcome, class Worker, class Work>
    DomainRequest dispatch(Worker &worker, QObject *requester, Work work,
        std::function<void(CoreResult<Outcome>)> reply, unsigned &pending, std::size_t scanBytes = 0);
    void start(HistoryPath path, DomainOpen mode);
    void stop(CoreError reason);
    void laneStopped();
    void assertFrontend() const;

    struct Lanes;
    std::unique_ptr<Lanes> lanes;
    Ready opened;
    Phase phase = Phase::Starting;
    unsigned stoppingLanes = 0;
    unsigned pendingCore = 0, pendingHistory = 0, pendingScans = 0;
    std::size_t pendingScanBytes = 0;
    std::vector<std::function<void()>> closeCallbacks;
    CoreError openingError{CoreErrorCode::Cancelled, "Generation owner closed during startup"};
};

}
