#pragma once

#include "core/StreamRepresentation.h"
#include "playback/StreamByteBuffer.h"
#include "playback/StreamWatermarks.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

using GstElement = struct _GstElement;

enum class StreamFetcherMode {
    Host,
    GStreamer
};

// Default stream buffer capacity budget per active network stream (in MiB).
inline constexpr int kDefaultStreamBufferMb = 16;

// Selects between the host stream fetcher and the GStreamer HTTP source.
// Precedence: MUZAITEN_STREAM_FETCHER env var -> profile setting -> default.
StreamFetcherMode defaultStreamFetcherMode();
StreamFetcherMode resolveStreamFetcherMode(std::string_view settingOverride = {});
std::int64_t resolveStreamBufferBytes(int profileStreamBufferMb = kDefaultStreamBufferMb);

enum class StreamContinuationState {
    Idle,
    Opening,
    Active,
    PausedAtHighWatermark,
    Stalled,
    Rejected,
    Completed,
    Failed
};

struct NetworkStreamRequest {
    std::string url;
    std::string deliveryKind;
    StreamRepresentation representation;
    std::string codec;
    int bitrateKbps = 0;
    int sampleRateHz = 0;
    int bitDepth = 0;
    int channels = 0;
    std::int64_t durationMs = 0;
    std::int64_t expiresAtMs = 0;
    std::uint64_t timingAttempt = 0;
    std::int64_t bufferCapacityBytes = static_cast<std::int64_t>(kDefaultStreamBufferMb) * 1024 * 1024;
    int continuationStallTimeoutMs = 2500;
    bool allowSequentialForwardSkip = false;
    std::string initialOpeningBytes;
    bool prefetchWholeTrack = false;

    // Optional hooks supplied by the owner (never carry secrets or URLs in logs).
    std::function<std::int64_t()> clock;
    std::function<bool()> mayContinue;
    std::function<void(const char *stage, bool ok)> timingHook;
    std::function<void(bool ok, const char *reason)> headersHook;
    std::function<void()> firstBufferHook;
    std::function<void(StreamContinuationState)> continuationStateChanged;
    std::function<void(bool terminal)> continuationStalled;
    std::function<void(const std::string &reason)> continuationRejected;
    std::function<void()> readFinished;
    std::function<void(const std::string &message)> fatalError;
};

struct HostStreamStats {
    std::int64_t capacityBytes = 0;
    std::int64_t storedBytes = 0;
    std::int64_t bufferedAheadBytes = 0;
    std::int64_t retainedBehindBytes = 0;
    std::int64_t windowStart = 0;
    std::int64_t windowEnd = 0;
    std::int64_t readOffset = 0;
    std::int64_t totalBytesReceived = 0;
    double bytesPerSecond = 0.0;
    double bufferedSeconds = 0.0;
    double lowWatermarkSec = 0.0;
    double highWatermarkSec = 0.0;
    double jitterSec = 0.0;
    bool eof = false;
    bool pausedAtHighWatermark = false;
    int rangeRequestsSent = 0;
    int inBufferSeeks = 0;
    int rangeSeeks = 0;
    int underruns = 0;
    StreamContinuationState continuationState = StreamContinuationState::Idle;
};

class HostStreamFetcher;

// Shared state for a single active network stream open. Safe to hold across the
// runtime thread, the fetcher worker thread, and GStreamer streaming threads.
class HostStreamSession final : public std::enable_shared_from_this<HostStreamSession> {
public:
    struct WorkerBridge;

    HostStreamSession(std::shared_ptr<WorkerBridge> bridge, NetworkStreamRequest request);
    ~HostStreamSession();

    HostStreamSession(const HostStreamSession &) = delete;
    HostStreamSession &operator=(const HostStreamSession &) = delete;

    // Validates URL, loopback/direct policy, and expiry without touching the network.
    static bool validateUrlPolicy(std::string &url, std::string_view deliveryKind);

    struct RuntimeHooks {
        std::uint64_t timingAttempt = 0;
        int continuationStallTimeoutMs = 2500;
        std::function<bool()> mayContinue;
        std::function<void(const char *stage, bool ok)> timingHook;
        std::function<void(bool ok, const char *reason)> headersHook;
        std::function<void()> firstBufferHook;
        std::function<void(bool terminal)> continuationStalled;
        std::function<void(const std::string &reason)> continuationRejected;
        std::function<void(const std::string &message)> fatalError;
    };

    void attachAppsrc(GstElement *appsrc);
    void detachAppsrc();
    bool attachedTo(const GstElement *source) const;
    void cancel();
    void rebindRuntimeHooks(RuntimeHooks hooks);

    void observeDurationMs(std::int64_t durationMs);
    void observeBitrateBps(double bytesPerSec);
    void observeDecoderProgress(std::int64_t positionMs);
    void setAllowSequentialForwardSkip(bool allow);
    void setSeekInFlight(bool inFlight);
    bool consumeSequentialSeekRejected();
    bool isSequential() const { return m_request.representation.mode == StreamRepresentation::Mode::Sequential; }
    StreamRepresentation::Mode representationMode() const { return m_request.representation.mode; }
    bool isTimeBuffered(std::int64_t targetMs, std::int64_t currentPositionMs = -1) const;
    bool hasOpeningBuffered() const;
    bool canRewindToStart() const;
    bool rewindToStartForReattach(std::string_view cachedOpening = {});
    std::int64_t totalBytesReceived() const;
    std::string lastFailureCode() const;
    bool isCancelled() const { return m_cancelled.load(std::memory_order_acquire); }
    bool readerOpen() const { return m_readerOpen.load(std::memory_order_acquire); }
    // The whole rest of the stream has arrived, and the worker holds the part that
    // the paused buffer has no room for yet. No reader is needed to continue.
    bool restReceived() const { return m_restReceived.load(std::memory_order_acquire); }
    std::uint64_t seekGeneration() const { return m_seekGeneration.load(std::memory_order_acquire); }
    std::uint64_t eosSeekGeneration() const { return m_eosSeekGeneration.load(std::memory_order_acquire); }

