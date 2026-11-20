#include "domain/DomainCoordinator.h"

#include "db/AsyncStoreWorker.h"
#include "domain/CoreSql.h"
#include "domain/GenerationLease.h"

#include <QPointer>
#include <QTimer>

namespace muzaiten::domain {
namespace {

constexpr unsigned maxPending = 16;
constexpr unsigned maxPendingScans = 2;
constexpr std::size_t maxPendingScanBytes =
    CatalogueBatch::maxBytes + CatalogueBatch::maxRecords * sizeof(CatalogueItem) + 1;

template<class Store>
struct WriterLane {
    std::optional<Store> store;
    bool open(QString &) const { return true; }
};

using CoreLane = WriterLane<CoreStore>;
using HistoryLane = WriterLane<HistoryStore>;

CoreError dispatcherError(const Async::Error &error)
{
    return {CoreErrorCode::Storage, error.message.toStdString()};
}

CoreError admissionError(bool ready, bool full)
{
    return ready && full ? CoreError{CoreErrorCode::Busy, "Generation command queue is full"}
                         : CoreError{CoreErrorCode::Unopened, "Generation owner is unavailable"};
}

std::size_t boundedBytes(const CoreCommand &command)
{
    const auto bounded = [](const std::string &coordinate, std::size_t limit = 128) {
        if (coordinate.size() > limit) detail::fail(CoreErrorCode::ResourceRefused, "Command coordinate is too large");
    };
    bounded(command.id);
    if (const auto *batch = std::get_if<AdmitCatalogue>(&command.body)) {
        bounded(batch->origin);
        bounded(batch->exportGeneration);
        bounded(batch->playlist);
        if (batch->records.size() > CatalogueBatch::maxRecords)
            detail::fail(CoreErrorCode::ResourceRefused, "Catalogue command has too many records");
        std::size_t bytes = 0;
        for (const auto &record : batch->records) {
            if (record.body.size() > CatalogueBatch::maxRecordBytes)
                detail::fail(CoreErrorCode::ResourceRefused, "Catalogue command record is too large");
            bytes += record.body.size();
        }
        if (bytes > CatalogueBatch::maxBytes)
            detail::fail(CoreErrorCode::ResourceRefused, "Catalogue command is too large");
        // Include per-record dispatch storage and charge empty batches a slot.
        return 1 + bytes + batch->records.size() * sizeof(CatalogueItem);
    }
    if (const auto *edit = std::get_if<EditAnnotation>(&command.body)) {
        bounded(edit->listener);
        bounded(edit->subject);
    } else {
        bounded(std::get<SetOriginTrust>(command.body).origin);
    }
    return 0;
}

}

struct DomainCoordinator::Lanes {
    Lanes()
        : core(delivery, 1, [] { return std::make_unique<CoreLane>(); }, AsyncStoreWorker<CoreLane>::Policy::AcceptedWrite),
          history(delivery, 1, [] { return std::make_unique<HistoryLane>(); }, AsyncStoreWorker<HistoryLane>::Policy::AcceptedWrite)
    {}

    ~Lanes()
    {
        // The delivery object outlives the frontend until neither worker can
        // post to it. Posted replies check the frontend on its own thread.
        auto remaining = std::make_shared<unsigned>(2);
        const auto release = [receiver = delivery, remaining] {
            if (--*remaining == 0) receiver->deleteLater();
        };
        core.stop(release);
        history.stop(release);
    }

