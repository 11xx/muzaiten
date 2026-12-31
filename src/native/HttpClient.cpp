#include "native/HttpClient.h"

#include "native/NetAddr.h"
#include "native/ScopeGuard.h"
#include "native/Utf8.h"

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include <poll.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>

namespace muzaiten::native {

namespace {

void ensureCurlGlobalInit()
{
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, []() {
        ok = (::curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
    });
    if (!ok) {
        throw std::runtime_error("curl_global_init failed");
    }
}

bool isRedirectStatus(int code) noexcept
{
    return code == 301 || code == 302 || code == 303 || code == 307 || code == 308;
}

struct ParsedOrigin {
    std::string scheme;
    std::string host;
    int port = 0;
    bool valid = false;
};

ParsedOrigin parseOrigin(const std::string &url)
{
    ParsedOrigin out;
    CURLU *u = ::curl_url();
    if (u == nullptr) {
        return out;
    }
    const CURLUcode rc = ::curl_url_set(u, CURLUPART_URL, url.c_str(), 0);
    if (rc == CURLUE_OK) {
        char *scheme = nullptr;
        char *host = nullptr;
        char *port = nullptr;
        if (::curl_url_get(u, CURLUPART_SCHEME, &scheme, 0) == CURLUE_OK && scheme != nullptr) {
            out.scheme = toLowerAscii(scheme);
            ::curl_free(scheme);
        }
        if (::curl_url_get(u, CURLUPART_HOST, &host, 0) == CURLUE_OK && host != nullptr) {
            out.host = toLowerAscii(host);
            ::curl_free(host);
        }
        if (::curl_url_get(u, CURLUPART_PORT, &port, CURLU_DEFAULT_PORT) == CURLUE_OK && port != nullptr) {
            out.port = std::atoi(port);
            ::curl_free(port);
        }
        out.valid = !out.scheme.empty() && !out.host.empty() && out.port > 0;
    }
    ::curl_url_cleanup(u);
    return out;
}

bool sameOrigin(const ParsedOrigin &a, const ParsedOrigin &b) noexcept
{
    return a.valid && b.valid && a.scheme == b.scheme && a.host == b.host && a.port == b.port;
}

std::string resolveRedirectUrl(const std::string &baseUrl, const std::string &location)
{
    CURLU *u = ::curl_url();
    if (u == nullptr) {
        return {};
    }
    std::string resolved;
    if (::curl_url_set(u, CURLUPART_URL, baseUrl.c_str(), 0) == CURLUE_OK
        && ::curl_url_set(u, CURLUPART_URL, location.c_str(), 0) == CURLUE_OK) {
        char *full = nullptr;
        if (::curl_url_get(u, CURLUPART_URL, &full, 0) == CURLUE_OK && full != nullptr) {
            resolved.assign(full);
            ::curl_free(full);
        }
    }
    ::curl_url_cleanup(u);
    return resolved;
}

bool isSensitiveHeader(std::string_view name) noexcept
{
    return equalsIgnoreCaseAscii(name, "Authorization")
        || equalsIgnoreCaseAscii(name, "Proxy-Authorization")
        || equalsIgnoreCaseAscii(name, "Cookie");
}

bool isSensitiveQueryKey(std::string_view key) noexcept
{
    const std::string lower = toLowerAscii(key);
    static constexpr std::string_view kExactKeys[] = {
        "api_key",
        "apikey",
        "sk",
        "token",
        "access_token",
        "refresh_token",
        "id_token",
        "auth_token",
        "session_token",
        "sig",
        "api_sig",
        "signature",
        "key",
        "auth",
        "password",
        "passwd",
        "secret",
        "client_secret",
        "shared_secret",
        "session_key",
        "passphrase",
    };
    for (const auto k : kExactKeys) {
        if (lower == k) {
            return true;
        }
    }
    return false;
}

} // namespace

std::optional<std::string_view> findHttpHeader(
    const std::vector<HttpHeader> &headers, std::string_view name) noexcept
{
    for (const auto &h : headers) {
        if (equalsIgnoreCaseAscii(h.name, name)) {
            return std::string_view(h.value);
        }
    }
    return std::nullopt;
}

std::optional<std::string_view> HttpResponse::header(std::string_view name) const noexcept
{
    return findHttpHeader(headers, name);
}

std::string redactUrl(std::string_view url)
{
    if (url.empty()) {
        return {};
    }

    std::string out(url);

    // Redact userinfo in scheme://user:pass@host.
    const size_t schemeEnd = out.find("://");
    if (schemeEnd != std::string::npos) {
        const size_t authStart = schemeEnd + 3;
        const size_t authEnd = out.find_first_of("/?#", authStart);
        const size_t atPos = out.find('@', authStart);
        if (atPos != std::string::npos && (authEnd == std::string::npos || atPos < authEnd)) {
            const size_t colonPos = out.find(':', authStart);
            if (colonPos != std::string::npos && colonPos < atPos) {
                out.replace(colonPos + 1, atPos - (colonPos + 1), "[redacted]");
            } else {
                out.replace(authStart, atPos - authStart, "[redacted]");
            }
        }
    }

    // Redact sensitive query parameter values.
    const size_t qPos = out.find('?');
    if (qPos == std::string::npos) {
        return out;
    }
    const size_t fragPos = out.find('#', qPos + 1);
    const std::string_view prefix(out.data(), qPos + 1);
    const std::string_view query = (fragPos == std::string::npos)
        ? std::string_view(out).substr(qPos + 1)
        : std::string_view(out).substr(qPos + 1, fragPos - (qPos + 1));
    const std::string_view fragment = (fragPos == std::string::npos)
        ? std::string_view{}
        : std::string_view(out).substr(fragPos);

    std::string rebuilt;
    rebuilt.reserve(out.size());
    rebuilt.append(prefix);

    size_t pos = 0;
    bool first = true;
    while (pos <= query.size()) {
        const size_t amp = query.find('&', pos);
        const std::string_view pair = (amp == std::string_view::npos)
            ? query.substr(pos)
            : query.substr(pos, amp - pos);
        if (!first) {
            rebuilt.push_back('&');
        }
        first = false;

        const size_t eq = pair.find('=');
        if (eq != std::string_view::npos) {
            const std::string_view key = pair.substr(0, eq);
            if (isSensitiveQueryKey(key)) {
                rebuilt.append(key);
                rebuilt.append("=[redacted]");
            } else {
                rebuilt.append(pair);
            }
        } else {
            rebuilt.append(pair);
        }

        if (amp == std::string_view::npos) {
            break;
        }
        pos = amp + 1;
    }

    rebuilt.append(fragment);
    return rebuilt;
}

// ---------------------------------------------------------------------------
// HttpClient::Impl
// ---------------------------------------------------------------------------

struct HttpClient::Impl {
    struct Transfer {
        RequestId id = 0;
        HttpRequest request;
        std::string currentUrl;
        std::string currentMethod;
        std::vector<HttpHeader> currentHeaders;
        std::vector<uint8_t> currentBody;
        ParsedOrigin initialOrigin;
        int redirectCount = 0;

