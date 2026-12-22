#include "native/BackgroundHttpClient.h"

#include <pthread.h>

namespace muzaiten::native {

BackgroundHttpClient::BackgroundHttpClient(std::string threadName)
    : threadName_(std::move(threadName))
{
}

BackgroundHttpClient::~BackgroundHttpClient()
{
    shutdown();
}

bool BackgroundHttpClient::ensureStartedLocked(std::unique_lock<std::mutex> &lock)
{
    if (stopped_) {
        return false;
    }
    if (started_) {
        readyCv_.wait(lock, [this]() { return ready_ || stopped_; });
        return !stopped_ && client_ != nullptr;
    }

    started_ = true;
    const std::string name = threadName_.substr(0, 15);
    thread_ = std::jthread([this, name]() {
        if (!name.empty()) {
            ::pthread_setname_np(::pthread_self(), name.c_str());
        }

        EventLoop loop;
        HttpClient client(loop);
        bool shouldRun = false;
        {
            std::lock_guard guard(mutex_);
            loop_ = &loop;
            client_ = &client;
            ready_ = true;
            shouldRun = !stopped_;
            if (!shouldRun) {
                loop.quit();
            }
        }
        readyCv_.notify_all();

        if (shouldRun) {
            loop.run();
        }

        {
            std::lock_guard guard(mutex_);
            stopped_ = true;
            loop_ = nullptr;
            client_ = nullptr;
        }
    });

    readyCv_.wait(lock, [this]() { return ready_ || stopped_; });
    return !stopped_ && client_ != nullptr;
}

BackgroundHttpClient::RequestId BackgroundHttpClient::send(HttpRequest request, CompleteCallback onComplete)
{
    std::unique_lock lock(mutex_);
    if (!ensureStartedLocked(lock)) {
        return 0;
    }
    return client_->send(std::move(request), std::move(onComplete));
}

void BackgroundHttpClient::cancel(RequestId id)
{
    if (id == 0) {
        return;
    }
    std::lock_guard lock(mutex_);
    if (stopped_ || client_ == nullptr) {
        return;
    }
    client_->cancel(id);
}

void BackgroundHttpClient::shutdown()
{
    std::jthread toJoin;
    {
        std::lock_guard lock(mutex_);
        if (stopped_ && !thread_.joinable()) {
            return;
        }
        stopped_ = true;
        if (loop_ != nullptr) {
            loop_->quit();
        }
        readyCv_.notify_all();
        if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) {
            toJoin = std::move(thread_);
        }
    }
    if (toJoin.joinable()) {
        toJoin.join();
    }
}

size_t BackgroundHttpClient::activeCount() const noexcept
{
    std::lock_guard lock(mutex_);
    if (stopped_ || client_ == nullptr) {
        return 0;
    }
    return client_->activeCount();
}

} // namespace muzaiten::native