    QObject *delivery = new QObject;
    AsyncStoreWorker<CoreLane> core;
    AsyncStoreWorker<HistoryLane> history;
};

DomainCoordinator::DomainCoordinator(HistoryPath path, DomainOpen mode, Ready ready)
    : lanes(std::make_unique<Lanes>()), opened(std::move(ready))
{
    start(std::move(path), mode);
}

DomainCoordinator::~DomainCoordinator() = default;

void DomainCoordinator::assertFrontend() const
{
    Q_ASSERT(thread() == QThread::currentThread());
}

void DomainCoordinator::start(HistoryPath path, DomainOpen mode)
{
    using detail::GenerationLease;
    struct Startup {
        std::weak_ptr<GenerationLease> lease;
        CoreInstallation installation;
    };
    auto core = std::make_shared<CoreResult<Startup>>();
    const auto pathForCore = path.core;
    const QPointer life(this);
    const bool fresh = mode == DomainOpen::InitializePair;
    lanes->core.submit(this, {}, [core, pathForCore, fresh](CoreLane &lane) {
        *core = detail::storeResult([&] {
            auto lease = GenerationLease::acquire(pathForCore, fresh);
            lane.store.emplace(detail::checkedResult(CoreStore::open(pathForCore,
                fresh ? CoreOpen::Initialize : CoreOpen::WriteExisting, lease, true)));
            return Startup{lease, detail::checkedResult(lane.store->installation())};
        });
    }, [this, life, core, path = std::move(path), fresh](auto, auto, Async::Status status, Async::Error error) {
        if (!life || phase != Phase::Starting) return;
        if (status != Async::Status::Ok) return stop(dispatcherError(error));
        if (!*core) return stop(std::move(core->error()));
        auto history = std::make_shared<CoreResult<void>>();
        auto owner = core->value().lease.lock();
        lanes->history.submit(this, {}, [history, path, fresh, core, owner = std::move(owner)](HistoryLane &lane) {
            const auto historyMode = fresh ? HistoryOpen::InitializePair : HistoryOpen::WriteExisting;
            auto result = HistoryStore::open(path, historyMode, owner, &core->value().installation);
            if (result) lane.store.emplace(std::move(*result));
            else *history = std::unexpected(std::move(result.error()));
        }, [this, life, history, core](auto, auto, Async::Status second, Async::Error reason) {
            if (!life || phase != Phase::Starting) return;
            if (second != Async::Status::Ok) return stop(dispatcherError(reason));
            if (!*history) return stop(std::move(history->error()));
            core->value().lease.lock()->publishReaders();
            phase = Phase::Ready;
            if (auto callback = std::exchange(opened, {})) callback({});
        });
    });
}

template<class Outcome, class Worker, class Work>
DomainRequest DomainCoordinator::dispatch(Worker &worker, QObject *requester, Work work,
    std::function<void(CoreResult<Outcome>)> reply, unsigned &pending, std::size_t scanBytes)
{
    Q_ASSERT(!requester || requester->thread() == thread());
    QPointer<QObject> interest(requester ? requester : this);
    auto cancel = std::make_shared<std::atomic_bool>(false);
    auto result = std::make_shared<CoreResult<Outcome>>();
    ++pending;
    if (scanBytes) {
        ++pendingScans;
        pendingScanBytes += scanBytes;
    }
    worker.submit(this, {}, [result, cancel, work = std::move(work)](auto &lane) {
        if (lane.store) *result = work(*lane.store, [cancel] { return cancel->load(); });
        else *result = std::unexpected(CoreError{CoreErrorCode::Unopened, "Generation writer lane has failed"});
    }, [this, life = QPointer(this), result, interest, reply = std::move(reply), &pending, scanBytes]
        (auto, auto, Async::Status status, const Async::Error &error) {
        if (!life) return;
        --pending;
        if (scanBytes) {
            --pendingScans;
            pendingScanBytes -= scanBytes;
        }
        if (interest && reply) {
            if (status == Async::Status::Ok) reply(std::move(*result));
            else reply(std::unexpected(dispatcherError(error)));
        }
    });
    return DomainRequest(cancel);
}

CoreResult<DomainRequest> DomainCoordinator::submit(QObject *requester, CoreCommand command, CoreReply reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingCore >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingCore >= maxPending));
    const auto bytes = detail::storeResult([&] { return boundedBytes(command); });
    if (!bytes) return std::unexpected(bytes.error());
    if (*bytes && (pendingScans >= maxPendingScans || *bytes > maxPendingScanBytes - pendingScanBytes))
        return std::unexpected(admissionError(true, true));
    // FIFO preserves frontier fences. At most two scan batches can be
    // ahead of an accepted interactive command.
    return dispatch<CoreCommandOutcome>(lanes->core, requester,
        [command = std::move(command)](CoreStore &store, const std::function<bool()> &stop) {
            return store.execute(command, stop);
        }, std::move(reply), pendingCore, *bytes);
}

CoreResult<DomainRequest> DomainCoordinator::submit(QObject *requester, ListenCommand command, ListenReply reply)
{
    assertFrontend();
    if (phase != Phase::Ready || pendingHistory >= maxPending)
        return std::unexpected(admissionError(phase == Phase::Ready, pendingHistory >= maxPending));
    if (command.id.size() > 128 || command.recording.size() > 128
        || command.at.size() > CatalogueBatch::maxRecordBytes || command.source.size() > CatalogueBatch::maxRecordBytes)
        return std::unexpected(CoreError{CoreErrorCode::ResourceRefused, "Native listen command is too large"});
    return dispatch<NativeListenOutcome>(lanes->history, requester,
        [command = std::move(command)](HistoryStore &store, const std::function<bool()> &stop) {
            return store.append({command.id, command.recording, command.at, command.source}, stop, command.expectedFrontier);
        }, std::move(reply), pendingHistory);
}

void DomainCoordinator::flush(QObject *requester, std::function<void(bool)> done)
{
    assertFrontend();
    Q_ASSERT(!requester || requester->thread() == thread());
    QPointer<QObject> interest(requester ? requester : this);
    if (phase != Phase::Ready) {
        QTimer::singleShot(0, this, [interest, done = std::move(done)] { if (interest && done) done(false); });
        return;
    }
    auto remaining = std::make_shared<int>(2);
    auto success = std::make_shared<bool>(true);
    const auto acknowledge = [interest, remaining, success, done = std::move(done)](bool ok) {
        *success &= ok;
        if (--*remaining == 0 && interest && done) done(*success);
    };
    lanes->core.flush(this, acknowledge);
    lanes->history.flush(this, acknowledge);
}

void DomainCoordinator::close(std::function<void()> done)
{
    assertFrontend();
    if (phase == Phase::Closed) {
        if (done) QTimer::singleShot(0, this, std::move(done));
        return;
    }
    if (done) closeCallbacks.push_back(std::move(done));
    if (phase != Phase::Closing) stop(openingError);
}

void DomainCoordinator::stop(CoreError reason)
{
    phase = Phase::Closing;
    openingError = std::move(reason);
    stoppingLanes = 2;
    const auto stopped = [this, life = QPointer(this)] { if (life) laneStopped(); };
    lanes->core.stop(stopped);
    lanes->history.stop(stopped);
}

void DomainCoordinator::laneStopped()
{
    if (--stoppingLanes != 0) return;
    phase = Phase::Closed;
    const QPointer guard(this);
    auto callbacks = std::exchange(closeCallbacks, {});
    if (auto callback = std::exchange(opened, {})) callback(std::unexpected(openingError));
    for (auto &callback : callbacks)
        if (guard && callback) callback();
}

}
