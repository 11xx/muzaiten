#include "native/EventLoop.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

namespace muzaiten::native {

namespace {

constexpr int kMaxEpollEvents = 64;
constexpr uint64_t kWakeupToken = 0;

thread_local EventLoop *tCurrentEventLoop = nullptr;
std::atomic<EventLoop::FallbackProvider> gFallbackProvider{nullptr};

int currentTid() noexcept
{
    return static_cast<int>(::gettid());
}

} // namespace

EventLoop *EventLoop::current() noexcept
{
    return tCurrentEventLoop;
}

void EventLoop::setFallbackProvider(FallbackProvider fn) noexcept
{
    gFallbackProvider.store(fn, std::memory_order_release);
}

EventLoop &EventLoop::requireCurrent()
{
    if (auto *cur = tCurrentEventLoop) {
        return *cur;
    }
    if (auto fn = gFallbackProvider.load(std::memory_order_acquire)) {
        if (auto *fb = fn()) {
            return *fb;
        }
    }
    throw std::logic_error("muzaiten::native::EventLoop::requireCurrent(): no EventLoop bound on this thread");
}

EventLoopScope::EventLoopScope(EventLoop *loop) noexcept
    : prev_(tCurrentEventLoop)
{
    tCurrentEventLoop = loop;
}

EventLoopScope::~EventLoopScope()
{
    tCurrentEventLoop = prev_;
}

EventLoop::EventLoop()
    : ownerTid_(currentTid())
{
    epollFd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epollFd_ < 0) {
        throw std::runtime_error(std::string("epoll_create1 failed: ") + std::strerror(errno));
    }

    wakeupFd_ = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wakeupFd_ < 0) {
        const int err = errno;
        ::close(epollFd_);
        epollFd_ = -1;
        throw std::runtime_error(std::string("eventfd failed: ") + std::strerror(err));
    }

    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.u64 = kWakeupToken;
    if (::epoll_ctl(epollFd_, EPOLL_CTL_ADD, wakeupFd_, &ev) != 0) {
        const int err = errno;
        ::close(wakeupFd_);
        ::close(epollFd_);
        wakeupFd_ = -1;
        epollFd_ = -1;
        throw std::runtime_error(std::string("epoll_ctl(ADD wakeupFd) failed: ") + std::strerror(err));
    }
}

EventLoop::~EventLoop()
{
    if (wakeupFd_ >= 0) {
        ::close(wakeupFd_);
        wakeupFd_ = -1;
    }
    if (epollFd_ >= 0) {
        ::close(epollFd_);
        epollFd_ = -1;
    }
}

bool EventLoop::isOnLoopThread() const noexcept
{
    return ownerTid_.load(std::memory_order_acquire) == currentTid();
}

void EventLoop::wakeup() noexcept
{
    if (wakeupFd_ < 0) {
        return;
    }
    const uint64_t one = 1;
    for (;;) {
        const ssize_t rc = ::write(wakeupFd_, &one, sizeof(one));
        if (rc == static_cast<ssize_t>(sizeof(one))) {
            return;
        }
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        // EAGAIN means the eventfd counter is already saturated and readable.
        return;
    }
}

void EventLoop::drainWakeupFd() noexcept
{
    if (wakeupFd_ < 0) {
        return;
    }
    uint64_t value = 0;
    for (;;) {
        const ssize_t rc = ::read(wakeupFd_, &value, sizeof(value));
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        if (rc <= 0) {
            break;
        }
    }
}

void EventLoop::post(Task task)
{
    if (!task) {
        return;
    }
    {
        std::scoped_lock lock(postMutex_);
        postQueue_.push_back(std::move(task));
    }
    wakeup();
}

EventLoop::TimerId EventLoop::scheduleAfter(Duration delay, Task callback)
{
    if (!callback) {
        return 0;
    }
    const Duration clamped = std::max(delay, Duration{0});
    return scheduleTimerImpl(clamped, Duration{0}, false, std::move(callback));
}

EventLoop::TimerId EventLoop::scheduleEvery(Duration interval, Task callback)
{
    if (!callback) {
        return 0;
    }
    const Duration clamped = std::max(interval, Duration{1});
    return scheduleTimerImpl(clamped, clamped, true, std::move(callback));
}

