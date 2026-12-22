#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <unordered_map>
#include <vector>

namespace muzaiten::native {

class EventLoop;

// Lightweight non-owning token produced by AliveGuard.
// Lets async callbacks detect whether their target object is still alive.
class AliveToken {
public:
    AliveToken() noexcept = default;

    [[nodiscard]] bool alive() const noexcept
    {
        return state_ != nullptr && state_->load(std::memory_order_acquire);
    }

    explicit operator bool() const noexcept { return alive(); }

private:
    friend class AliveGuard;
    explicit AliveToken(std::shared_ptr<const std::atomic<bool>> state) noexcept
        : state_(std::move(state))
    {
    }

    std::shared_ptr<const std::atomic<bool>> state_;
};

// RAII lifetime anchor. Destroying or invalidating the guard causes all
// outstanding AliveTokens derived from it to report alive() == false.
class AliveGuard {
public:
    AliveGuard()
        : state_(std::make_shared<std::atomic<bool>>(true))
    {
    }

    ~AliveGuard() { invalidate(); }

    AliveGuard(const AliveGuard &) = delete;
    AliveGuard &operator=(const AliveGuard &) = delete;

    AliveGuard(AliveGuard &&other) noexcept
        : state_(std::move(other.state_))
    {
    }

    AliveGuard &operator=(AliveGuard &&other) noexcept
    {
        if (this != &other) {
            invalidate();
            state_ = std::move(other.state_);
        }
        return *this;
    }

    [[nodiscard]] AliveToken token() const noexcept { return AliveToken(state_); }

    void invalidate() noexcept
    {
        if (state_ != nullptr) {
            state_->store(false, std::memory_order_release);
        }
    }

    // Invalidates existing tokens and installs a fresh alive state.
    void reset()
    {
        invalidate();
        state_ = std::make_shared<std::atomic<bool>>(true);
    }

private:
    std::shared_ptr<std::atomic<bool>> state_;
};

// Single-threaded Linux epoll event loop with cross-thread wakeup queue,
// monotonic timer wheel (min-heap), and generation-safe FD watch dispatch.
class EventLoop {
public:
    using Clock = std::chrono::steady_clock;
    using Duration = std::chrono::milliseconds;
    using TimerId = uint64_t;
    using Task = std::move_only_function<void()>;
    using FdCallback = std::move_only_function<void(uint32_t events)>;

    EventLoop();
    ~EventLoop();

    EventLoop(const EventLoop &) = delete;
    EventLoop &operator=(const EventLoop &) = delete;
    EventLoop(EventLoop &&) = delete;
    EventLoop &operator=(EventLoop &&) = delete;

    // Runs until quit() is called.
    void run();

    // Runs one iteration of the loop. If idle, blocks up to timeoutMs
    // (-1 waits indefinitely, 0 returns immediately). Returns true if any
    // task, timer, or FD callback was dispatched.
    bool runOnce(int timeoutMs = -1);

    // Signals run() to exit cleanly. Safe to call from any thread.
    void quit();

    [[nodiscard]] bool isRunning() const noexcept
    {
        return runningCount_.load(std::memory_order_acquire) > 0;
    }

    [[nodiscard]] bool isOnLoopThread() const noexcept;

    // Posts a callback onto the loop thread. Safe to call from any thread.
    void post(Task task);

    // Schedules a one-shot timer. Safe to call from any thread.
    TimerId scheduleAfter(Duration delay, Task callback);

    // Schedules a repeating timer. Safe to call from any thread.
    TimerId scheduleEvery(Duration interval, Task callback);

    // Cancels an active one-shot or repeating timer. Safe to call from any
    // thread, including from inside the timer's own callback.
    bool cancelTimer(TimerId id);

    // Registers, updates, or removes an epoll watch for fd.
    // Removal is safe even when invoked from inside an FD callback.
    bool addFd(int fd, uint32_t events, FdCallback callback);
    bool updateFd(int fd, uint32_t events);
    bool removeFd(int fd);

    void wakeup() noexcept;

private:
    struct TimerEntry {
        TimerId id = 0;
        Clock::time_point due{};
        Duration interval{0};
        bool repeating = false;
        bool cancelled = false;
        Task callback;
    };

    struct TimerHeapItem {
        Clock::time_point due{};
        TimerId id = 0;
        uint64_t seq = 0;
    };

    struct TimerHeapCompare {
        bool operator()(const TimerHeapItem &a, const TimerHeapItem &b) const noexcept
        {
            if (a.due != b.due) {
                return a.due > b.due;
            }
            return a.seq > b.seq;
        }
    };

    struct FdWatch {
        int fd = -1;
        uint32_t events = 0;
        uint64_t generation = 0;
        bool removed = false;
        FdCallback callback;
    };

    void drainWakeupFd() noexcept;
    bool drainPostedTasks();
    bool drainDueTimers();
    int computePollTimeoutMs(int callerTimeoutMs, bool alreadyDidWork);
    TimerId scheduleTimerImpl(Duration delay, Duration interval, bool repeating, Task callback);

    int epollFd_ = -1;
    int wakeupFd_ = -1;

    std::atomic<int> ownerTid_{0};
    std::atomic<int> runningCount_{0};
    std::atomic<bool> quitRequested_{false};

    std::mutex postMutex_;
    std::deque<Task> postQueue_;

    std::mutex timerMutex_;
    TimerId nextTimerId_ = 1;
    uint64_t nextTimerSeq_ = 1;
    std::unordered_map<TimerId, std::shared_ptr<TimerEntry>> timers_;
    std::priority_queue<TimerHeapItem, std::vector<TimerHeapItem>, TimerHeapCompare> timerHeap_;

    std::mutex fdMutex_;
    uint64_t nextFdGeneration_ = 1;
    std::unordered_map<int, std::shared_ptr<FdWatch>> fdWatches_;
    std::unordered_map<uint64_t, std::shared_ptr<FdWatch>> watchesByGen_;
};

// Posts fn to loop and invokes it only if token is still alive when executed.
void postGuarded(EventLoop &loop, AliveToken token, EventLoop::Task fn);

} // namespace muzaiten::native
