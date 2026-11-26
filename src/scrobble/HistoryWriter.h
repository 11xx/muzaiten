#pragma once

#include "app/StoreFile.h"

#include "core/AsyncResult.h"
#include "scrobble/ListenHistoryStore.h"

#include <QObject>
#include <functional>
#include <memory>

// Serializes local history edits on one worker-owned connection. Each queued
// batch commits before success is published, and a flush is an async barrier.
// Rejected input leaves the barrier's storage-health result unchanged.
class HistoryWriter final : public QObject {
    Q_OBJECT
public:
    using Completion = std::function<void(Async::Result<qint64>)>;
    explicit HistoryWriter(StoreFile path, QObject *parent = nullptr);
    HistoryWriter(StoreFile path, StoreFile bridgedDeliveries, QObject *parent = nullptr);
    ~HistoryWriter() override;
    // A duplicate completed listen succeeds with value 0 and adds no obligation.
    Async::RequestId recordListen(Track track, qint64 listenedAtSecs, QStringList destinations,
                                  Completion done = {});
    Async::RequestId recordPlayEvent(ListenHistoryStore::PlayEvent event, Completion done = {});
    Async::RequestId recordRatingEvent(ListenHistoryStore::RatingEvent event, Completion done = {});
    Async::RequestId recordQueueRemoval(ListenHistoryStore::QueueRemovalEvent event, Completion done = {});
    Async::RequestId recordRadioPick(ListenHistoryStore::RadioPickEvent event, Completion done = {});
    Async::RequestId write(std::function<qint64(ListenHistoryStore &)> batch, Completion done = {});
    void flush(QObject *context, std::function<void(bool)> done);
    void stop();

signals:
    void committed(quint64 request, quint64 revision);
    void writeFailed(quint64 request, QString error);
    void stopped();

private:
    class Impl;
    std::unique_ptr<Impl> m_impl;
};