    StreamContinuationState continuationState() const;
    HostStreamStats stats() const;
    std::string snapshotOpening(std::int64_t maxBytes) const;

    // Direct test/consumer accessors (also usable without GStreamer).
    std::string readBytes(std::int64_t maxBytes, std::int64_t *outOffset = nullptr);
    bool requestSeek(std::int64_t offset);

private:
    friend class HostStreamFetcher;

    struct WorkerContext;

    static std::int64_t monotonicMs();
    std::int64_t currentWallMs() const;
    bool isExpired() const;
    bool mayContinueNow() const;
    void emitTimingStage(const char *stage, bool ok);
    void emitHeadersHook(bool ok, const char *reason = nullptr);
    void emitFirstBufferHook();
    void notifyContinuationStalled(bool terminal);
    bool notifyContinuationRejected(const std::string &reason);
    void notifyFatalError(const std::string &message);
    bool setContinuationStateLocked(StreamContinuationState state);
    void notifyContinuationState(StreamContinuationState state) const;
    void notifyReadFinishedOnce();
    void updateAppsrcSize(std::int64_t totalBytes);
    void pushToAppsrc();
    void postAppsrcError(bool policyViolation, const char *message);
    void failSession(bool policyViolation, const std::string &hostMessage);

    // GStreamer appsrc callbacks (streaming thread).
    static void onAppsrcNeedData(void *appSrc, unsigned int length, void *userData);
    static void onAppsrcEnoughData(void *appSrc, void *userData);
    static int onAppsrcSeekData(void *appSrc, unsigned long long offset, void *userData);
    static void destroyCallbackRef(void *userData);

    std::shared_ptr<WorkerBridge> m_bridge;
    NetworkStreamRequest m_request;
    std::atomic<bool> m_cancelled{false};
    std::atomic<bool> m_readFinishedNotified{false};
    std::atomic<bool> m_readerOpen{false};
    std::atomic<bool> m_restReceived{false};
    std::atomic<std::uint64_t> m_seekGeneration{1};
    std::atomic<std::uint64_t> m_eosSeekGeneration{0};

    mutable std::mutex m_mutex;
    StreamByteBuffer m_buffer;
    StreamWatermarks m_watermarks;
    StreamContinuationState m_continuationState = StreamContinuationState::Idle;
    bool m_headersReceived = false;
    bool m_firstByteReceived = false;
    bool m_firstBufferPushed = false;
    bool m_lowWatermarkMarked = false;
    bool m_continuationStallMarkedForCurrentHold = false;
    bool m_continuationTerminalNotified = false;
    bool m_waitingForInitialBytes = true;
    bool m_reopeningForSeek = false;
    bool m_pausedAtHighWatermark = false;
    bool m_appsrcNeedsData = false;
    bool m_eosPushed = false;
    bool m_fatalError = false;
    bool m_fatalPolicyViolation = false;
    std::string m_fatalMessage;
    std::string m_lastFailureCode;
    bool m_rejected = false;
    bool m_allowSequentialForwardSkip = false;
    bool m_seekInFlight = false;
    bool m_sequentialSeekRejected = false;
    std::int64_t m_forwardSkipTarget = -1;
    std::uint64_t m_streamEpoch = 0;
    std::int64_t m_streamWriteOffset = 0;
    std::int64_t m_expectedStartOffset = 0;
    std::int64_t m_declaredResponseTotal = -1;
    std::int64_t m_totalBytesReceived = 0;
    std::int64_t m_lastNetworkActivityMs = 0;
    std::int64_t m_lastRetryOffset = -1;
    int m_rangeRetriesAtOffset = 0;
    int m_rangeRequestsSent = 0;
    int m_inBufferSeeks = 0;
    int m_rangeSeeks = 0;
    int m_underruns = 0;
    bool m_hasReadAnyBodyBytes = false;
    bool m_sniffChecked = false;
    std::string m_sniffPrefix;

    mutable std::mutex m_appsrcMutex;
    GstElement *m_appsrc = nullptr;
    unsigned long m_srcPadProbeId = 0;
    bool m_pushInProgress = false;
    bool m_pushRequested = false;

    // Owned and touched strictly on the HostStreamFetcher worker thread.
    std::unique_ptr<WorkerContext> m_workerCtx;
};

// Owns a dedicated worker thread running a native EventLoop and libcurl
// HttpClient so stream fetching and buffering run completely off the desktop
// and playback runtime threads.
class HostStreamFetcher final {
public:
    HostStreamFetcher();
    ~HostStreamFetcher();

    HostStreamFetcher(const HostStreamFetcher &) = delete;
    HostStreamFetcher &operator=(const HostStreamFetcher &) = delete;

    std::shared_ptr<HostStreamSession> open(NetworkStreamRequest request);
    void cancelAll();

private:
    friend class HostStreamSession;
    class Worker;

    void ensureWorkerStarted();

    std::shared_ptr<HostStreamSession::WorkerBridge> m_bridge;
    std::weak_ptr<HostStreamSession> m_activeSession;
};
