#pragma once

#include "native/EventLoop.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace muzaiten::native {

// Bounded worker thread pool backed by std::jthread.
// Supports future-returning tasks as well as EventLoop-targeted marshaling
// with optional AliveToken lifetime guards.
class ThreadPool {
public:
    using Task = std::move_only_function<void()>;

    // workerCount == 0 selects std::clamp(hardware_concurrency, 2, 8).
    explicit ThreadPool(size_t workerCount = 0, std::string namePrefix = "mzt-worker");
    ~ThreadPool();

    // Process-wide shared worker pool for general background tasks.
    static ThreadPool &global();

    ThreadPool(const ThreadPool &) = delete;
    ThreadPool &operator=(const ThreadPool &) = delete;
    ThreadPool(ThreadPool &&) = delete;
    ThreadPool &operator=(ThreadPool &&) = delete;

    // Stops accepting new tasks and joins all workers. When drainPending is
    // true, already-queued tasks finish before workers exit.
    void shutdown(bool drainPending = true);

    [[nodiscard]] size_t workerCount() const noexcept
    {
        return workerCount_.load(std::memory_order_acquire);
    }
    [[nodiscard]] size_t pendingCount() const;
    [[nodiscard]] size_t activeCount() const;

    // Blocks until all queued and currently executing tasks complete.
    void waitForIdle();

    bool submitDetached(Task task);

    template <class Fn>
    auto submit(Fn &&fn) -> std::future<std::invoke_result_t<std::decay_t<Fn>>>
    {
        using Result = std::invoke_result_t<std::decay_t<Fn>>;
        std::packaged_task<Result()> pkg(std::forward<Fn>(fn));
        auto fut = pkg.get_future();

        if (!enqueue([pkg = std::move(pkg)]() mutable { pkg(); })) {
            std::promise<Result> broken;
            broken.set_exception(std::make_exception_ptr(std::runtime_error("ThreadPool is shut down")));
            return broken.get_future();
        }
        return fut;
    }

    template <class WorkFn, class DoneFn>
    bool submitTo(EventLoop &loop, WorkFn &&workFn, DoneFn &&onDoneFn)
    {
        using Result = std::invoke_result_t<std::decay_t<WorkFn>>;
        return enqueue([&loop, work = std::forward<WorkFn>(workFn), done = std::forward<DoneFn>(onDoneFn)]() mutable {
            if constexpr (std::is_void_v<Result>) {
                work();
                loop.post([done = std::move(done)]() mutable { done(); });
            } else {
                auto result = work();
                loop.post([done = std::move(done), result = std::move(result)]() mutable {
                    done(std::move(result));
                });
            }
        });
    }

    template <class WorkFn, class DoneFn>
    bool submitTo(EventLoop &loop, AliveToken token, WorkFn &&workFn, DoneFn &&onDoneFn)
    {
        if (!token.alive()) {
            return false;
        }
        using Result = std::invoke_result_t<std::decay_t<WorkFn>>;
        return enqueue([&loop,
                        token = std::move(token),
                        work = std::forward<WorkFn>(workFn),
                        done = std::forward<DoneFn>(onDoneFn)]() mutable {
            if (!token.alive()) {
                return;
            }
            if constexpr (std::is_void_v<Result>) {
                work();
                if (!token.alive()) {
                    return;
                }
                postGuarded(loop, std::move(token), [done = std::move(done)]() mutable { done(); });
            } else {
                auto result = work();
                if (!token.alive()) {
                    return;
                }
                postGuarded(loop, std::move(token),
                            [done = std::move(done), result = std::move(result)]() mutable {
                                done(std::move(result));
                            });
            }
        });
    }

private:
    bool enqueue(Task task);
    void workerMain(size_t index);

    std::string namePrefix_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable idleCv_;
    std::deque<Task> queue_;
    size_t inFlight_ = 0;
    bool stopping_ = false;
    bool drainPending_ = true;
    std::atomic<size_t> workerCount_{0};
    std::vector<std::jthread> workers_;
};

} // namespace muzaiten::native
