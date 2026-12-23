#include "native/ThreadPool.h"

#include "native/Log.h"

#include <algorithm>
#include <exception>
#include <pthread.h>

namespace muzaiten::native {

namespace {

size_t defaultWorkerCount() noexcept
{
    const unsigned int hw = std::thread::hardware_concurrency();
    const size_t count = (hw == 0) ? 4u : static_cast<size_t>(hw);
    return std::clamp<size_t>(count, 2, 8);
}

void setCurrentThreadName(const std::string &prefix, size_t index) noexcept
{
    std::string name = prefix + "-" + std::to_string(index);
    // Linux pthread_setname_np accepts up to 15 characters plus null terminator.
    if (name.size() > 15) {
        name.resize(15);
    }
    ::pthread_setname_np(::pthread_self(), name.c_str());
}

} // namespace

ThreadPool::ThreadPool(size_t workerCount, std::string namePrefix)
    : namePrefix_(std::move(namePrefix))
{
    const size_t count = (workerCount == 0) ? defaultWorkerCount() : workerCount;
    workers_.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        workers_.emplace_back([this, i](std::stop_token) { workerMain(i); });
    }
    workerCount_.store(workers_.size(), std::memory_order_release);
}

ThreadPool::~ThreadPool()
{
    shutdown(true);
}

ThreadPool &ThreadPool::global()
{
    static ThreadPool instance(0, "mzt-pool");
    return instance;
}

void ThreadPool::shutdown(bool drainPending)
{
    std::vector<std::jthread> toJoin;
    {
        std::scoped_lock lock(mutex_);
        if (!stopping_) {
            stopping_ = true;
            drainPending_ = drainPending;
            if (!drainPending_) {
                queue_.clear();
            }
        } else if (!drainPending && drainPending_) {
            drainPending_ = false;
            queue_.clear();
        }
        toJoin.swap(workers_);
        workerCount_.store(0, std::memory_order_release);
    }
    cv_.notify_all();

    const auto selfId = std::this_thread::get_id();
    for (auto &w : toJoin) {
        if (!w.joinable()) {
            continue;
        }
        if (w.get_id() == selfId) {
            w.detach();
        } else {
            w.join();
        }
    }
}

size_t ThreadPool::pendingCount() const
{
    std::scoped_lock lock(mutex_);
    return queue_.size();
}

size_t ThreadPool::activeCount() const
{
    std::scoped_lock lock(mutex_);
    return inFlight_;
}

void ThreadPool::waitForIdle()
{
    std::unique_lock lock(mutex_);
    idleCv_.wait(lock, [this]() { return queue_.empty() && inFlight_ == 0; });
}

bool ThreadPool::submitDetached(Task task)
{
    return enqueue(std::move(task));
}

bool ThreadPool::enqueue(Task task)
{
    if (!task) {
        return false;
    }
    {
        std::scoped_lock lock(mutex_);
        if (stopping_) {
            return false;
        }
        queue_.push_back(std::move(task));
    }
    cv_.notify_one();
    return true;
}

void ThreadPool::workerMain(size_t index)
{
    setCurrentThreadName(namePrefix_, index);

    for (;;) {
        Task task;
        {
            std::unique_lock lock(mutex_);
            cv_.wait(lock, [this]() { return stopping_ || !queue_.empty(); });
            if (stopping_ && (!drainPending_ || queue_.empty())) {
                return;
            }
            if (queue_.empty()) {
                continue;
            }
            task = std::move(queue_.front());
            queue_.pop_front();
            ++inFlight_;
        }

        struct InFlightGuard {
            ThreadPool *self;
            ~InFlightGuard()
            {
                std::scoped_lock lock(self->mutex_);
                --self->inFlight_;
                if (self->inFlight_ == 0 && self->queue_.empty()) {
                    self->idleCv_.notify_all();
                }
            }
        } guard{this};

        if (task) {
            try {
                task();
            } catch (const std::exception &e) {
                logErrorf("ThreadPool worker caught unhandled exception: %s", e.what());
            } catch (...) {
                logError("ThreadPool worker caught unknown unhandled exception");
            }
        }
    }
}

} // namespace muzaiten::native