        bool streaming = false;
        HeadersCallback onHeaders;
        ChunkCallback onChunk;
        CompleteCallback onComplete;

        CURL *easy = nullptr;
        curl_slist *headerList = nullptr;
        char errorBuf[CURL_ERROR_SIZE]{};

        int statusCode = 0;
        std::vector<HttpHeader> responseHeaders;
        std::vector<uint8_t> responseBody;
        bool headersDispatched = false;
        bool suppressBodyForRedirect = false;
        bool paused = false;
        curl_socket_t readSocket = CURL_SOCKET_BAD;
        bool cancelled = false;
        bool bodyOverflow = false;
    };

    explicit Impl(EventLoop &loop)
        : loop_(loop)
    {
        ensureCurlGlobalInit();
        multi_ = ::curl_multi_init();
        if (multi_ == nullptr) {
            throw std::runtime_error("curl_multi_init failed");
        }
        ::curl_multi_setopt(multi_, CURLMOPT_SOCKETFUNCTION, &Impl::socketCallback);
        ::curl_multi_setopt(multi_, CURLMOPT_SOCKETDATA, this);
        ::curl_multi_setopt(multi_, CURLMOPT_TIMERFUNCTION, &Impl::timerCallback);
        ::curl_multi_setopt(multi_, CURLMOPT_TIMERDATA, this);
    }

    ~Impl()
    {
        alive_.invalidate();
        if (multiTimer_ != 0) {
            loop_.cancelTimer(multiTimer_);
            multiTimer_ = 0;
        }
        for (const int sock : trackedSockets_) {
            loop_.removeFd(sock);
        }
        trackedSockets_.clear();

        for (auto &[id, tr] : transfers_) {
            cleanupEasy(*tr);
        }
        transfers_.clear();
        activeCount_.store(0, std::memory_order_release);

        if (multi_ != nullptr) {
            ::curl_multi_cleanup(multi_);
            multi_ = nullptr;
        }
    }

