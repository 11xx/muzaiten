#include "scrobble/HistoryWriter.h"

#include "native/EventLoop.h"
#include "native/SqliteDb.h"
#include "native/Utf8.h"

#include <algorithm>
#include <deque>
#include <exception>
#include <mutex>
#include <pthread.h>
#include <stdexcept>
#include <thread>
#include <unordered_map>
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

using Batch = std::function<std::int64_t(ListenHistoryStore &)>;
using Deliver = std::function<void(Async::Status, Async::Error, std::int64_t)>;

constexpr int firstRetryMs = 1000;
constexpr int lastRetryMs = 60'000;

struct Attempt {
    Async::Status status = Async::Status::Ok;
    Async::Error error;
    std::int64_t value = 0;
    // The store did not take a good write, so the same write can succeed later.
    bool storageFailed = false;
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
        retryTimer.setLoop(&workerLoop);
        retryTimer.setSingleShot(true);
        retryTimer.onTimeout([this] {
            saveWaitingListens();
            retryLater();
        });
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

    // The functions from here to retryLater run on the worker.
    Attempt attempt(const Batch &batch, const std::string &forgotten = {})
    {
        std::scoped_lock writing(writeMutex);
        try {
            if (!stores) stores = std::make_unique<HistoryStores>(filePath, bridgedPath);
            std::string error;
            if (!stores->open(error)) {
                stores.reset();
                laneFailed = true;
                return {Async::Status::Failed,
                        Async::classifyStorageMessage(
                            error.empty() ? std::string("Storage could not be opened") : error, "open_store"),
                        0, true};
            }
            const std::int64_t value = stores->run(batch);
            laneFailed = false;
            if (!forgotten.empty()) release({forgotten});
            return {Async::Status::Ok, {}, value};
        } catch (const HistoryRejection &rejection) {
            const Async::Error &err = rejection.error();
            return {err.kind == Async::ErrorKind::Cancelled ? Async::Status::Canceled : Async::Status::Failed, err};
        } catch (const std::exception &error) {
            stores.reset();
            laneFailed = true;
            return {Async::Status::Failed, Async::classifyStorageMessage(error.what()), 0, true};
        } catch (...) {
            stores.reset();
            laneFailed = true;
            return {Async::Status::Failed, {"io_fault", "Storage operation failed", Async::ErrorKind::IoFault}, 0, true};
        }
    }

    // Saves the listens in the order they were heard. The first one that still
    // fails holds back the others.
    void saveWaitingListens()
    {
        while (!waiting.empty()) {
            Attempt result = attempt(waiting.front().batch);
            if (result.storageFailed) return;
            waiting.front().deliver(result.status, std::move(result.error), result.value);
            waiting.pop_front();
        }
        retryMs = firstRetryMs;
    }

    void retryLater()
    {
        if (waiting.empty() || retryTimer.isActive()) return;
        retryTimer.start(retryMs);
        retryMs = std::min(retryMs * 2, lastRetryMs);
    }

    // Listens recorded so far owe nothing to these destinations. Needs writeMutex.
    void release(const std::vector<std::string> &destinations)
    {
        std::scoped_lock lock(mutex);
        ++releases;
        for (const auto &destination : destinations) releasedAt.insert_or_assign(destination, releases);
    }

    // `recorded` is the value of `releases` when the listen was recorded.
    std::vector<std::string> stillOwed(std::vector<std::string> destinations, std::uint64_t recorded)
    {
        std::scoped_lock lock(mutex);
        std::erase_if(destinations, [&](const std::string &destination) {
            const auto it = releasedAt.find(destination);
            return it != releasedAt.end() && it->second > recorded;
        });
        return destinations;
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
                retryTimer.stop();
                saveWaitingListens();
                for (auto &listen : waiting)
                    listen.deliver(Async::Status::Failed, {"store_stopped", "A listen could not be saved", Async::ErrorKind::IoFault}, 0);
                waiting.clear();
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
    struct WaitingListen {
        Batch batch;
        Deliver deliver;
    };
    std::deque<WaitingListen> waiting;
    muzaiten::native::NativeTimer retryTimer;
    int retryMs = firstRetryMs;

    // Held while a batch is written. Taken before `mutex`.
    std::mutex writeMutex;
    std::mutex mutex;
    std::uint64_t releases = 0;
    std::unordered_map<std::string, std::uint64_t> releasedAt;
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
    return enqueue(std::move(batch), std::move(done), /*keep=*/false);
}

Async::RequestId HistoryWriter::forgetDestination(std::string destination, Completion done)
{
    return enqueue([destination](ListenHistoryStore &store) { return store.forgetDestination(destination); },
                   std::move(done), /*keep=*/false, destination);
}

bool HistoryWriter::clearOwed(const std::vector<std::string> &destinations, const std::function<bool()> &clear)
{
    std::scoped_lock writing(m_impl->writeMutex);
    if (!clear()) return false;
    m_impl->release(destinations);
    return true;
}

Async::RequestId HistoryWriter::enqueue(std::function<std::int64_t(ListenHistoryStore &)> batch, Completion done, bool keep,
                                        std::string forgotten)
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
    auto notSaved = [this, ownerLoop, ownerAlive, id](std::string error) {
        muzaiten::native::postGuarded(*ownerLoop, ownerAlive,
                                      [this, id, error = std::move(error)] { writeFailed(id, error); });
    };
    m_impl->workerLoop.post([impl, keep, forgotten = std::move(forgotten), batch = std::move(batch), deliver = std::move(deliver),
                             notSaved = std::move(notSaved)]() mutable {
        impl->saveWaitingListens();
        // A listen never overtakes one that still waits.
        Attempt result;
        if (keep && !impl->waiting.empty()) result.storageFailed = true;
        else result = impl->attempt(batch, forgotten);
        if (keep && result.storageFailed) {
            if (impl->waiting.empty()) notSaved(result.error.message);
            impl->waiting.push_back({std::move(batch), std::move(deliver)});
        } else {
            deliver(result.status, std::move(result.error), result.value);
        }
        impl->retryLater();
    });
    return id;
}

Async::RequestId HistoryWriter::recordListen(Track track, std::int64_t at, std::vector<std::string> destinations,
                                             Completion done)
{
    auto *impl = m_impl.get();
    std::uint64_t recorded = 0;
    {
        std::scoped_lock lock(impl->mutex);
        recorded = impl->releases;
    }
    return enqueue([impl, recorded, track = std::move(track), at,
                    destinations = std::move(destinations)](ListenHistoryStore &store) {
        const auto display = track.persistedDisplayFields(Track::Destination::Private);
        const std::string trimmedTitle = muzaiten::native::trimUnicode(display.title);
        const std::string title = trimmedTitle.empty() ? track.filename : trimmedTitle;
        if (at <= 0 || title.empty()) return std::int64_t(-1);
        const std::int64_t id = store.recordListen(track, at, impl->stillOwed(destinations, recorded));
        // A valid duplicate is an accepted no-op; scoped query failures still
        // fail the outer batch before its durable completion.
        return id < 0 ? std::int64_t(0) : id;
    }, std::move(done), /*keep=*/true);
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
        impl->saveWaitingListens();
        const bool ok = !impl->laneFailed && impl->waiting.empty();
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
