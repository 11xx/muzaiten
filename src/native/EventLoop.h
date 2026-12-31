#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <source_location>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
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

    [[nodiscard]] bool isEmpty() const noexcept
    {
        return state_ == nullptr;
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return state_ != nullptr;
    }

    [[nodiscard]] const void *identity() const noexcept
    {
        return state_.get();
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
    using FallbackProvider = EventLoop *(*)();
    // The place in the source a callback was handed to the loop.
    using Origin = std::source_location;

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

    [[nodiscard]] bool quitRequested() const noexcept
    {
        return quitRequested_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool isRunning() const noexcept
    {
        return runningCount_.load(std::memory_order_acquire) > 0;
    }

    [[nodiscard]] bool isOnLoopThread() const noexcept;

    // Returns the current number of entries in the internal timer min-heap.
    [[nodiscard]] size_t timerHeapSize() const;

    // Returns the underlying epoll file descriptor for external polling
    // (for example, bridging into another outer event loop).
    [[nodiscard]] int pollFd() const noexcept { return epollFd_; }

    // Returns milliseconds until the next due timer, 0 if a timer is already
    // due, or -1 if no timers are scheduled.
    [[nodiscard]] int nextTimeoutMs() const;

    // Returns the EventLoop active on the current thread (inside run()/runOnce()
    // or an active EventLoopScope), or nullptr if none is bound.
    [[nodiscard]] static EventLoop *current() noexcept;

    // Registers an optional process-wide fallback provider consulted by
    // requireCurrent() when no EventLoop is directly bound on the calling
    // thread (used by test harnesses to lazily bridge an external event loop).
    static void setFallbackProvider(FallbackProvider fn) noexcept;

    // Returns the current thread's EventLoop, consulting the registered
    // fallback provider if needed. Throws std::logic_error if none is available.
    [[nodiscard]] static EventLoop &requireCurrent();

    // Posts a callback onto the loop thread. Safe to call from any thread.
    void post(Task task, Origin origin = Origin::current());

    // Schedules a one-shot timer. Safe to call from any thread.
    TimerId scheduleAfter(Duration delay, Task callback, Origin origin = Origin::current());

    // Schedules a repeating timer. Safe to call from any thread.
    TimerId scheduleEvery(Duration interval, Task callback, Origin origin = Origin::current());

    // Cancels an active one-shot or repeating timer. Safe to call from any
    // thread, including from inside the timer's own callback.
    bool cancelTimer(TimerId id);

    // Registers, updates, or removes an epoll watch for fd.
    // Removal is safe even when invoked from inside an FD callback.
    bool addFd(int fd, uint32_t events, FdCallback callback, Origin origin = Origin::current());
    bool updateFd(int fd, uint32_t events);
    bool removeFd(int fd);

    void wakeup() noexcept;

    // Logs every callback that keeps the loop from its other work for at least
    // limit, with its origin. Zero turns it off. Call it before the loop runs
    // or on the loop's thread. name says which loop it is.
    void logSlowCallbacks(Duration limit, std::string name);

    // Names what the running callback does, for the log line above. Loop thread
    // only. The name is forgotten when the callback returns.
    void describeCallback(std::string_view what);

private:
    struct PostedTask {
        Task task;
        Origin origin;
    };

    template <typename Callback>
    void dispatch(const Origin &origin, Callback &&callback)
    {
        if (slowLimit_ <= Duration::zero()) {
            callback();
            return;
        }
        // A callback may run the loop again, so the outer name has to survive.
        const std::string outer = std::exchange(callbackDetail_, {});
        const auto began = Clock::now();
        callback();
        const auto took = Clock::now() - began;
        if (took >= slowLimit_) {
            reportSlowCallback(origin, std::chrono::duration_cast<Duration>(took));
        }
        callbackDetail_ = outer;
    }
    void reportSlowCallback(const Origin &origin, Duration took) const;

    struct TimerEntry {
        TimerId id = 0;
        Clock::time_point due{};
        Duration interval{0};
        bool repeating = false;
        std::atomic<bool> cancelled{false};
        Task callback;
        Origin origin;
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
        std::atomic<bool> removed{false};
        FdCallback callback;
        Origin origin;
    };

    void writeWakeupFd() noexcept;
    void drainWakeupFd() noexcept;
    bool drainPostedTasks();
    bool drainDueTimers();
    void maybeCompactTimerHeapLocked();
    int computePollTimeoutMs(int callerTimeoutMs, bool alreadyDidWork);
    TimerId scheduleTimerImpl(Duration delay, Duration interval, bool repeating, Task callback, Origin origin);

    int epollFd_ = -1;
    int wakeupFd_ = -1;

    std::atomic<int> ownerTid_{0};
    std::atomic<int> runningCount_{0};
    std::atomic<bool> quitRequested_{false};
    std::atomic<bool> wakeupPending_{false};

    Duration slowLimit_{0};
    std::string loopName_;
    std::string callbackDetail_;

    std::mutex postMutex_;
    std::deque<PostedTask> postQueue_;

    mutable std::mutex timerMutex_;
    TimerId nextTimerId_ = 1;
    uint64_t nextTimerSeq_ = 1;
    mutable size_t cancelledTimers_ = 0;
    std::unordered_map<TimerId, std::shared_ptr<TimerEntry>> timers_;
    mutable std::priority_queue<TimerHeapItem, std::vector<TimerHeapItem>, TimerHeapCompare> timerHeap_;

    std::mutex fdMutex_;
    uint64_t nextFdGeneration_ = 1;
    std::unordered_map<int, std::shared_ptr<FdWatch>> fdWatches_;
    std::unordered_map<uint64_t, std::shared_ptr<FdWatch>> watchesByGen_;
};

// RAII scope binding EventLoop::current() on the current thread.
class EventLoopScope {
public:
    explicit EventLoopScope(EventLoop *loop) noexcept;
    ~EventLoopScope();

    EventLoopScope(const EventLoopScope &) = delete;
    EventLoopScope &operator=(const EventLoopScope &) = delete;
    EventLoopScope(EventLoopScope &&) = delete;
    EventLoopScope &operator=(EventLoopScope &&) = delete;

private:
    EventLoop *prev_ = nullptr;
};

// RAII move-only timer bound to an EventLoop (or EventLoop::current() when
// started). Automatically cancels its scheduled timer on destruction.
class NativeTimer {
public:
    NativeTimer();
    explicit NativeTimer(EventLoop &loop);
    ~NativeTimer();

    NativeTimer(const NativeTimer &) = delete;
    NativeTimer &operator=(const NativeTimer &) = delete;
    NativeTimer(NativeTimer &&other) noexcept;
    NativeTimer &operator=(NativeTimer &&other) noexcept;

    void setLoop(EventLoop *loop);
    void setSingleShot(bool singleShot);
    [[nodiscard]] bool isSingleShot() const noexcept;

    void setInterval(int ms);
    [[nodiscard]] int interval() const noexcept;

    void onTimeout(std::function<void()> callback, EventLoop::Origin origin = EventLoop::Origin::current());

    void start();
    void start(int ms);
    void stop();

    [[nodiscard]] bool isActive() const noexcept;
    [[nodiscard]] int remainingTime() const noexcept;

private:
    struct State {
        EventLoop *explicitLoop = nullptr;
        EventLoop *activeLoop = nullptr;
        EventLoop::TimerId timerId = 0;
        uint64_t generation = 0;
        EventLoop::Clock::time_point due{};
        int intervalMs = 0;
        bool singleShot = false;
        bool active = false;
        std::function<void()> callback;
        EventLoop::Origin origin;
    };

    void ensureState();

    std::shared_ptr<State> state_;
};

// Posts fn to loop and invokes it only if token is still alive when executed.
void postGuarded(EventLoop &loop, AliveToken token, EventLoop::Task fn,
                 EventLoop::Origin origin = EventLoop::Origin::current());

} // namespace muzaiten::native
