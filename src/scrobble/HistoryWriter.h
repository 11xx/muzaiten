#pragma once

#include "app/StoreFile.h"

#include "core/AsyncResult.h"
#include "native/EventLoop.h"
#include "native/Signal.h"
#include "scrobble/ListenHistoryStore.h"

#include <functional>
#include <memory>

// Serializes local history edits on one worker-owned connection. Each queued
// batch commits before success is published, and a flush is an async barrier.
// Rejected input leaves the barrier's storage-health result unchanged.
class HistoryWriter final {
public:
    using Completion = std::function<void(Async::Result<qint64>)>;
    explicit HistoryWriter(StoreFile path, muzaiten::native::EventLoop *ownerLoop = nullptr);
    HistoryWriter(StoreFile path, StoreFile bridgedDeliveries, muzaiten::native::EventLoop *ownerLoop = nullptr);
    ~HistoryWriter();

    HistoryWriter(const HistoryWriter &) = delete;
    HistoryWriter &operator=(const HistoryWriter &) = delete;

    // A duplicate completed listen succeeds with value 0 and adds no obligation.
    Async::RequestId recordListen(Track track, qint64 listenedAtSecs, QStringList destinations,
                                  Completion done = {});
    Async::RequestId recordPlayEvent(ListenHistoryStore::PlayEvent event, Completion done = {});
    Async::RequestId recordRatingEvent(ListenHistoryStore::RatingEvent event, Completion done = {});
    Async::RequestId recordQueueRemoval(ListenHistoryStore::QueueRemovalEvent event, Completion done = {});
    Async::RequestId recordRadioPick(ListenHistoryStore::RadioPickEvent event, Completion done = {});
    Async::RequestId write(std::function<qint64(ListenHistoryStore &)> batch, Completion done = {});
    void flush(muzaiten::native::AliveToken requester, std::function<void(bool)> done);
    void flush(std::function<void(bool)> done);
    void stop();

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    muzaiten::native::Signal<quint64, quint64> committed;
    muzaiten::native::Signal<quint64, QString> writeFailed;
    muzaiten::native::Signal<> stopped;

private:
    class Impl;
    muzaiten::native::AliveGuard m_alive;
    std::unique_ptr<Impl> m_impl;
};