    void cleanupEasy(Transfer &tr) noexcept
    {
        if (tr.easy != nullptr) {
            ::curl_multi_remove_handle(multi_, tr.easy);
            ::curl_easy_cleanup(tr.easy);
            tr.easy = nullptr;
        }
        if (tr.headerList != nullptr) {
            ::curl_slist_free_all(tr.headerList);
            tr.headerList = nullptr;
        }
    }

    bool prepareEasy(Transfer &tr, std::string &errOut)
    {
        cleanupEasy(tr);
        tr.statusCode = 0;
        tr.responseHeaders.clear();
        tr.responseBody.clear();
        tr.headersDispatched = false;
        tr.suppressBodyForRedirect = false;
        tr.paused = false;
        tr.readSocket = CURL_SOCKET_BAD;
        tr.bodyOverflow = false;
        tr.errorBuf[0] = '\0';

        const std::string host = parseOrigin(tr.currentUrl).host;
        if (host != "localhost" && !isLoopbackIp(host)) {
            if (tr.request.use == NetworkUse::Unstated) {
                errOut = "request refused: no reason stated for leaving this computer";
                return false;
            }
            NetworkActivity::record(tr.request.use, host, tr.currentBody.size());
        }

        CURL *eh = ::curl_easy_init();
        if (eh == nullptr) {
            errOut = "curl_easy_init failed";
            return false;
        }

        ::curl_easy_setopt(eh, CURLOPT_NOSIGNAL, 1L);
        ::curl_easy_setopt(eh, CURLOPT_PRIVATE, &tr);
        ::curl_easy_setopt(eh, CURLOPT_ERRORBUFFER, tr.errorBuf);
        ::curl_easy_setopt(eh, CURLOPT_URL, tr.currentUrl.c_str());
        ::curl_easy_setopt(eh, CURLOPT_PROTOCOLS_STR, "http,https");
        ::curl_easy_setopt(eh, CURLOPT_FOLLOWLOCATION, 0L);

        if (tr.request.connectTimeout.count() > 0) {
            ::curl_easy_setopt(eh, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(tr.request.connectTimeout.count()));
        }
        if (tr.request.timeout.count() > 0) {
            ::curl_easy_setopt(eh, CURLOPT_TIMEOUT_MS, static_cast<long>(tr.request.timeout.count()));
        }
        if (!tr.request.userAgent.empty()) {
            ::curl_easy_setopt(eh, CURLOPT_USERAGENT, tr.request.userAgent.c_str());
        }
        if (tr.request.bypassProxy) {
            ::curl_easy_setopt(eh, CURLOPT_PROXY, "");
        }
        if (tr.request.http1Only) {
            ::curl_easy_setopt(eh, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
        }
        if (tr.request.readBufferSize > 0) {
            const long clamped = static_cast<long>(std::clamp<size_t>(
                tr.request.readBufferSize, 1024, CURL_MAX_READ_SIZE));
            ::curl_easy_setopt(eh, CURLOPT_BUFFERSIZE, clamped);
        }

        if (equalsIgnoreCaseAscii(tr.currentMethod, "HEAD")) {
            ::curl_easy_setopt(eh, CURLOPT_NOBODY, 1L);
        } else if (equalsIgnoreCaseAscii(tr.currentMethod, "POST")) {
            ::curl_easy_setopt(eh, CURLOPT_POST, 1L);
            ::curl_easy_setopt(eh, CURLOPT_POSTFIELDS, tr.currentBody.empty() ? "" : reinterpret_cast<const char *>(tr.currentBody.data()));
            ::curl_easy_setopt(eh, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(tr.currentBody.size()));
        } else if (!equalsIgnoreCaseAscii(tr.currentMethod, "GET")) {
            ::curl_easy_setopt(eh, CURLOPT_CUSTOMREQUEST, tr.currentMethod.c_str());
            if (!tr.currentBody.empty()) {
                ::curl_easy_setopt(eh, CURLOPT_POSTFIELDS, reinterpret_cast<const char *>(tr.currentBody.data()));
                ::curl_easy_setopt(eh, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(tr.currentBody.size()));
            }
        }

        bool hasExpectHeader = false;
        for (const auto &h : tr.currentHeaders) {
            if (equalsIgnoreCaseAscii(h.name, "Expect")) {
                hasExpectHeader = true;
            }
            const std::string line = h.name + ": " + h.value;
            tr.headerList = ::curl_slist_append(tr.headerList, line.c_str());
        }
        if (!hasExpectHeader && !tr.currentBody.empty()) {
            // Avoid 1-second Expect: 100-continue stalls on simple servers.
            tr.headerList = ::curl_slist_append(tr.headerList, "Expect:");
        }
        if (tr.headerList != nullptr) {
            ::curl_easy_setopt(eh, CURLOPT_HTTPHEADER, tr.headerList);
        }

        ::curl_easy_setopt(eh, CURLOPT_HEADERFUNCTION, &Impl::headerCallback);
        ::curl_easy_setopt(eh, CURLOPT_HEADERDATA, &tr);
        ::curl_easy_setopt(eh, CURLOPT_WRITEFUNCTION, &Impl::writeCallback);
        ::curl_easy_setopt(eh, CURLOPT_WRITEDATA, &tr);

        const CURLMcode mrc = ::curl_multi_add_handle(multi_, eh);
        if (mrc != CURLM_OK) {
            ::curl_easy_cleanup(eh);
            if (tr.headerList != nullptr) {
                ::curl_slist_free_all(tr.headerList);
                tr.headerList = nullptr;
            }
            errOut = std::string("curl_multi_add_handle failed: ") + ::curl_multi_strerror(mrc);
            return false;
        }
        tr.easy = eh;
        return true;
    }

    RequestId enqueueTransfer(
        HttpRequest request,
        bool streaming,
        HeadersCallback onHeaders,
        ChunkCallback onChunk,
        CompleteCallback onComplete)
    {
        const RequestId id = nextId_.fetch_add(1, std::memory_order_relaxed);
        auto tr = std::make_unique<Transfer>();
        tr->id = id;
        tr->currentUrl = request.url;
        tr->currentMethod = request.method.empty() ? std::string("GET") : request.method;
        tr->currentHeaders = request.headers;
        tr->currentBody = request.body;
        tr->initialOrigin = parseOrigin(request.url);
        tr->request = std::move(request);
        tr->streaming = streaming;
        tr->onHeaders = std::move(onHeaders);
        tr->onChunk = std::move(onChunk);
        tr->onComplete = std::move(onComplete);

        auto startFn = [this, tr = std::move(tr)]() mutable {
            startTransferOnLoop(std::move(tr));
        };

        if (loop_.isOnLoopThread() && !inCurlCallback_) {
            startFn();
        } else {
            {
                std::scoped_lock lock(pendingMutex_);
                pendingStartIds_.insert(id);
            }
            postGuarded(loop_, alive_.token(), [this, id, startFn = std::move(startFn)]() mutable {
                bool noPendingLeft = false;
                {
                    std::scoped_lock lock(pendingMutex_);
                    pendingStartIds_.erase(id);
                    noPendingLeft = pendingStartIds_.empty();
                }
                startFn();
                if (noPendingLeft) {
                    earlyCancelled_.clear();
                }
            });
        }
        return id;
    }

    void startTransferOnLoop(std::unique_ptr<Transfer> tr)
    {
        const RequestId id = tr->id;
        if (earlyCancelled_.erase(id) > 0
            || (tr->request.beforeStart && !tr->request.beforeStart())) {
            HttpResponse resp;
            resp.effectiveUrl = tr->currentUrl;
            resp.cancelled = true;
            resp.error = "request cancelled";
            if (tr->onComplete) {
                postGuarded(loop_, alive_.token(),
                            [cb = std::move(tr->onComplete), resp = std::move(resp)]() mutable {
                                cb(std::move(resp));
                            });
            }
            return;
        }

        auto *raw = tr.get();
        transfers_.emplace(id, std::move(tr));
        activeCount_.store(transfers_.size(), std::memory_order_release);

        std::string err;
        if (!prepareEasy(*raw, err)) {
            HttpResponse resp;
            resp.effectiveUrl = raw->currentUrl;
            resp.error = std::move(err);
            finishTransfer(id, std::move(resp), true);
            return;
        }
    }

    void cancelOnLoop(RequestId id)
    {
        auto it = transfers_.find(id);
        if (it == transfers_.end()) {
            bool isPendingStart = false;
            {
                std::scoped_lock lock(pendingMutex_);
                isPendingStart = pendingStartIds_.contains(id);
            }
            if (isPendingStart) {
                earlyCancelled_.insert(id);
            }
            return;
        }
        Transfer &tr = *it->second;
        if (tr.cancelled) {
            return;
        }
        tr.cancelled = true;
        if (inCurlCallback_) {
            // Returning an abort from the active callback lets drainMultiInfo
            // clean up cleanly without re-entering libcurl.
            return;
        }
        HttpResponse resp;
        resp.statusCode = tr.statusCode;
        resp.effectiveUrl = tr.currentUrl;
        resp.headers = std::move(tr.responseHeaders);
        resp.cancelled = true;
        resp.error = "request cancelled";
        finishTransfer(id, std::move(resp), true);
    }

    void resumeOnLoop(RequestId id)
    {
        auto it = transfers_.find(id);
        if (it == transfers_.end()) {
            return;
        }
        Transfer &tr = *it->second;
        if (tr.cancelled || !tr.paused || tr.easy == nullptr) {
            return;
        }
        tr.paused = false;
        {
            ScopedValueRollback guard(inCurlCallback_, true);
            ::curl_easy_pause(tr.easy, CURLPAUSE_CONT);
        }

        int stillRunning = 0;
        {
            ScopedValueRollback guard(inCurlCallback_, true);
            ::curl_multi_socket_action(multi_, CURL_SOCKET_TIMEOUT, 0, &stillRunning);
        }
        drainMultiInfo();
    }

    void finishTransfer(RequestId id, HttpResponse response, bool deferCallback)
    {
        auto it = transfers_.find(id);
        if (it == transfers_.end()) {
            return;
        }
        auto tr = std::move(it->second);
        transfers_.erase(it);
        activeCount_.store(transfers_.size(), std::memory_order_release);
        cleanupEasy(*tr);

        auto onComplete = std::move(tr->onComplete);
        if (!onComplete) {
            return;
        }
        if (deferCallback) {
            postGuarded(loop_, alive_.token(),
                        [cb = std::move(onComplete), resp = std::move(response)]() mutable {
                            cb(std::move(resp));
                        });
        } else {
            onComplete(std::move(response));
        }
    }

    void drainMultiInfo()
    {
        for (;;) {
            int msgsLeft = 0;
            CURLMsg *msg = ::curl_multi_info_read(multi_, &msgsLeft);
            if (msg == nullptr) {
                break;
            }
            if (msg->msg != CURLMSG_DONE) {
                continue;
            }

            CURL *easy = msg->easy_handle;
            const CURLcode result = msg->data.result;
            Transfer *tr = nullptr;
            ::curl_easy_getinfo(easy, CURLINFO_PRIVATE, &tr);
            if (tr == nullptr) {
                continue;
            }
            const RequestId id = tr->id;
            if (!transfers_.contains(id)) {
                continue;
            }

            long responseCode = 0;
            ::curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &responseCode);
            if (responseCode > 0) {
                tr->statusCode = static_cast<int>(responseCode);
            }

            if (tr->cancelled) {
                HttpResponse resp;
                resp.statusCode = tr->statusCode;
                resp.effectiveUrl = tr->currentUrl;
                resp.headers = std::move(tr->responseHeaders);
                resp.cancelled = true;
                resp.error = "request cancelled";
                finishTransfer(id, std::move(resp), false);
                continue;
            }

            if (tr->bodyOverflow) {
                HttpResponse resp;
                resp.statusCode = tr->statusCode;
                resp.effectiveUrl = tr->currentUrl;
                resp.headers = std::move(tr->responseHeaders);
                resp.error = "response exceeded maxResponseBytes";
                finishTransfer(id, std::move(resp), false);
                continue;
            }

            if (result != CURLE_OK) {
                HttpResponse resp;
                resp.statusCode = tr->statusCode;
                resp.effectiveUrl = tr->currentUrl;
                resp.headers = std::move(tr->responseHeaders);
                resp.curlErrorCode = static_cast<int>(result);
                resp.timedOut = (result == CURLE_OPERATION_TIMEDOUT);
                if (tr->errorBuf[0] != '\0') {
                    resp.error = tr->errorBuf;
                } else {
                    resp.error = ::curl_easy_strerror(result);
                }
                finishTransfer(id, std::move(resp), false);
                continue;
            }

            // Check manual redirect handling.
            if (tr->request.redirectPolicy != RedirectPolicy::None && isRedirectStatus(tr->statusCode)) {
                std::string location;
                for (const auto &h : tr->responseHeaders) {
                    if (equalsIgnoreCaseAscii(h.name, "Location")) {
                        location = h.value;
                        break;
                    }
                }
                if (!location.empty()) {
                    if (handleRedirect(*tr, location)) {
                        continue;
                    }
                    // handleRedirect already finished transfer on policy error.
                    continue;
                }
            }

            // If streaming and headers were not yet dispatched (e.g., empty body), dispatch now.
            if (tr->streaming && !tr->headersDispatched && tr->onHeaders) {
                tr->headersDispatched = true;
                tr->onHeaders(tr->statusCode, tr->responseHeaders);
                if (!transfers_.contains(id) || tr->cancelled) {
                    if (transfers_.contains(id)) {
                        HttpResponse resp;
                        resp.statusCode = tr->statusCode;
                        resp.effectiveUrl = tr->currentUrl;
                        resp.cancelled = true;
                        resp.error = "request cancelled";
                        finishTransfer(id, std::move(resp), false);
                    }
                    continue;
                }
            }

            HttpResponse resp;
            resp.statusCode = tr->statusCode;
            resp.effectiveUrl = tr->currentUrl;
            resp.headers = std::move(tr->responseHeaders);
            if (!tr->streaming) {
                resp.body = std::move(tr->responseBody);
            }
            finishTransfer(id, std::move(resp), false);
        }
    }

