#include "scrobble/HistoryWriter.h"

#include "native/EventLoop.h"
#include "native/SqliteDb.h"
#include "native/Utf8.h"

#include <exception>
#include <mutex>
#include <pthread.h>
#include <stdexcept>
#include <thread>
#include <utility>

namespace {

class HistoryRejection final : public std::runtime_error {
public:
    explicit HistoryRejection(const char *message)
        : std::runtime_error(message)
        , m_error(Async::classifyStorageMessage(message))
    {
    }
    const Async::Error &error() const { return m_error; }

private:
    Async::Error m_error;
};

class HistoryStores final {
public:
    HistoryStores(const StoreFile &file, const StoreFile &bridgedDeliveries)
        : history(file.path()), bridged(bridgedDeliveries) {}
    bool open(std::string &error)
    {
        if (ready)
            return true;
        if (!history.isOpen()) {
            error = history.lastError();
            return false;
        }
        if (!bridged.isEmpty())
            history.setBridgedDeliveriesPath(bridged.path());
        ready = true;
        return true;
    }
    std::int64_t run(const std::function<std::int64_t(ListenHistoryStore &)> &batch)
    {
        if (!history.beginBatch())
            throw std::runtime_error(history.lastError());
        try {
            muzaiten::native::SqliteErrorCapture failures;
            const std::int64_t value = batch(history);
            if (!failures.error().empty())
                throw std::runtime_error(failures.error());
            if (value < 0)
                throw HistoryRejection("History write was rejected");
            if (!history.commitBatch())
                throw std::runtime_error(history.lastError());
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

} // namespace

class HistoryWriter::Impl final {
public:
    Impl(HistoryWriter *ownerPtr, muzaiten::native::AliveToken aliveToken,
         StoreFile path, StoreFile bridgedDeliveries, muzaiten::native::EventLoop *loop)
        : owner(ownerPtr)
        , ownerAlive(std::move(aliveToken))
        , ownerLoop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent())
        , filePath(std::move(path))
        , bridgedPath(std::move(bridgedDeliveries))
    {
        workerThread = std::jthread([this]() {
            ::pthread_setname_np(::pthread_self(), "mzt-history");
            workerLoop.run();
            stores.reset();
            {
                std::scoped_lock lock(mutex);
                stoppedFlag = true;
            }
            if (ownerAlive.alive()) {
                muzaiten::native::postGuarded(*ownerLoop, ownerAlive, [ownerPtr = owner]() {
                    ownerPtr->stopped();
                });
            }
        });
    }

    ~Impl()
    {
        requestStop();
        if (workerThread.joinable() && std::this_thread::get_id() != workerThread.get_id()) {
            workerThread.join();
        }
        stores.reset();
    }

    void requestStop()
    {
        bool shouldPost = false;
        {
            std::scoped_lock lock(mutex);
            if (!stopping && !stoppedFlag) {
                stopping = true;
                shouldPost = true;
            }
        }
        if (shouldPost) {
            workerLoop.post([this]() {
                stores.reset();
                workerLoop.quit();
            });
        }
    }

    HistoryWriter *owner = nullptr;
    muzaiten::native::AliveToken ownerAlive;
    muzaiten::native::EventLoop *ownerLoop = nullptr;
    StoreFile filePath;
    StoreFile bridgedPath;

    muzaiten::native::EventLoop workerLoop;
    std::unique_ptr<HistoryStores> stores;
    bool laneFailed = false;

    std::mutex mutex;
    bool stopping = false;
    bool stoppedFlag = false;
    Async::RequestId lastRequest = 0;
    Async::Revision revision = 0;
    std::jthread workerThread;
};

HistoryWriter::HistoryWriter(StoreFile path, muzaiten::native::EventLoop *ownerLoop)
    : HistoryWriter(std::move(path), {}, ownerLoop) {}

HistoryWriter::HistoryWriter(StoreFile path, StoreFile bridgedDeliveries, muzaiten::native::EventLoop *ownerLoop)
    : m_impl(std::make_unique<Impl>(this, m_alive.token(), std::move(path), std::move(bridgedDeliveries), ownerLoop)) {}

HistoryWriter::~HistoryWriter()
{
    m_alive.invalidate();
    m_impl.reset();
}

Async::RequestId HistoryWriter::write(std::function<std::int64_t(ListenHistoryStore &)> batch, Completion done)
{
    const Async::RequestId id = ++m_impl->lastRequest;
    const Async::Revision revision = ++m_impl->revision;
    auto *ownerLoop = m_impl->ownerLoop;
    const auto ownerAlive = m_alive.token();

    auto deliver = [this, ownerLoop, ownerAlive, id, revision, done = std::move(done)](
                       Async::Status status, Async::Error error, std::int64_t value) mutable {
        muzaiten::native::postGuarded(*ownerLoop, ownerAlive,
                                      [this, id, revision, status, error = std::move(error), value,
                                       done = std::move(done)]() mutable {
            if (status == Async::Status::Ok)
                committed(id, revision);
            else if (status == Async::Status::Failed)
                writeFailed(id, error.message);
            if (!done)
                return;
            Async::Result<std::int64_t> result;
            result.request = id;
            result.revision = revision;
            result.status = status;
            result.error = std::move(error);
            if (status == Async::Status::Ok)
                result.value = value;
            done(std::move(result));
        });
    };

    bool isStopping = false;
    {
        std::scoped_lock lock(m_impl->mutex);
        isStopping = m_impl->stopping || m_impl->stoppedFlag;
    }
    if (isStopping) {
        deliver(Async::Status::Failed,
                {"store_stopped", "Storage worker is stopped", Async::ErrorKind::Cancelled},
                0);
        return id;
    }

    auto *impl = m_impl.get();
    m_impl->workerLoop.post([impl, batch = std::move(batch), deliver = std::move(deliver)]() mutable {
        try {
            if (!impl->stores) {
                impl->stores = std::make_unique<HistoryStores>(impl->filePath, impl->bridgedPath);
            }
            std::string error;
            if (!impl->stores->open(error)) {
                impl->stores.reset();
                impl->laneFailed = true;
                deliver(Async::Status::Failed,
                        Async::classifyStorageMessage(
                            error.empty() ? std::string("Storage could not be opened") : error,
                            "open_store"),
                        0);
                return;
            }
            const std::int64_t value = impl->stores->run(batch);
            impl->laneFailed = false;
            deliver(Async::Status::Ok, {}, value);
        } catch (const HistoryRejection &rejection) {
            const Async::Error &err = rejection.error();
            const Async::Status status = err.kind == Async::ErrorKind::Cancelled
                ? Async::Status::Canceled : Async::Status::Failed;
            deliver(status, err, 0);
        } catch (const std::exception &error) {
            impl->stores.reset();
            impl->laneFailed = true;
            deliver(Async::Status::Failed,
                    Async::classifyStorageMessage(error.what()),
                    0);
        } catch (...) {
            impl->stores.reset();
            impl->laneFailed = true;
            deliver(Async::Status::Failed,
                    {"io_fault", "Storage operation failed", Async::ErrorKind::IoFault},
                    0);
        }
    });
    return id;
}

Async::RequestId HistoryWriter::recordListen(Track track, std::int64_t at, std::vector<std::string> destinations,
                                             Completion done)
{
    return write([track = std::move(track), at, destinations = std::move(destinations)](ListenHistoryStore &store) {
        const auto display = track.persistedDisplayFields(Track::Destination::Private);
        const std::string trimmedTitle = muzaiten::native::trimUnicode(display.title);
        const std::string title = trimmedTitle.empty() ? track.filename : trimmedTitle;
        if (at <= 0 || title.empty()) return std::int64_t(-1);
        const std::int64_t id = store.recordListen(track, at, destinations);
        // A valid duplicate is an accepted no-op; scoped query failures still
        // fail the outer batch before its durable completion.
        return id < 0 ? std::int64_t(0) : id;
    }, std::move(done));
}

Async::RequestId HistoryWriter::recordPlayEvent(ListenHistoryStore::PlayEvent event, Completion done)
{
    return write([event = std::move(event)](ListenHistoryStore &store) { return store.recordPlayEvent(event); }, std::move(done));
}

Async::RequestId HistoryWriter::recordRatingEvent(ListenHistoryStore::RatingEvent event, Completion done)
{
    return write([event = std::move(event)](ListenHistoryStore &store) { return store.recordRatingEvent(event) ? std::int64_t(1) : std::int64_t(-1); }, std::move(done));
}

Async::RequestId HistoryWriter::recordQueueRemoval(ListenHistoryStore::QueueRemovalEvent event, Completion done)
{
    return write([event = std::move(event)](ListenHistoryStore &store) { return store.recordQueueRemoval(event) ? std::int64_t(1) : std::int64_t(-1); }, std::move(done));
}

Async::RequestId HistoryWriter::recordRadioPick(ListenHistoryStore::RadioPickEvent event, Completion done)
{
    return write([event = std::move(event)](ListenHistoryStore &store) { return store.recordRadioPick(event) ? std::int64_t(1) : std::int64_t(-1); }, std::move(done));
}

void HistoryWriter::flush(std::function<void(bool)> done)
{
    flush(m_alive.token(), std::move(done));
}

void HistoryWriter::flush(muzaiten::native::AliveToken requester, std::function<void(bool)> done)
{
    if (!done) return;
    auto *ownerLoop = m_impl->ownerLoop;
    const auto guard = requester.alive() ? std::move(requester) : m_alive.token();
    bool isStopping = false;
    {
        std::scoped_lock lock(m_impl->mutex);
        isStopping = m_impl->stopping || m_impl->stoppedFlag;
    }
    if (isStopping) {
        muzaiten::native::postGuarded(*ownerLoop, guard, [done = std::move(done)]() mutable {
            done(false);
        });
        return;
    }
    auto *impl = m_impl.get();
    m_impl->workerLoop.post([impl, ownerLoop, guard, done = std::move(done)]() mutable {
        const bool ok = !impl->laneFailed;
        muzaiten::native::postGuarded(*ownerLoop, guard, [ok, done = std::move(done)]() mutable {
            done(ok);
        });
    });
}

void HistoryWriter::stop()
{
    bool alreadyStopped = false;
    {
        std::scoped_lock lock(m_impl->mutex);
        alreadyStopped = m_impl->stoppedFlag;
    }
    if (alreadyStopped) {
        muzaiten::native::postGuarded(*m_impl->ownerLoop, m_alive.token(), [this]() {
            stopped();
        });
        return;
    }
    m_impl->requestStop();
}
