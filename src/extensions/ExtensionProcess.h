#pragma once

#include "extensions/ExtensionManifest.h"
#include "native/EventLoop.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class ExtensionDiagnostics {
public:
    void append(std::string line)
    {
        bytes += line.size() + 1;
        lines.push_back(std::move(line));
        while (lines.size() > 200 || bytes > 65536) {
            bytes -= lines.front().size() + 1;
            lines.erase(lines.begin());
        }
    }
    const std::vector<std::string> &entries() const { return lines; }

private:
    std::vector<std::string> lines;
    std::size_t bytes = 0;
};

class ExtensionProcess final {
public:
    struct Incoming {
        explicit Incoming(std::int64_t deadlineMs);
        bool active() const;
        std::int64_t remainingMs() const;
        void retire();
        std::function<void()> onRetired; // process thread only
    private:
        std::atomic<bool> canceled = false;
        std::int64_t deadline;
    };
    using IncomingReply = std::function<void(muzaiten::native::Json, std::string)>;
    using Reply = std::function<void(Async::Result<muzaiten::native::Json>)>;
    ExtensionProcess(ExtensionManifest manifest, std::string data, std::string state, std::string cache,
                     std::shared_ptr<ExtensionDiagnostics> diagnostics = std::make_shared<ExtensionDiagnostics>(),
                     muzaiten::native::Json effectiveSettings = muzaiten::native::Json::object(),
                     muzaiten::native::EventLoop *loop = nullptr);
    ~ExtensionProcess();

    ExtensionProcess(const ExtensionProcess &) = delete;
    ExtensionProcess &operator=(const ExtensionProcess &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }
    const muzaiten::native::Json &effectiveSettings() const { return m_effectiveSettings; }
    static std::string publicReason(const std::string &value);
    static std::string requestError(const std::string &method, const muzaiten::native::Json &error,
                                    const std::optional<ExtensionConnectionRef> &scope = std::nullopt);
    bool start();
    bool ready() const { return m_ready; }
    bool stopping() const { return m_stopping; }
    bool running() const;
    bool idle() const;
    void request(Async::RequestId id, std::string method, muzaiten::native::Json params, int timeoutMs, Reply done,
                 std::uint64_t timingAttempt = 0, bool speculativeCleanup = false);
    void cancel(Async::RequestId id);
    void retireConnection(const ExtensionConnectionRef &connection);
    bool sendEvent(std::int64_t sequence, const muzaiten::native::Json &data);
    void stop();
    bool waitForReadyRead(int timeoutMs);
    std::function<void()> becameReady;
    std::function<void(std::string, std::optional<ExtensionConnectionRef>, std::string)> accountReply;
    std::function<void(std::string, bool)> stopped;
    std::function<std::size_t()> speculativeLeaseCount;
    std::function<void(std::int64_t)> acknowledged;
    std::function<void(std::string, muzaiten::native::Json)> notified;
    std::function<void(std::string, muzaiten::native::Json, std::shared_ptr<Incoming>, IncomingReply)> requested;
    std::function<void(const std::string &leaseId, const std::string &occurrence,
                       const std::optional<ExtensionConnectionRef> &scope, bool speculative)> releaseAbandonedLease;
private:
    struct Pending {
        Async::RequestId caller = 0;
        std::string method;
        muzaiten::native::Json params = muzaiten::native::Json::object();
        std::int64_t deadline = 0;
        bool sent = false;
        Reply done;
        std::uint64_t timingAttempt = 0;
        int priorityTier = 1;
    };
    struct DeferredRequest {
        Async::RequestId caller = 0;
        std::string method;
        muzaiten::native::Json params = muzaiten::native::Json::object();
        std::int64_t deadline = 0;
        Reply done;
    };
    struct OutputLimits {
        std::size_t line;
        std::size_t buffered;
    };
    struct RunState;
    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    ExtensionManifest m_manifest;
    std::string m_data, m_state, m_cache;
    muzaiten::native::Json m_effectiveSettings = muzaiten::native::Json::object();
    std::shared_ptr<RunState> m_runState;
    std::uint64_t m_runGeneration = 0;
    bool m_running = false;
    muzaiten::native::NativeTimer m_timer;
    std::string m_input;
    std::size_t m_inputOffset = 0;
    std::uint64_t m_timingRun = 0;
    std::string m_stderrLine;
    bool m_dropStderrLine = false;
    std::shared_ptr<ExtensionDiagnostics> m_diagnostics;
    void readTimingOutput(std::string_view bytes);
    void drainPendingStdout();
    void handleStdoutChunk(std::string chunk);
    OutputLimits outputLimits() const;
    void handleProcessExited();
    std::unordered_map<std::int64_t, Pending> m_pending;
    std::deque<DeferredRequest> m_deferredResourceConsumed;
    std::unordered_set<std::int64_t> m_speculativeWire;
    std::unordered_map<std::int64_t, std::shared_ptr<Incoming>> m_incoming;
    std::unordered_set<std::int64_t> m_sensitiveIncoming;
    std::unordered_map<std::int64_t, std::int64_t> m_incomingRetired;
    std::int64_t m_lastIncoming = 0;
    std::unordered_map<std::int64_t, std::int64_t> m_tombstones;
    std::unordered_map<std::int64_t, std::int64_t> m_cancelOutstanding;
    std::unordered_set<std::int64_t> m_canceledBulk;
    std::unordered_map<std::int64_t, muzaiten::native::Json> m_abandonedMedia;
    std::int64_t m_nextId = 0, m_helloDeadline = 0;
    std::int64_t m_processGroupId = 0;
    std::int64_t m_logWindowStart = 0;
    int m_logFrameCount = 0;
    bool m_ready = false, m_stopping = false, m_failureReported = false;
    bool m_readScheduled = false;
    bool send(const muzaiten::native::Json &message, std::uint64_t timingAttempt = 0, bool sensitive = false);
    void killProcessGroup();
    void readOutput();
    void receive(const muzaiten::native::Json &message, std::size_t lineBytes);
    void tick();
    void fail(const std::string &code);
    void finish(std::int64_t wireId, Async::Status status, muzaiten::native::Json value, std::string code,
                std::string reason = {}, std::optional<std::int64_t> retryAfterMs = std::nullopt);
    void terminate(std::int64_t id, Async::Status status, const std::string &code);
    void releaseAbandonedMedia(const muzaiten::native::Json &params, const muzaiten::native::Json &value);
    void finishIncoming(std::int64_t id, muzaiten::native::Json value, std::string code);
    void clearIncoming();
    void receiveRequest(const muzaiten::native::Json &message);
    void dispatch();
    bool hasActiveForegroundPlayback() const;
    std::size_t inFlightResourceConsumedCount() const;
    void flushDeferredResourceConsumed();
    void failDeferredResourceConsumed(Async::Status status, const std::string &code);
    void diagnostic(const std::string &code);
};
