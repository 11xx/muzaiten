#pragma once

#include "core/AsyncResult.h"
#include "native/EventLoop.h"

#include <atomic>
#include <cassert>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

// A batch rejected its input or hit a configured resource limit; the lane's
// open connections remain usable.
class AsyncStoreRejection final : public std::runtime_error {
public:
    explicit AsyncStoreRejection(const std::string &message)
        : std::runtime_error(message)
        , m_error(Async::classifyStorageMessage(message))
    {
    }
    explicit AsyncStoreRejection(const char *message)
        : AsyncStoreRejection(std::string(message ? message : ""))
    {
    }
    explicit AsyncStoreRejection(Async::Error error)
        : std::runtime_error(error.message)
        , m_error(std::move(error))
    {
        if (m_error.code.empty()) {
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
        : std::runtime_error(error.message)
        , m_error(std::move(error))
    {
        if (m_error.code.empty()) {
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

    AsyncStoreWorker(muzaiten::native::EventLoop &ownerLoop,
                     muzaiten::native::AliveToken ownerAlive,
                     int threads, Factory factory, Policy policy = Policy::FencedRead)
        : m_state(std::make_shared<State>())
    {
        m_state->ownerLoop = &ownerLoop;
        m_state->ownerAlive = std::move(ownerAlive);
        m_state->ownerTid = std::this_thread::get_id();
        m_state->acceptedWrites = policy == Policy::AcceptedWrite;
        m_state->remainingLanes = threads;
        assert(threads > 0);
        for (int i = 0; i < threads; ++i) {
            auto lane = std::make_shared<Lane>();
            lane->factory = factory;
            const auto state = m_state;
            lane->thread = std::jthread([lane, state]() {
                ::pthread_setname_np(::pthread_self(), "mzt-store-wk");
                lane->loop.run();
                lane->stores.reset();
                if (state->ownerLoop != nullptr && state->ownerAlive.alive()) {
                    muzaiten::native::postGuarded(*state->ownerLoop, state->ownerAlive, [state]() {
                        if (--state->remainingLanes != 0) return;
                        state->stopped = true;
                        auto callbacks = std::move(state->stopCallbacks);
                        for (auto &callback : callbacks) {
                            if (state->ownerAlive.alive() && callback) callback();
                        }
                    });
                }
            });
            m_lanes.push_back(std::move(lane));
        }
    }

    ~AsyncStoreWorker()
    {
        stop();
        for (auto &lane : m_lanes) {
            if (lane->thread.joinable() && lane->thread.get_id() != std::this_thread::get_id()) {
                lane->thread.join();
            }
        }
    }

    Async::RequestId submit(muzaiten::native::AliveToken context, Async::Revision revision,
                            std::function<void(Stores &)> work, Completion done)
    {
        return submitCancellable(std::move(context), revision,
            [work = std::move(work)](Stores &stores, const auto &) { work(stores); }, std::move(done), false);
    }

    using Cancelled = std::function<bool()>;
    Async::RequestId submitCancellable(muzaiten::native::AliveToken context, Async::Revision revision,
        std::function<void(Stores &, const Cancelled &)> work, Completion done, bool cancelOnStop = true)
    {
        assertOwner();
        if (context.isEmpty()) context = m_state->ownerAlive;
        if (!m_state->acceptedWrites)
            supersede(context, revision);
        auto request = std::make_shared<Request>();
        request->id = ++m_state->lastRequest;
        request->revision = revision;
        request->context = std::move(context);
        request->contextKey = request->context.identity();
        request->cancelOnStop = cancelOnStop;
        m_state->requests[request->id] = request;
        const auto state = m_state;
        auto deliver = [state, request, done = std::move(done)](Async::Status status,
                                                                Async::Error error) mutable {
            if (!state->ownerAlive.alive() || state->ownerLoop == nullptr) return;
            muzaiten::native::postGuarded(*state->ownerLoop, state->ownerAlive,
                [state, request, status, error = std::move(error), done = std::move(done)]() mutable {
                    state->requests.erase(request->id);
                    if (!request->context.alive() && !state->acceptedWrites) return;
                    const auto fence = request->status.load(std::memory_order_acquire);
                    if (!state->acceptedWrites && fence != Async::Status::Ok
                        && (status == Async::Status::Ok || request->cancelOnStop)) status = fence;
                    if (done) done(request->id, request->revision, status, std::move(error));
                });
        };
        if (m_stopping) {
            deliver(Async::Status::Failed, {"store_stopped", "Storage worker is stopped",
                Async::ErrorKind::Cancelled});
            return request->id;
        }
        const bool acceptedWrites = m_state->acceptedWrites;
        {
            std::scoped_lock lock(m_state->jobsMutex);
            m_state->jobs.push_back([request, acceptedWrites, work = std::move(work),
                                     deliver = std::move(deliver)](const std::shared_ptr<Lane> &lane) mutable {
                if (!acceptedWrites && !request->context.alive()) {
                    deliver(Async::Status::Canceled, {});
                    return;
                }
                if (request->status.load(std::memory_order_acquire) != Async::Status::Ok) {
                    deliver(request->status.load(std::memory_order_acquire), {});
                    return;
                }
                try {
                    if (!lane->stores) lane->stores = lane->factory();
                    std::string error;
                    if (!lane->stores->open(error))
                        throw AsyncStoreFault(Async::classifyStorageMessage(
                            error.empty() ? std::string("Storage could not be opened") : error,
                            "open_store"));
                    work(*lane->stores, [request, acceptedWrites] {
                        return request->status.load(std::memory_order_acquire) != Async::Status::Ok
                            || (!acceptedWrites && !request->context.alive());
                    });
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
                    deliver(Async::Status::Failed, Async::classifyStorageMessage(error.what()));
                } catch (...) {
                    lane->stores.reset();
                    lane->failed = true;
                    deliver(Async::Status::Failed, {"io_fault", "Storage operation failed",
                        Async::ErrorKind::IoFault});
                }
            });
        }
        // Every lane is offered the job, and the first one free takes it. A lane
        // held by a long read therefore delays nothing while another is idle.
        for (const auto &lane : m_lanes) {
            lane->loop.post([lane, state]() {
                std::move_only_function<void(const std::shared_ptr<Lane> &)> job;
                {
                    std::scoped_lock lock(state->jobsMutex);
                    if (state->jobs.empty()) return;
                    job = std::move(state->jobs.front());
                    state->jobs.pop_front();
                }
                job(lane);
            });
        }
        return request->id;
    }

    void supersede(muzaiten::native::AliveToken context, Async::Revision revision)
    {
        assertOwner();
        if (context.isEmpty()) context = m_state->ownerAlive;
        if (m_state->acceptedWrites) return;
        for (auto it = m_state->revisions.begin(); it != m_state->revisions.end();) {
            if (!it->second.first.alive()) {
                it = m_state->revisions.erase(it);
            } else {
                ++it;
            }
        }
        const void *key = context.identity();
        m_state->revisions[key] = {context, revision};
        for (const auto &[id, request] : m_state->requests) {
            (void)id;
            if (!request->context.alive()) {
                request->status.store(Async::Status::Canceled, std::memory_order_release);
            } else if (request->contextKey == key && request->revision != revision) {
                request->status.store(Async::Status::Superseded, std::memory_order_release);
            }
        }
    }

    void cancel(Async::RequestId id)
    {
        assertOwner();
        const auto it = m_state->requests.find(id);
        if (it != m_state->requests.end() && it->second) {
            it->second->status.store(Async::Status::Canceled, std::memory_order_release);
        }
    }

    void forEachLane(std::function<void(Stores &)> work)
    {
        assertOwner();
        if (m_stopping || !work) return;
        for (const auto &lane : m_lanes) {
            lane->loop.post([lane, work]() {
                if (lane->stores) work(*lane->stores);
            });
        }
    }

    void flush(muzaiten::native::AliveToken context, std::function<void(bool)> done)
    {
        assertOwner();
        if (context.isEmpty()) context = m_state->ownerAlive;
        if (m_stopping) {
            if (done && m_state->ownerLoop != nullptr) {
                muzaiten::native::postGuarded(*m_state->ownerLoop, std::move(context),
                    [done = std::move(done)]() mutable { done(false); });
            }
            return;
        }
        auto pending = std::make_shared<int>(static_cast<int>(m_lanes.size()));
        auto ok = std::make_shared<bool>(true);
        const auto state = m_state;
        for (const auto &lane : m_lanes) {
            lane->loop.post([lane, guard = context, state, pending, ok, done]() mutable {
                const bool success = !lane->failed;
                if (!state->ownerAlive.alive() || state->ownerLoop == nullptr) return;
                muzaiten::native::postGuarded(*state->ownerLoop, state->ownerAlive,
                    [guard = std::move(guard), pending, ok, done, success]() {
                        *ok = *ok && success;
                        if (--*pending == 0 && guard.alive() && done) done(*ok);
                    });
            });
        }
    }

    void stop(std::function<void()> done = {})
    {
        assertOwner();
        const auto state = m_state;
        if (state->stopped) {
            if (done && state->ownerLoop != nullptr) {
                muzaiten::native::postGuarded(*state->ownerLoop, state->ownerAlive, std::move(done));
            }
            return;
        }
        if (done) state->stopCallbacks.push_back(std::move(done));
        if (m_stopping) return;
        m_stopping = true;
        if (!state->acceptedWrites) {
            for (const auto &[id, request] : state->requests) {
                (void)id;
                if (request->cancelOnStop) request->status.store(Async::Status::Canceled, std::memory_order_release);
            }
        }
        for (const auto &lane : m_lanes) {
            lane->loop.post([lane]() {
                lane->stores.reset();
                lane->loop.quit();
            });
        }
    }

private:
    struct Request {
        Async::RequestId id = 0;
        Async::Revision revision = 0;
        muzaiten::native::AliveToken context;
        const void *contextKey = nullptr;
        bool cancelOnStop = false;
        std::atomic<Async::Status> status{Async::Status::Ok};
    };
    struct Lane {
        muzaiten::native::EventLoop loop;
        std::jthread thread;
        Factory factory;
        std::unique_ptr<Stores> stores;
        bool failed = false;
    };
    struct State {
        muzaiten::native::EventLoop *ownerLoop = nullptr;
        muzaiten::native::AliveToken ownerAlive;
        std::thread::id ownerTid{};
        bool acceptedWrites = false;
        bool stopped = false;
        int remainingLanes = 0;
        std::vector<std::function<void()>> stopCallbacks;
        Async::RequestId lastRequest = 0;
        std::unordered_map<Async::RequestId, std::shared_ptr<Request>> requests;
        std::unordered_map<const void *, std::pair<muzaiten::native::AliveToken, Async::Revision>> revisions;
        // Accepted jobs in submission order, taken by whichever lane is free.
        std::mutex jobsMutex;
        std::deque<std::move_only_function<void(const std::shared_ptr<Lane> &)>> jobs;
    };
    void assertOwner() const { assert(m_state->ownerTid == std::this_thread::get_id()); }
    std::shared_ptr<State> m_state;
    std::vector<std::shared_ptr<Lane>> m_lanes;
    bool m_stopping = false;
};
