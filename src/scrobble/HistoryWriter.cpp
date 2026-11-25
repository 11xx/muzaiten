#include "scrobble/HistoryWriter.h"

#include "db/AsyncStoreWorker.h"
#include "db/SqlUtil.h"

#include <stdexcept>
#include <utility>

namespace {
class HistoryStores final {
public:
    HistoryStores(const StoreFile &file, const StoreFile &bridgedDeliveries)
        : history(file.path()), bridged(bridgedDeliveries) {}
    bool open(QString &error)
    {
        if (ready)
            return true;
        if (!history.isOpen()) {
            error = history.lastError();
            return false;
        }
        if (!bridged.isEmpty() && !history.bindBridgedDeliveries(bridged.path())) {
            error = history.lastError().isEmpty()
                ? QStringLiteral("Could not open the legacy delivery ledger")
                : history.lastError();
            return false;
        }
        ready = true;
        return true;
    }
    qint64 run(const std::function<qint64(ListenHistoryStore &)> &batch)
    {
        if (!history.beginBatch())
            throw std::runtime_error(history.lastError().toStdString());
        try {
            SqlUtil::ErrorCapture failures;
            const qint64 value = batch(history);
            if (!failures.error().isEmpty())
                throw std::runtime_error(failures.error().toStdString());
            if (value < 0)
                throw AsyncStoreRejection("History write was rejected");
            if (!history.commitBatch())
                throw std::runtime_error(history.lastError().toStdString());
            return value;
        } catch (...) {
            history.rollbackBatch();
            throw;
        }
    }
    ListenHistoryStore history;
    StoreFile bridged;
    bool ready = false;
};
}

class HistoryWriter::Impl final {
public:
    Impl(HistoryWriter *owner, StoreFile path, StoreFile bridgedDeliveries)
        : workers(owner, 1, [path = std::move(path), bridged = std::move(bridgedDeliveries)] {
            return std::make_unique<HistoryStores>(path, bridged);
        }, AsyncStoreWorker<HistoryStores>::Policy::AcceptedWrite) {}
    AsyncStoreWorker<HistoryStores> workers;
    Async::Revision revision = 0;
};

HistoryWriter::HistoryWriter(StoreFile path, QObject *parent)
    : HistoryWriter(std::move(path), {}, parent) {}
HistoryWriter::HistoryWriter(StoreFile path, StoreFile bridgedDeliveries, QObject *parent)
    : QObject(parent), m_impl(std::make_unique<Impl>(this, std::move(path), std::move(bridgedDeliveries))) {}
HistoryWriter::~HistoryWriter() = default;

Async::RequestId HistoryWriter::write(std::function<qint64(ListenHistoryStore &)> batch, Completion done)
{
    const Async::Revision revision = ++m_impl->revision;
    auto value = std::make_shared<qint64>(0);
    return m_impl->workers.submit(this, 0,
        [batch = std::move(batch), value](HistoryStores &stores) { *value = stores.run(batch); },
        [this, value, revision, done = std::move(done)](Async::RequestId id, Async::Revision,
                                                       Async::Status status, Async::Error error) mutable {
            if (status == Async::Status::Ok)
                emit committed(id, revision);
            else if (status == Async::Status::Failed)
                emit writeFailed(id, error.message);
            if (!done)
                return;
            Async::Result<qint64> result;
            result.request = id;
            result.revision = revision;
            result.status = status;
            result.error = std::move(error);
            if (status == Async::Status::Ok)
                result.value = *value;
            done(std::move(result));
        });
}

Async::RequestId HistoryWriter::recordListen(Track track, qint64 at, QStringList destinations, Completion done)
{
    return write([track = std::move(track), at, destinations = std::move(destinations)](ListenHistoryStore &store) {
        const QString title = track.title.trimmed().isEmpty() ? track.filename : track.title.trimmed();
        if (at <= 0 || title.isEmpty()) return qint64(-1);
        const qint64 id = store.recordListen(track, at, destinations);
        // A valid duplicate is an accepted no-op; scoped query failures still
        // fail the outer batch before its durable completion.
        return id < 0 ? qint64(0) : id;
    }, std::move(done));
}
Async::RequestId HistoryWriter::recordPlayEvent(ListenHistoryStore::PlayEvent event, Completion done)
{
    return write([event = std::move(event)](ListenHistoryStore &store) { return store.recordPlayEvent(event); }, std::move(done));
}
Async::RequestId HistoryWriter::recordRatingEvent(ListenHistoryStore::RatingEvent event, Completion done)
{
    return write([event = std::move(event)](ListenHistoryStore &store) { return store.recordRatingEvent(event) ? qint64(1) : qint64(-1); }, std::move(done));
}
Async::RequestId HistoryWriter::recordQueueRemoval(ListenHistoryStore::QueueRemovalEvent event, Completion done)
{
    return write([event = std::move(event)](ListenHistoryStore &store) { return store.recordQueueRemoval(event) ? qint64(1) : qint64(-1); }, std::move(done));
}
Async::RequestId HistoryWriter::recordRadioPick(ListenHistoryStore::RadioPickEvent event, Completion done)
{
    return write([event = std::move(event)](ListenHistoryStore &store) { return store.recordRadioPick(event) ? qint64(1) : qint64(-1); }, std::move(done));
}
void HistoryWriter::flush(QObject *context, std::function<void(bool)> done) { m_impl->workers.flush(context, std::move(done)); }
void HistoryWriter::stop() { m_impl->workers.stop([this] { emit stopped(); }); }