    // Returns true if a redirect hop was started; false if the transfer was
    // terminated with an error.
    bool handleRedirect(Transfer &tr, const std::string &location)
    {
        const RequestId id = tr.id;
        auto failRedirect = [&](std::string reason) -> bool {
            HttpResponse resp;
            resp.statusCode = tr.statusCode;
            resp.effectiveUrl = tr.currentUrl;
            resp.headers = std::move(tr.responseHeaders);
            resp.error = std::move(reason);
            finishTransfer(id, std::move(resp), false);
            return false;
        };

        if (tr.redirectCount >= tr.request.maxRedirects) {
            return failRedirect("maximum redirect count exceeded");
        }

        const std::string targetUrl = resolveRedirectUrl(tr.currentUrl, location);
        if (targetUrl.empty()) {
            return failRedirect("invalid redirect Location URL");
        }

        const ParsedOrigin currentOrigin = parseOrigin(tr.currentUrl);
        const ParsedOrigin targetOrigin = parseOrigin(targetUrl);
        if (!targetOrigin.valid || (targetOrigin.scheme != "http" && targetOrigin.scheme != "https")) {
            return failRedirect("redirect blocked: disallowed scheme");
        }

        if (tr.request.redirectPolicy == RedirectPolicy::SameOrigin) {
            if (!sameOrigin(tr.initialOrigin, targetOrigin)) {
                return failRedirect("redirect blocked by SameOrigin policy");
            }
        } else if (tr.request.redirectPolicy == RedirectPolicy::Safe) {
            if (currentOrigin.scheme == "https" && targetOrigin.scheme != "https") {
                return failRedirect("redirect blocked: HTTPS downgrade to HTTP");
            }
            if (!sameOrigin(currentOrigin, targetOrigin)) {
                std::erase_if(tr.currentHeaders, [](const HttpHeader &h) {
                    return isSensitiveHeader(h.name);
                });
            }
        }

        // Convert method per RFC 9110: 303 always becomes GET; 301/302 convert POST to GET.
        if (tr.statusCode == 303
            || ((tr.statusCode == 301 || tr.statusCode == 302) && equalsIgnoreCaseAscii(tr.currentMethod, "POST"))) {
            tr.currentMethod = "GET";
            tr.currentBody.clear();
        }

        ++tr.redirectCount;
        tr.currentUrl = targetUrl;

        std::string err;
        if (!prepareEasy(tr, err)) {
            return failRedirect(std::move(err));
        }
        return true;
    }

