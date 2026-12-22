#pragma once

#include "native/HttpClient.h"

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <string>
#include <thread>

namespace muzaiten::native {

// Owns a dedicated lazily-started background thread running an EventLoop and
// HttpClient. Safe to call send(), cancel(), and shutdown() from any thread;
// completion callbacks execute on the background HTTP thread so callers should
// marshal results back to their owning thread as needed.
class BackgroundHttpClient {
public:
    using RequestId = HttpClient::RequestId;
    using CompleteCallback = HttpClient::CompleteCallback;

    explicit BackgroundHttpClient(std::string threadName = "mzt-http");
    ~BackgroundHttpClient();

    BackgroundHttpClient(const BackgroundHttpClient &) = delete;
    BackgroundHttpClient &operator=(const BackgroundHttpClient &) = delete;
    BackgroundHttpClient(BackgroundHttpClient &&) = delete;
    BackgroundHttpClient &operator=(BackgroundHttpClient &&) = delete;

    // Submits a buffered HTTP request on the background EventLoop.
    // Returns 0 if the client has already been shut down.
    RequestId send(HttpRequest request, CompleteCallback onComplete);

    // Cancels an in-flight request. No-op if not started or already finished.
    void cancel(RequestId id);

    // Stops the background EventLoop, cancels in-flight transfers, and joins
    // the worker thread. Idempotent.
    void shutdown();

    [[nodiscard]] size_t activeCount() const noexcept;

private:
    bool ensureStartedLocked(std::unique_lock<std::mutex> &lock);

    std::string threadName_;
    mutable std::mutex mutex_;
    std::condition_variable readyCv_;
    bool started_ = false;
    bool ready_ = false;
    bool stopped_ = false;
    EventLoop *loop_ = nullptr;
    HttpClient *client_ = nullptr;
    std::jthread thread_;
};

} // namespace muzaiten::native
