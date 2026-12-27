#pragma once

#include "native/EventLoop.h"

#include <pthread.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

// One thread for work that touches user storage, where a system call on a dead
// network mount can block without a time limit. A blocked job holds up only this
// worker: the owner sees it through responsive(), and stop() abandons the thread
// instead of waiting for storage to answer.
//
// The owner thread makes every call and runs every completion. Completions stay
// on the owner side, so abandoning a job never destroys one on the worker.
template <class Result>
class StorageWorker final {
public:
    using Work = std::move_only_function<Result()>;
    using Done = std::move_only_function<void(Result)>;

    static constexpr std::chrono::seconds kStallLimit{10};

    explicit StorageWorker(muzaiten::native::EventLoop &owner)
        : m_state(std::make_shared<State>())
    {
        m_state->owner = &owner;
    }

    ~StorageWorker() { stop(); }

    StorageWorker(const StorageWorker &) = delete;
    StorageWorker &operator=(const StorageWorker &) = delete;

    // False once a single job has held the worker for longer than the limit.
    [[nodiscard]] bool responsive() const
    {
        std::scoped_lock lock(m_state->mutex);
        return !m_state->busy || std::chrono::steady_clock::now() - m_state->busySince < kStallLimit;
    }

    // A job that throws completes with a default-constructed Result. Returns
    // false, without keeping either callable, after stop().
    bool submit(Work work, Done done)
    {
        const std::uint64_t id = ++m_lastJob;
        {
            std::scoped_lock lock(m_state->mutex);
            if (m_state->stopping) return false;
            m_state->jobs.push_back(Job{id, std::move(work)});
        }
        m_state->completions.emplace(id, std::move(done));
        if (!m_thread.joinable()) {
            m_thread = std::thread([state = m_state] { run(state); });
        }
        m_state->wake.notify_all();
        return true;
    }

    // Drops queued jobs and every completion. Joins an idle thread; one still
    // blocked in storage after a short grace is detached and exits by itself.
    void stop()
    {
        std::deque<Job> dropped;
        bool exited = false;
        {
            std::unique_lock lock(m_state->mutex);
            m_state->stopping = true;
            dropped.swap(m_state->jobs);
            m_state->wake.notify_all();
            if (m_thread.joinable()) {
                exited = m_state->wake.wait_for(lock, kStopGrace, [this] { return m_state->exited; });
            }
        }
        m_state->completions.clear();
        if (!m_thread.joinable()) return;
        if (exited) m_thread.join();
        else m_thread.detach();
    }

private:
    static constexpr std::chrono::milliseconds kStopGrace{250};

    struct Job {
        std::uint64_t id = 0;
        Work work;
    };

    struct State {
        std::mutex mutex;
        std::condition_variable wake;
        // Guarded by mutex.
        std::deque<Job> jobs;
        std::chrono::steady_clock::time_point busySince{};
        bool busy = false;
        bool stopping = false;
        bool exited = false;
        // The owner outlives the worker up to stop(), so a job may post to it
        // only while holding mutex and seeing stopping unset.
        muzaiten::native::EventLoop *owner = nullptr;
        // Owner thread only.
        std::unordered_map<std::uint64_t, Done> completions;
    };

    static void run(const std::shared_ptr<State> &state)
    {
        ::pthread_setname_np(::pthread_self(), "mzt-storage");
        std::unique_lock lock(state->mutex);
        for (;;) {
            state->wake.wait(lock, [&] { return state->stopping || !state->jobs.empty(); });
            if (state->stopping) break;
            Job job = std::move(state->jobs.front());
            state->jobs.pop_front();
            state->busy = true;
            state->busySince = std::chrono::steady_clock::now();
            lock.unlock();

            Result result{};
            try {
                result = job.work();
            } catch (...) {
                result = Result{};
            }
            job.work = nullptr;

            lock.lock();
            state->busy = false;
            if (state->stopping) break;
            state->owner->post([state, id = job.id, result = std::move(result)]() mutable {
                auto completion = state->completions.extract(id);
                if (!completion.empty()) completion.mapped()(std::move(result));
            });
        }
        state->exited = true;
        state->wake.notify_all();
    }

    std::shared_ptr<State> m_state;
    std::thread m_thread;
    std::uint64_t m_lastJob = 0;
};