    static int socketCallback(CURL *easy, curl_socket_t s, int what, void *userp, void *)
    {
        auto *self = static_cast<Impl *>(userp);
        const int fd = static_cast<int>(s);
        if (what == CURL_POLL_REMOVE) {
            if (self->trackedSockets_.erase(fd) > 0) {
                self->loop_.removeFd(fd);
            }
            return 0;
        }

        uint32_t events = 0;
        if (what == CURL_POLL_IN || what == CURL_POLL_INOUT) {
            events |= EPOLLIN;
            // Pausing removes the socket from the poll set. For a dedicated
            // HTTP/1 stream it still belongs to this transfer until completion.
            Transfer *tr = nullptr;
            ::curl_easy_getinfo(easy, CURLINFO_PRIVATE, &tr);
            if (tr != nullptr && tr->streaming && tr->request.http1Only) {
                tr->readSocket = s;
            }
        }
        if (what == CURL_POLL_OUT || what == CURL_POLL_INOUT) {
            events |= EPOLLOUT;
        }

        if (self->trackedSockets_.contains(fd)) {
            self->loop_.updateFd(fd, events);
        } else {
            const bool added = self->loop_.addFd(fd, events, [self, fd, tok = self->alive_.token()](uint32_t ev) {
                if (!tok.alive()) {
                    return;
                }
                self->onSocketReady(fd, ev);
            });
            if (added) {
                self->trackedSockets_.insert(fd);
            }
        }
        return 0;
    }