EventLoop::TimerId EventLoop::scheduleTimerImpl(Duration delay, Duration interval, bool repeating, Task callback)
{
    const auto due = Clock::now() + delay;
    TimerId id = 0;
    {
        std::scoped_lock lock(timerMutex_);
        id = nextTimerId_++;
        auto entry = std::make_shared<TimerEntry>();
        entry->id = id;
        entry->due = due;
        entry->interval = interval;
        entry->repeating = repeating;
        entry->callback = std::move(callback);
        timers_.emplace(id, std::move(entry));
        timerHeap_.push(TimerHeapItem{due, id, nextTimerSeq_++});
    }
    wakeup();
    return id;
}

bool EventLoop::cancelTimer(TimerId id)
{
    if (id == 0) {
        return false;
    }
    std::scoped_lock lock(timerMutex_);
    auto it = timers_.find(id);
    if (it == timers_.end()) {
        return false;
    }
    it->second->cancelled = true;
    timers_.erase(it);
    return true;
}

bool EventLoop::addFd(int fd, uint32_t events, FdCallback callback)
{
    if (fd < 0 || !callback) {
        return false;
    }
    std::scoped_lock lock(fdMutex_);
    if (fdWatches_.contains(fd)) {
        return false;
    }

    const uint64_t generation = nextFdGeneration_++;
    epoll_event ev{};
    ev.events = events;
    ev.data.u64 = generation;
    if (::epoll_ctl(epollFd_, EPOLL_CTL_ADD, fd, &ev) != 0) {
        return false;
    }

    auto watch = std::make_shared<FdWatch>();
    watch->fd = fd;
    watch->events = events;
    watch->generation = generation;
    watch->callback = std::move(callback);
    fdWatches_.emplace(fd, watch);
    watchesByGen_.emplace(generation, std::move(watch));
    return true;
}

bool EventLoop::updateFd(int fd, uint32_t events)
{
    if (fd < 0) {
        return false;
    }
    std::scoped_lock lock(fdMutex_);
    auto it = fdWatches_.find(fd);
    if (it == fdWatches_.end() || it->second->removed) {
        return false;
    }

    epoll_event ev{};
    ev.events = events;
    ev.data.u64 = it->second->generation;
    if (::epoll_ctl(epollFd_, EPOLL_CTL_MOD, fd, &ev) != 0) {
        return false;
    }
    it->second->events = events;
    return true;
}

bool EventLoop::removeFd(int fd)
{
    if (fd < 0) {
        return false;
    }
    std::shared_ptr<FdWatch> removed;
    {
        std::scoped_lock lock(fdMutex_);
        auto it = fdWatches_.find(fd);
        if (it == fdWatches_.end()) {
            return false;
        }
        removed = std::move(it->second);
        removed->removed = true;
        fdWatches_.erase(it);
        watchesByGen_.erase(removed->generation);
        // Best-effort removal: the caller may already have closed fd.
        ::epoll_ctl(epollFd_, EPOLL_CTL_DEL, fd, nullptr);
    }
    return true;
}

void EventLoop::quit()
{
    quitRequested_.store(true, std::memory_order_release);
    wakeup();
}

bool EventLoop::drainPostedTasks()
{
    std::deque<Task> batch;
    {
        std::scoped_lock lock(postMutex_);
        if (postQueue_.empty()) {
            return false;
        }
        batch.swap(postQueue_);
    }

    bool didWork = false;
    for (auto &task : batch) {
        if (task) {
            didWork = true;
            task();
        }
        if (quitRequested_.load(std::memory_order_acquire)) {
            break;
        }
    }
    return didWork;
}

bool EventLoop::drainDueTimers()
{
    const auto now = Clock::now();
    std::vector<std::shared_ptr<TimerEntry>> dueEntries;

    {
        std::scoped_lock lock(timerMutex_);
        while (!timerHeap_.empty()) {
            const auto &top = timerHeap_.top();
            auto it = timers_.find(top.id);
            if (it == timers_.end() || it->second->cancelled) {
                timerHeap_.pop();
                continue;
            }
            if (top.due != it->second->due) {
                // Stale heap entry.
                timerHeap_.pop();
                continue;
            }
            if (top.due > now) {
                break;
            }
            auto entry = it->second;
            timerHeap_.pop();
            if (!entry->repeating) {
                timers_.erase(it);
            }
            dueEntries.push_back(std::move(entry));
        }
    }

    if (dueEntries.empty()) {
        return false;
    }

    for (auto &entry : dueEntries) {
        if (!entry->cancelled && entry->callback) {
            entry->callback();
        }
        if (entry->repeating) {
            std::scoped_lock lock(timerMutex_);
            if (!entry->cancelled && timers_.contains(entry->id)) {
                const auto after = Clock::now();
                auto nextDue = entry->due + entry->interval;
                if (nextDue <= after) {
                    nextDue = after + entry->interval;
                }
                entry->due = nextDue;
                timerHeap_.push(TimerHeapItem{nextDue, entry->id, nextTimerSeq_++});
            }
        }
        if (quitRequested_.load(std::memory_order_acquire)) {
            break;
        }
    }
    return true;
}

