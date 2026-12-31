#pragma once

#include "app/StoreFile.h"

#include "core/AsyncResult.h"
#include "native/EventLoop.h"
#include "native/Signal.h"
#include "scrobble/ListenHistoryStore.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// Serializes local history edits on one worker-owned connection. Each queued
// batch commits before success is published, and a flush is an async barrier.
// Rejected input leaves the barrier's storage-health result unchanged.
class HistoryWriter final {
public:
    using Completion = std::function<void(Async::Result<std::int64_t>)>;
    explicit HistoryWriter(StoreFile path, muzaiten::native::EventLoop *ownerLoop = nullptr);
    HistoryWriter(StoreFile path, StoreFile bridgedDeliveries, muzaiten::native::EventLoop *ownerLoop = nullptr);
    ~HistoryWriter();

    HistoryWriter(const HistoryWriter &) = delete;
    HistoryWriter &operator=(const HistoryWriter &) = delete;

    // A duplicate completed listen succeeds with value 0 and adds no obligation.
    // A listen that the store cannot take is kept in memory and tried again with
    // growing pauses, before later writes, at a flush and at the stop. writeFailed
    // reports it once, and `done` runs when it is saved or given up at the stop.
    Async::RequestId recordListen(Track track, std::int64_t listenedAtSecs, std::vector<std::string> destinations,
                                  Completion done = {});
    Async::RequestId recordPlayEvent(ListenHistoryStore::PlayEvent event, Completion done = {});
    Async::RequestId recordRatingEvent(ListenHistoryStore::RatingEvent event, Completion done = {});
    Async::RequestId recordQueueRemoval(ListenHistoryStore::QueueRemovalEvent event, Completion done = {});
    Async::RequestId recordRadioPick(ListenHistoryStore::RadioPickEvent event, Completion done = {});
    Async::RequestId write(std::function<std::int64_t(ListenHistoryStore &)> batch, Completion done = {});
    // Removes everything owed to a destination, also by listens that still wait.
    Async::RequestId forgetDestination(std::string destination, Completion done = {});
    // Runs `clear` between two writes of the worker. When it returns true, the
    // listens recorded so far, saved or waiting, owe nothing to `destinations`.
    bool clearOwed(const std::vector<std::string> &destinations, const std::function<bool()> &clear);
    void flush(muzaiten::native::AliveToken requester, std::function<void(bool)> done);
    void flush(std::function<void(bool)> done);
    void stop();

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    muzaiten::native::Signal<std::uint64_t, std::uint64_t> committed;
    muzaiten::native::Signal<std::uint64_t, std::string> writeFailed;
    muzaiten::native::Signal<> stopped;

private:
    class Impl;
    Async::RequestId enqueue(std::function<std::int64_t(ListenHistoryStore &)> batch, Completion done, bool keep,
                             std::string forgotten = {});
    muzaiten::native::AliveGuard m_alive;
    std::unique_ptr<Impl> m_impl;
};