    static int timerCallback(CURLM *, long timeoutMs, void *userp)
    {
        auto *self = static_cast<Impl *>(userp);
        if (self->multiTimer_ != 0) {
            self->loop_.cancelTimer(self->multiTimer_);
            self->multiTimer_ = 0;
        }
        if (timeoutMs < 0) {
            return 0;
        }
        self->multiTimer_ = self->loop_.scheduleAfter(
            std::chrono::milliseconds(timeoutMs),
            [self, tok = self->alive_.token()]() {
                if (!tok.alive()) {
                    return;
                }
                self->multiTimer_ = 0;
                self->onMultiTimeout();
            });
        return 0;
    }

    void onSocketReady(int fd, uint32_t epollEvents)
    {
        int evBitmask = 0;
        if ((epollEvents & EPOLLIN) != 0) {
            evBitmask |= CURL_CSELECT_IN;
        }
        if ((epollEvents & EPOLLOUT) != 0) {
            evBitmask |= CURL_CSELECT_OUT;
        }
        if ((epollEvents & (EPOLLERR | EPOLLHUP)) != 0) {
            evBitmask |= CURL_CSELECT_ERR;
        }
        int stillRunning = 0;
        {
            ScopedValueRollback guard(inCurlCallback_, true);
            ::curl_multi_socket_action(multi_, static_cast<curl_socket_t>(fd), evBitmask, &stillRunning);
        }
        drainMultiInfo();
    }