int EventLoop::nextTimeoutMs() const
{
    std::scoped_lock lock(timerMutex_);
    while (!timerHeap_.empty()) {
        const auto &top = timerHeap_.top();
        auto it = timers_.find(top.id);
        if (it == timers_.end() || it->second->cancelled || top.due != it->second->due) {
            timerHeap_.pop();
            continue;
        }
        const auto now = Clock::now();
        if (top.due <= now) {
            return 0;
        }
        const auto diffNs = std::chrono::duration_cast<std::chrono::nanoseconds>(top.due - now).count();
        const int64_t diffMs = (diffNs + 999'999) / 1'000'000;
        const int64_t clamped = std::min<int64_t>(diffMs, std::numeric_limits<int>::max());
        return static_cast<int>(std::max<int64_t>(1, clamped));
    }
    return -1;
}

int EventLoop::computePollTimeoutMs(int callerTimeoutMs, bool alreadyDidWork)
{
    if (alreadyDidWork || quitRequested_.load(std::memory_order_acquire)) {
        return 0;
    }

    {
        std::scoped_lock lock(postMutex_);
        if (!postQueue_.empty()) {
            return 0;
        }
    }

    const int timerWaitMs = nextTimeoutMs();
    if (callerTimeoutMs < 0) {
        return timerWaitMs;
    }
    if (timerWaitMs < 0) {
        return callerTimeoutMs;
    }
    return std::min(callerTimeoutMs, timerWaitMs);
}

bool EventLoop::runOnce(int timeoutMs)
{
    EventLoopScope loopScope(this);
    const int prevTid = ownerTid_.exchange(currentTid(), std::memory_order_acq_rel);
    runningCount_.fetch_add(1, std::memory_order_acq_rel);

    struct ScopeExit {
        EventLoop *self;
        int prevTid;
        ~ScopeExit()
        {
            if (self->runningCount_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                self->ownerTid_.store(prevTid, std::memory_order_release);
            }
        }
    } guard{this, prevTid};

    bool didWork = false;
    didWork = drainPostedTasks() || didWork;
    if (!quitRequested_.load(std::memory_order_acquire)) {
        didWork = drainDueTimers() || didWork;
    }

    const int pollTimeout = computePollTimeoutMs(timeoutMs, didWork);
    epoll_event events[kMaxEpollEvents];

    int ready = 0;
    const auto deadline = (pollTimeout > 0)
        ? (Clock::now() + std::chrono::milliseconds(pollTimeout))
        : Clock::time_point{};

    for (;;) {
        int waitMs = pollTimeout;
        if (pollTimeout > 0) {
            const auto now = Clock::now();
            if (now >= deadline) {
                waitMs = 0;
            } else {
                const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
                waitMs = static_cast<int>(std::max<int64_t>(1, rem));
            }
        }
        ready = ::epoll_wait(epollFd_, events, kMaxEpollEvents, waitMs);
        if (ready >= 0) {
            break;
        }
        if (errno == EINTR) {
            if (quitRequested_.load(std::memory_order_acquire)) {
                ready = 0;
                break;
            }
            continue;
        }
        ready = 0;
        break;
    }

    for (int i = 0; i < ready; ++i) {
        const uint64_t token = events[i].data.u64;
        if (token == kWakeupToken) {
            drainWakeupFd();
            continue;
        }

        std::shared_ptr<FdWatch> watch;
        {
            std::scoped_lock lock(fdMutex_);
            auto it = watchesByGen_.find(token);
            if (it != watchesByGen_.end() && !it->second->removed) {
                watch = it->second;
            }
        }

        if (watch != nullptr && !watch->removed && watch->callback) {
            didWork = true;
            watch->callback(events[i].events);
        }
        if (quitRequested_.load(std::memory_order_acquire)) {
            break;
        }
    }

    if (!quitRequested_.load(std::memory_order_acquire)) {
        didWork = drainPostedTasks() || didWork;
    }
    if (!quitRequested_.load(std::memory_order_acquire)) {
        didWork = drainDueTimers() || didWork;
    }

    return didWork;
}

void EventLoop::run()
{
    EventLoopScope loopScope(this);
    const int prevTid = ownerTid_.exchange(currentTid(), std::memory_order_acq_rel);
    runningCount_.fetch_add(1, std::memory_order_acq_rel);

    struct ScopeExit {
        EventLoop *self;
        int prevTid;
        ~ScopeExit()
        {
            self->quitRequested_.store(false, std::memory_order_release);
            if (self->runningCount_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                self->ownerTid_.store(prevTid, std::memory_order_release);
            }
        }
    } guard{this, prevTid};

    while (!quitRequested_.load(std::memory_order_acquire)) {
        runOnce(-1);
    }
}

NativeTimer::NativeTimer()
    : state_(std::make_shared<State>())
{
}

NativeTimer::NativeTimer(EventLoop &loop)
    : state_(std::make_shared<State>())
{
    state_->explicitLoop = &loop;
}

NativeTimer::~NativeTimer()
{
    stop();
}

NativeTimer::NativeTimer(NativeTimer &&other) noexcept
    : state_(std::move(other.state_))
{
}

NativeTimer &NativeTimer::operator=(NativeTimer &&other) noexcept
{
    if (this != &other) {
        stop();
        state_ = std::move(other.state_);
    }
    return *this;
}

void NativeTimer::ensureState()
{
    if (state_ == nullptr) {
        state_ = std::make_shared<State>();
    }
}

void NativeTimer::setLoop(EventLoop *loop)
{
    ensureState();
    stop();
    state_->explicitLoop = loop;
}

void NativeTimer::setSingleShot(bool singleShot)
{
    ensureState();
    state_->singleShot = singleShot;
}

bool NativeTimer::isSingleShot() const noexcept
{
    return state_ != nullptr && state_->singleShot;
}

void NativeTimer::setInterval(int ms)
{
    ensureState();
    state_->intervalMs = std::max(0, ms);
}

int NativeTimer::interval() const noexcept
{
    return state_ != nullptr ? state_->intervalMs : 0;
}

void NativeTimer::onTimeout(std::function<void()> callback)
{
    ensureState();
    state_->callback = std::move(callback);
}

void NativeTimer::start(int ms)
{
    setInterval(ms);
    start();
}

void NativeTimer::start()
{
    ensureState();
    stop();

    EventLoop *loop = state_->explicitLoop != nullptr ? state_->explicitLoop : EventLoop::current();
    if (loop == nullptr) {
        if (auto fn = gFallbackProvider.load(std::memory_order_acquire)) {
            loop = fn();
        }
    }
    if (loop == nullptr) {
        return;
    }

    const uint64_t gen = ++state_->generation;
    state_->activeLoop = loop;
    state_->active = true;

    std::weak_ptr<State> weakState = state_;
    auto fire = [weakState, gen]() {
        auto st = weakState.lock();
        if (st == nullptr || !st->active || st->generation != gen) {
            return;
        }
        if (st->singleShot) {
            st->active = false;
            st->timerId = 0;
            st->activeLoop = nullptr;
        } else {
            st->due = EventLoop::Clock::now() + EventLoop::Duration(std::max(0, st->intervalMs));
        }
        if (auto cb = st->callback) {
            cb();
        }
    };

    const auto dur = EventLoop::Duration(std::max(0, state_->intervalMs));
    state_->due = EventLoop::Clock::now() + dur;
    if (state_->singleShot) {
        state_->timerId = loop->scheduleAfter(dur, std::move(fire));
    } else {
        state_->timerId = loop->scheduleEvery(dur, std::move(fire));
    }
    if (state_->timerId == 0) {
        state_->active = false;
        state_->activeLoop = nullptr;
    }
}

void NativeTimer::stop()
{
    if (state_ == nullptr) {
        return;
    }
    ++state_->generation;
    if (state_->active && state_->activeLoop != nullptr && state_->timerId != 0) {
        state_->activeLoop->cancelTimer(state_->timerId);
    }
    state_->active = false;
    state_->timerId = 0;
    state_->activeLoop = nullptr;
}

bool NativeTimer::isActive() const noexcept
{
    return state_ != nullptr && state_->active;
}

int NativeTimer::remainingTime() const noexcept
{
    if (!isActive()) {
        return -1;
    }
    const auto now = EventLoop::Clock::now();
    if (state_->due <= now) {
        return 0;
    }
    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(state_->due - now).count();
    return static_cast<int>(std::min<int64_t>(rem, std::numeric_limits<int>::max()));
}

void postGuarded(EventLoop &loop, AliveToken token, EventLoop::Task fn)
{
    if (!token.alive() || !fn) {
        return;
    }
    loop.post([token = std::move(token), fn = std::move(fn)]() mutable {
        if (token.alive()) {
            fn();
        }
    });
}

} // namespace muzaiten::native
