#pragma once

#include "core/ThreadJoin.h"
#include "core/AsyncResult.h"

#include <QHash>
#include <QMetaObject>
#include <QObject>
#include <QPointer>
#include <QThread>
#include <QVector>
#include <atomic>
#include <exception>
#include <functional>
#include <memory>
#include <stdexcept>
#include <utility>

// A batch rejected its input or hit a configured resource limit; the lane's
// open connections remain usable.
class AsyncStoreRejection final : public std::runtime_error {
public:
    explicit AsyncStoreRejection(const std::string &message)
        : std::runtime_error(message)
        , m_error(Async::classifyStorageMessage(QString::fromStdString(message)))
    {
    }
    explicit AsyncStoreRejection(const char *message)
        : AsyncStoreRejection(std::string(message ? message : ""))
    {
    }
    explicit AsyncStoreRejection(Async::Error error)
        : std::runtime_error(error.message.toStdString())
        , m_error(std::move(error))
    {
        if (m_error.code.isEmpty()) {
            m_error.code = Async::errorKindCode(m_error.kind);
        }
    }
    const Async::Error &error() const { return m_error; }

private:
    Async::Error m_error;
};

// A fatal lane storage fault carrying a typed classification; the worker drops
// and reopens the lane's store handles on the next request.
class AsyncStoreFault final : public std::runtime_error {
public:
    explicit AsyncStoreFault(Async::Error error)
        : std::runtime_error(error.message.toStdString())
        , m_error(std::move(error))
    {
        if (m_error.code.isEmpty()) {
            m_error.code = Async::errorKindCode(m_error.kind);
        }
    }
    const Async::Error &error() const { return m_error; }

private:
    Async::Error m_error;
};