    void onMultiTimeout()
    {
        int stillRunning = 0;
        {
            ScopedValueRollback guard(inCurlCallback_, true);
            ::curl_multi_socket_action(multi_, CURL_SOCKET_TIMEOUT, 0, &stillRunning);
        }
        drainMultiInfo();
    }

    static size_t headerCallback(char *buffer, size_t size, size_t nitems, void *userdata)
    {
        const size_t total = size * nitems;
        auto *tr = static_cast<Transfer *>(userdata);
        if (tr->cancelled) {
            return 0;
        }

        std::string_view line(buffer, total);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
            line.remove_suffix(1);
        }

        if (line.starts_with("HTTP/")) {
            // New HTTP response status line (e.g., after 100 Continue).
            tr->responseHeaders.clear();
            tr->statusCode = 0;
            const size_t sp = line.find(' ');
            if (sp != std::string_view::npos) {
                const std::string_view rest = trim(line.substr(sp + 1));
                int code = 0;
                for (size_t i = 0; i < rest.size() && i < 3; ++i) {
                    if (rest[i] >= '0' && rest[i] <= '9') {
                        code = code * 10 + (rest[i] - '0');
                    } else {
                        break;
                    }
                }
                tr->statusCode = code;
            }
            return total;
        }

        if (line.empty()) {
            // End of response header block.
            if (tr->statusCode >= 100 && tr->statusCode < 200) {
                return total;
            }
            bool hasLocation = false;
            for (const auto &h : tr->responseHeaders) {
                if (equalsIgnoreCaseAscii(h.name, "Location") && !h.value.empty()) {
                    hasLocation = true;
                    break;
                }
            }
            tr->suppressBodyForRedirect = (tr->request.redirectPolicy != RedirectPolicy::None)
                && isRedirectStatus(tr->statusCode)
                && hasLocation;

            if (tr->streaming && !tr->suppressBodyForRedirect && !tr->headersDispatched) {
                tr->headersDispatched = true;
                if (tr->onHeaders) {
                    tr->onHeaders(tr->statusCode, tr->responseHeaders);
                    if (tr->cancelled) {
                        return 0;
                    }
                }
            }
            return total;
        }

