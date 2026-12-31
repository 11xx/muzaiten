#pragma once

#include "native/EventLoop.h"
#include "native/NetworkActivity.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::native {

struct HttpHeader {
    std::string name;
    std::string value;
};

enum class RedirectPolicy {
    None,
    SameOrigin,
    Safe
};

enum class ChunkAction {
    Continue,
    Pause
};

struct HttpRequest {
    std::string method = "GET";
    std::string url;
    // Why this request leaves the computer. Required except for loopback.
    NetworkUse use = NetworkUse::Unstated;
    std::vector<HttpHeader> headers;
    std::vector<uint8_t> body;
    std::chrono::milliseconds connectTimeout{10000};
    std::chrono::milliseconds timeout{30000};
    RedirectPolicy redirectPolicy = RedirectPolicy::Safe;
    int maxRedirects = 5;
    std::string userAgent;
    // Maximum response body size for buffered send(). 0 disables the limit.
    size_t maxResponseBytes = 16 * 1024 * 1024;
    // Preferred libcurl receive buffer size in bytes (0 = libcurl default).
    size_t readBufferSize = 0;
    // When true, disables proxy env vars (http_proxy/https_proxy/ALL_PROXY).
    bool bypassProxy = false;
    // When true, forces HTTP/1.1 instead of negotiating HTTP/2.
    bool http1Only = false;
    // Optional gate checked on the EventLoop thread immediately before opening
    // the transfer. Returning false aborts with cancelled=true.
    std::function<bool()> beforeStart;
};

struct HttpResponse {
    int statusCode = 0;
    std::string effectiveUrl;
    std::vector<HttpHeader> headers;
    std::vector<uint8_t> body;
    std::string error;
    int curlErrorCode = 0;
    bool cancelled = false;
    bool timedOut = false;

    [[nodiscard]] bool transportOk() const noexcept
    {
        return error.empty() && !cancelled && !timedOut;
    }

    [[nodiscard]] bool ok() const noexcept
    {
        return transportOk() && statusCode >= 200 && statusCode < 300;
    }

    [[nodiscard]] std::optional<std::string_view> header(std::string_view name) const noexcept;

    [[nodiscard]] std::string_view bodyAsStringView() const noexcept
    {
        return body.empty()
            ? std::string_view{}
            : std::string_view(reinterpret_cast<const char *>(body.data()), body.size());
    }
};

// Async libcurl multi-handle HTTP client driven directly by an EventLoop.
// Supports buffered requests, streaming requests with backpressure
// pause/resume, redirect policies, timeouts, and thread-safe cancellation.
class HttpClient {
public:
    using RequestId = uint64_t;
    using HeadersCallback = std::move_only_function<void(int statusCode, const std::vector<HttpHeader> &headers)>;
    using ChunkCallback = std::move_only_function<ChunkAction(std::span<const uint8_t> chunk)>;
    using CompleteCallback = std::move_only_function<void(HttpResponse response)>;

    explicit HttpClient(EventLoop &loop);
    ~HttpClient();

    HttpClient(const HttpClient &) = delete;
    HttpClient &operator=(const HttpClient &) = delete;
    HttpClient(HttpClient &&) = delete;
    HttpClient &operator=(HttpClient &&) = delete;

    // Sends a buffered HTTP request. Safe to call from any thread; callbacks
    // always run on the EventLoop thread.
    RequestId send(HttpRequest request, CompleteCallback onComplete);

    // Sends a streaming HTTP request. onChunk may return ChunkAction::Pause
    // after consuming the chunk to apply TCP backpressure until resume(id)
    // is called.
    RequestId sendStream(
        HttpRequest request,
        HeadersCallback onHeaders,
        ChunkCallback onChunk,
        CompleteCallback onComplete);

    struct PausedPeerStatus {
        bool paused = false;
        bool peerClosed = false;
        int64_t unreadKernelBytes = -1;
    };

    // Resumes a paused streaming request. Safe to call from any thread.
    void resume(RequestId id);

    // Must be called on the EventLoop thread. Inspects the active socket of a
    // paused streaming transfer to detect peer half-close/reset and unread
    // bytes still sitting in the kernel receive buffer.
    [[nodiscard]] PausedPeerStatus inspectPausedPeer(RequestId id) const noexcept;

    // Cancels an in-flight request and delivers onComplete with cancelled=true.
    // Safe to call from any thread, including from inside stream callbacks.
    void cancel(RequestId id);

    [[nodiscard]] size_t activeCount() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Case-insensitive ASCII lookup for a header in a header list.
[[nodiscard]] std::optional<std::string_view> findHttpHeader(
    const std::vector<HttpHeader> &headers, std::string_view name) noexcept;

// Redacts URL userinfo credentials and sensitive query parameter values
// (api_key, sk, token, sig, key, auth, password, secret, and common variants).
[[nodiscard]] std::string redactUrl(std::string_view url);

} // namespace muzaiten::native