// The dispatcher is confined to its frontend thread. Only request flags cross
// threads; each connection holder is created and destroyed on its worker.
template <typename Stores> class AsyncStoreWorker final {
public:
    using Completion = std::function<void(Async::RequestId, Async::Revision, Async::Status, Async::Error)>;
    using Factory = std::function<std::unique_ptr<Stores>()>;
    enum class Policy { FencedRead, AcceptedWrite };

    AsyncStoreWorker(QObject *owner, int threads, Factory factory, Policy policy = Policy::FencedRead)
        : m_state(std::make_shared<State>())
    {
        m_state->owner = owner;
        m_state->acceptedWrites = policy == Policy::AcceptedWrite;
        m_state->remainingLanes = threads;
        Q_ASSERT(threads > 0);
        for (int i = 0; i < threads; ++i) {
            auto lane = std::make_shared<Lane>();
            lane->factory = factory;
            lane->thread = new QThread;
            lane->thread->setObjectName(QStringLiteral("muzaiten-store-worker"));
            lane->target = new QObject;
            lane->target->moveToThread(lane->thread);
            QObject::connect(lane->thread, &QThread::finished, lane->target, &QObject::deleteLater);
            QObject::connect(lane->thread, &QThread::finished, lane->thread, [thread = lane->thread] {
                ThreadJoin::deleteWhenJoined(thread);
            });
            lane->thread->start();
            m_lanes.push_back(std::move(lane));
        }
    }

    ~AsyncStoreWorker() { stop(); }

    Async::RequestId submit(QObject *context, Async::Revision revision,
                            std::function<void(Stores &)> work, Completion done)
    {
        return submitCancellable(context, revision,
            [work = std::move(work)](Stores &stores, const auto &) { work(stores); }, std::move(done), false);
    }

    using Cancelled = std::function<bool()>;
    Async::RequestId submitCancellable(QObject *context, Async::Revision revision,
        std::function<void(Stores &, const Cancelled &)> work, Completion done, bool cancelOnStop = true)
    {
        assertOwner();
        if (!context) context = m_state->owner;
        Q_ASSERT(context && context->thread() == QThread::currentThread());
        if (!m_state->acceptedWrites)
            supersede(context, revision);
        auto request = std::make_shared<Request>();
        request->id = ++m_state->lastRequest;
        request->revision = revision;
        request->context = context;
        request->cancelOnStop = cancelOnStop;
        m_state->requests.insert(request->id, request);
        const auto state = m_state;
        auto deliver = [state, request, done = std::move(done)](Async::Status status,
                                                                     Async::Error error) mutable {
            if (!state->owner) return;
            QMetaObject::invokeMethod(state->owner, [state, request, status, error = std::move(error), done = std::move(done)]() mutable {
                state->requests.remove(request->id);
                if (!request->context && !state->acceptedWrites) return;
                const auto fence = request->status.load();
                if (!state->acceptedWrites && fence != Async::Status::Ok
                    && (status == Async::Status::Ok || request->cancelOnStop)) status = fence;
                if (done) done(request->id, request->revision, status, std::move(error));
            }, Qt::QueuedConnection);
        };
        if (m_stopping) {
            deliver(Async::Status::Failed, {QStringLiteral("store_stopped"), QStringLiteral("Storage worker is stopped"),
                Async::ErrorKind::Cancelled});
            return request->id;
        }
        const auto lane = m_lanes.at(m_nextLane++ % m_lanes.size());
        QMetaObject::invokeMethod(lane->target, [lane, request, work = std::move(work), deliver]() mutable {
            if (request->status.load() != Async::Status::Ok) {
                deliver(request->status.load(), {});
                return;
            }
            try {
                if (!lane->stores) lane->stores = lane->factory();
                QString error;
                if (!lane->stores->open(error))
                    throw AsyncStoreFault(Async::classifyStorageMessage(
                        error.isEmpty() ? QStringLiteral("Storage could not be opened") : error,
                        QStringLiteral("open_store")));
                work(*lane->stores, [request] { return request->status.load() != Async::Status::Ok; });
                lane->failed = false;
                deliver(Async::Status::Ok, {});
            } catch (const AsyncStoreRejection &rejection) {
                const Async::Error &err = rejection.error();
                const Async::Status status = err.kind == Async::ErrorKind::Cancelled
                    ? Async::Status::Canceled : Async::Status::Failed;
                deliver(status, err);
            } catch (const AsyncStoreFault &fault) {
                lane->stores.reset();
                lane->failed = true;
                const Async::Error &err = fault.error();
                const Async::Status status = err.kind == Async::ErrorKind::Cancelled
                    ? Async::Status::Canceled : Async::Status::Failed;
                deliver(status, err);
            } catch (const std::exception &error) {
                lane->stores.reset();
                lane->failed = true;
                deliver(Async::Status::Failed, Async::classifyStorageMessage(QString::fromUtf8(error.what())));
            } catch (...) {
                lane->stores.reset();
                lane->failed = true;
                deliver(Async::Status::Failed, {QStringLiteral("io_fault"), QStringLiteral("Storage operation failed"),
                    Async::ErrorKind::IoFault});
            }
        }, Qt::QueuedConnection);
        return request->id;
    }

    void supersede(QObject *context, Async::Revision revision)
    {
        assertOwner();
        if (!context) context = m_state->owner;
        if (m_state->acceptedWrites) return;
        if (!m_state->revisions.contains(context)) {
            const auto state = m_state;
            QObject::connect(context, &QObject::destroyed, m_state->owner, [state, context]() {
                state->revisions.remove(context);
                for (const auto &request : std::as_const(state->requests)) {
                    if (!request->context) request->status.store(Async::Status::Canceled);
                }
            });
        }
        m_state->revisions.insert(context, revision);
        for (const auto &request : std::as_const(m_state->requests)) {
            if (request->context == context && request->revision != revision)
                request->status.store(Async::Status::Superseded);
        }
    }

    void cancel(Async::RequestId id)
    {
        assertOwner();
        const auto request = m_state->requests.value(id);
        if (request) request->status.store(Async::Status::Canceled);
    }

    void forEachLane(std::function<void(Stores &)> work)
    {
        assertOwner();
        if (m_stopping || !work) return;
        for (const auto &lane : m_lanes) {
            QMetaObject::invokeMethod(lane->target, [lane, work] {
                if (lane->stores) work(*lane->stores);
            }, Qt::QueuedConnection);
        }
    }

    void flush(QObject *context, std::function<void(bool)> done)
    {
        assertOwner();
        if (!context) context = m_state->owner;
        if (m_stopping) {
            QMetaObject::invokeMethod(context, [done = std::move(done)] { if (done) done(false); }, Qt::QueuedConnection);
            return;
        }
        auto pending = std::make_shared<int>(m_lanes.size());
        auto ok = std::make_shared<bool>(true);
        QPointer<QObject> guard(context);
        const auto state = m_state;
        for (const auto &lane : m_lanes) {
            QMetaObject::invokeMethod(lane->target, [lane, guard, state, pending, ok, done] {
                const bool success = !lane->failed;
                if (!state->owner) return;
                QMetaObject::invokeMethod(state->owner, [guard, pending, ok, done, success] {
                    *ok = *ok && success;
                    if (--*pending == 0 && guard && done) done(*ok);
                }, Qt::QueuedConnection);
            }, Qt::QueuedConnection);
        }
    }

    void stop(std::function<void()> done = {})
    {
        assertOwner();
        const auto state = m_state;
        if (state->stopped) {
            if (done) QMetaObject::invokeMethod(state->owner, std::move(done), Qt::QueuedConnection);
            return;
        }
        if (done) state->stopCallbacks.push_back(std::move(done));
        if (m_stopping) return;
        m_stopping = true;
        if (!state->acceptedWrites) {
            for (const auto &request : std::as_const(state->requests)) {
                if (request->cancelOnStop) request->status.store(Async::Status::Canceled);
            }
        }
        for (const auto &lane : m_lanes) {
            QObject::connect(lane->thread, &QObject::destroyed, m_state->owner, [state] {
                if (--state->remainingLanes != 0) return;
                state->stopped = true;
                auto callbacks = std::move(state->stopCallbacks);
                for (auto &callback : callbacks)
                    if (state->owner && callback) callback();
            });
            QMetaObject::invokeMethod(lane->target, [lane] {
                lane->stores.reset();
                lane->thread->quit();
            }, Qt::QueuedConnection);
        }
    }

private:
    struct Request {
        Async::RequestId id = 0;
        Async::Revision revision = 0;
        QPointer<QObject> context;
        bool cancelOnStop = false;
        std::atomic<Async::Status> status{Async::Status::Ok};
    };
    struct State {
        QPointer<QObject> owner;
        bool acceptedWrites = false;
        bool stopped = false;
        int remainingLanes = 0;
        QVector<std::function<void()>> stopCallbacks;
        Async::RequestId lastRequest = 0;
        QHash<Async::RequestId, std::shared_ptr<Request>> requests;
        QHash<QObject *, Async::Revision> revisions;
    };
    struct Lane {
        QThread *thread = nullptr;
        QObject *target = nullptr;
        Factory factory;
        std::unique_ptr<Stores> stores;
        bool failed = false;
    };
    void assertOwner() const { Q_ASSERT(m_state->owner && m_state->owner->thread() == QThread::currentThread()); }
    std::shared_ptr<State> m_state;
    QVector<std::shared_ptr<Lane>> m_lanes;
    qsizetype m_nextLane = 0;
    bool m_stopping = false;
};