        const size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
            const std::string_view name = trim(line.substr(0, colon));
            const std::string_view value = trim(line.substr(colon + 1));
            if (!name.empty()) {
                tr->responseHeaders.push_back(HttpHeader{std::string(name), std::string(value)});
            }
        }
        return total;
    }

    static size_t writeCallback(char *ptr, size_t size, size_t nmemb, void *userdata)
    {
        const size_t total = size * nmemb;
        auto *tr = static_cast<Transfer *>(userdata);
        if (tr->cancelled) {
            return 0;
        }
        if (total == 0) {
            return 0;
        }
        if (tr->suppressBodyForRedirect) {
            return total;
        }

        const auto *bytes = reinterpret_cast<const uint8_t *>(ptr);
        if (!tr->streaming) {
            if (tr->request.maxResponseBytes > 0
                && tr->responseBody.size() + total > tr->request.maxResponseBytes) {
                tr->bodyOverflow = true;
                return 0;
            }
            tr->responseBody.insert(tr->responseBody.end(), bytes, bytes + total);
            return total;
        }

        if (tr->paused) {
            return CURL_WRITEFUNC_PAUSE;
        }

        if (!tr->headersDispatched) {
            tr->headersDispatched = true;
            if (tr->onHeaders) {
                tr->onHeaders(tr->statusCode, tr->responseHeaders);
                if (tr->cancelled) {
                    return 0;
                }
            }
        }

        if (tr->onChunk) {
            const ChunkAction action = tr->onChunk(std::span<const uint8_t>(bytes, total));
            if (tr->cancelled) {
                return 0;
            }
            if (action == ChunkAction::Pause) {
                // The caller already consumed this chunk; pause further reads
                // without asking libcurl to replay these bytes.
                tr->paused = true;
                ::curl_easy_pause(tr->easy, CURLPAUSE_RECV);
            }
        }
        return total;
    }

    EventLoop &loop_;
    AliveGuard alive_;
    CURLM *multi_ = nullptr;
    EventLoop::TimerId multiTimer_ = 0;
    std::unordered_set<int> trackedSockets_;
    std::unordered_map<RequestId, std::unique_ptr<Transfer>> transfers_;
    std::unordered_set<RequestId> earlyCancelled_;
    std::mutex pendingMutex_;
    std::unordered_set<RequestId> pendingStartIds_;
    std::atomic<RequestId> nextId_{1};
    std::atomic<size_t> activeCount_{0};
    bool inCurlCallback_ = false;
};

// ---------------------------------------------------------------------------
// HttpClient public methods
// ---------------------------------------------------------------------------

HttpClient::HttpClient(EventLoop &loop)
    : impl_(std::make_unique<Impl>(loop))
{
}

HttpClient::~HttpClient() = default;

HttpClient::RequestId HttpClient::send(HttpRequest request, CompleteCallback onComplete)
{
    return impl_->enqueueTransfer(std::move(request), false, {}, {}, std::move(onComplete));
}

HttpClient::RequestId HttpClient::sendStream(
    HttpRequest request,
    HeadersCallback onHeaders,
    ChunkCallback onChunk,
    CompleteCallback onComplete)
{
    return impl_->enqueueTransfer(
        std::move(request),
        true,
        std::move(onHeaders),
        std::move(onChunk),
        std::move(onComplete));
}

void HttpClient::resume(RequestId id)
{
    if (impl_->loop_.isOnLoopThread() && !impl_->inCurlCallback_) {
        impl_->resumeOnLoop(id);
    } else {
        postGuarded(impl_->loop_, impl_->alive_.token(), [this, id]() {
            impl_->resumeOnLoop(id);
        });
    }
}

HttpClient::PausedPeerStatus HttpClient::inspectPausedPeer(RequestId id) const noexcept
{
    PausedPeerStatus status;
    auto it = impl_->transfers_.find(id);
    if (it == impl_->transfers_.end()) {
        return status;
    }
    const auto &tr = *it->second;
    if (!tr.paused || tr.cancelled || tr.easy == nullptr) {
        return status;
    }
    status.paused = true;

    curl_socket_t sockfd = CURL_SOCKET_BAD;
    if (::curl_easy_getinfo(tr.easy, CURLINFO_ACTIVESOCKET, &sockfd) != CURLE_OK
        || sockfd == CURL_SOCKET_BAD) {
        // Some libcurl versions expose ACTIVESOCKET only after completion.
        sockfd = tr.readSocket;
        if (sockfd == CURL_SOCKET_BAD) {
            return status;
        }
    }

    pollfd pfd{};
    pfd.fd = static_cast<int>(sockfd);
    pfd.events = POLLRDHUP | POLLERR | POLLHUP;
    const int rc = ::poll(&pfd, 1, 0);
    if (rc > 0 && (pfd.revents & (POLLRDHUP | POLLERR | POLLHUP)) != 0) {
        status.peerClosed = true;
        int unread = 0;
        if (::ioctl(static_cast<int>(sockfd), FIONREAD, &unread) == 0 && unread >= 0) {
            status.unreadKernelBytes = static_cast<int64_t>(unread);
        }
    }
    return status;
}

void HttpClient::cancel(RequestId id)
{
    if (impl_->loop_.isOnLoopThread()) {
        impl_->cancelOnLoop(id);
    } else {
        postGuarded(impl_->loop_, impl_->alive_.token(), [this, id]() {
            impl_->cancelOnLoop(id);
        });
    }
}

size_t HttpClient::activeCount() const noexcept
{
    return impl_->activeCount_.load(std::memory_order_acquire);
}

} // namespace muzaiten::native
