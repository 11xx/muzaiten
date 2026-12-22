#pragma once

#include "core/StreamRepresentation.h"
#include "playback/StreamByteBuffer.h"
#include "playback/StreamWatermarks.h"

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QUrl>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>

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
StreamFetcherMode resolveStreamFetcherMode(const QString &settingOverride = {});
qint64 resolveStreamBufferBytes(int profileStreamBufferMb = kDefaultStreamBufferMb);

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
    QUrl url;
    QString deliveryKind;
    StreamRepresentation representation;
    QString codec;
    int bitrateKbps = 0;
    int sampleRateHz = 0;
    int bitDepth = 0;
    int channels = 0;
    qint64 durationMs = 0;
    qint64 expiresAtMs = 0;
    quint64 timingAttempt = 0;
    qint64 bufferCapacityBytes = static_cast<qint64>(kDefaultStreamBufferMb) * 1024 * 1024;
    int continuationStallTimeoutMs = 2500;
    bool allowSequentialForwardSkip = false;
    QByteArray initialOpeningBytes;
    bool prefetchWholeTrack = false;

    // Optional hooks supplied by the owner (never carry secrets or URLs in logs).
    std::function<qint64()> clock;
    std::function<bool()> mayContinue;
    std::function<void(const char *stage, bool ok)> timingHook;
    std::function<void(bool ok, const char *reason)> headersHook;
    std::function<void()> firstBufferHook;
    std::function<void(StreamContinuationState)> continuationStateChanged;
    std::function<void(bool terminal)> continuationStalled;
    std::function<void(const QString &reason)> continuationRejected;
    std::function<void()> readFinished;
    std::function<void(const QString &message)> fatalError;
};

struct HostStreamStats {
    qint64 capacityBytes = 0;
    qint64 storedBytes = 0;
    qint64 bufferedAheadBytes = 0;
    qint64 retainedBehindBytes = 0;
    qint64 windowStart = 0;
    qint64 windowEnd = 0;
    qint64 readOffset = 0;
    qint64 totalBytesReceived = 0;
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
    static bool validateUrlPolicy(QUrl &url, const QString &deliveryKind);

    struct RuntimeHooks {
        quint64 timingAttempt = 0;
        int continuationStallTimeoutMs = 2500;
        std::function<bool()> mayContinue;
        std::function<void(const char *stage, bool ok)> timingHook;
        std::function<void(bool ok, const char *reason)> headersHook;
        std::function<void()> firstBufferHook;
        std::function<void(bool terminal)> continuationStalled;
        std::function<void(const QString &reason)> continuationRejected;
        std::function<void(const QString &message)> fatalError;
    };

    void attachAppsrc(GstElement *appsrc);
    void detachAppsrc();
    void cancel();
    void rebindRuntimeHooks(RuntimeHooks hooks);

    void observeDurationMs(qint64 durationMs);
    void observeBitrateBps(double bytesPerSec);
    void observeDecoderProgress(qint64 positionMs);
    void setAllowSequentialForwardSkip(bool allow);
    void setSeekInFlight(bool inFlight);
    bool consumeSequentialSeekRejected();
    bool isSequential() const { return m_request.representation.mode == StreamRepresentation::Mode::Sequential; }
    StreamRepresentation::Mode representationMode() const { return m_request.representation.mode; }
    bool isTimeBuffered(qint64 targetMs, qint64 currentPositionMs = -1) const;
    bool hasOpeningBuffered() const;
    bool canRewindToStart() const;
    bool rewindToStartForReattach(const QByteArray &cachedOpening = {});
    qint64 totalBytesReceived() const;
    QString lastFailureCode() const;
    bool isCancelled() const { return m_cancelled.load(std::memory_order_acquire); }
    bool readerOpen() const { return m_readerOpen.load(std::memory_order_acquire); }
    quint64 seekGeneration() const { return m_seekGeneration.load(std::memory_order_acquire); }
    quint64 eosSeekGeneration() const { return m_eosSeekGeneration.load(std::memory_order_acquire); }

    StreamContinuationState continuationState() const;
    HostStreamStats stats() const;
    QByteArray snapshotOpening(qint64 maxBytes) const;

    // Direct test/consumer accessors (also usable without GStreamer).
    QByteArray readBytes(qint64 maxBytes, qint64 *outOffset = nullptr);
    bool requestSeek(qint64 offset);

private:
    friend class HostStreamFetcher;

    struct WorkerContext;

    static qint64 monotonicMs();
    qint64 currentWallMs() const;
    bool isExpired() const;
    bool mayContinueNow() const;
    void emitTimingStage(const char *stage, bool ok);
    void emitHeadersHook(bool ok, const char *reason = nullptr);
    void emitFirstBufferHook();
    void notifyContinuationStalled(bool terminal);
    bool notifyContinuationRejected(const QString &reason);
    void notifyFatalError(const QString &message);
    bool setContinuationStateLocked(StreamContinuationState state);
    void notifyContinuationState(StreamContinuationState state) const;
    void notifyReadFinishedOnce();
    void updateAppsrcSize(qint64 totalBytes);
    void pushToAppsrc();
    void postAppsrcError(bool policyViolation, const char *message);
    void failSession(bool policyViolation, const QString &hostMessage);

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
    std::atomic<quint64> m_seekGeneration{1};
    std::atomic<quint64> m_eosSeekGeneration{0};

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
    QString m_fatalMessage;
    QString m_lastFailureCode;
    bool m_rejected = false;
    bool m_allowSequentialForwardSkip = false;
    bool m_seekInFlight = false;
    bool m_sequentialSeekRejected = false;
    qint64 m_forwardSkipTarget = -1;
    quint64 m_streamEpoch = 0;
    qint64 m_streamWriteOffset = 0;
    qint64 m_expectedStartOffset = 0;
    qint64 m_declaredResponseTotal = -1;
    qint64 m_totalBytesReceived = 0;
    qint64 m_lastNetworkActivityMs = 0;
    qint64 m_lastRetryOffset = -1;
    int m_rangeRetriesAtOffset = 0;
    int m_rangeRequestsSent = 0;
    int m_inBufferSeeks = 0;
    int m_rangeSeeks = 0;
    int m_underruns = 0;
    bool m_hasReadAnyBodyBytes = false;
    bool m_sniffChecked = false;
    QByteArray m_sniffPrefix;

    std::mutex m_appsrcMutex;
    GstElement *m_appsrc = nullptr;
    unsigned long m_srcPadProbeId = 0;
    bool m_pushInProgress = false;
    bool m_pushRequested = false;

    // Owned and touched strictly on the HostStreamFetcher worker thread.
    std::unique_ptr<WorkerContext> m_workerCtx;
};

// Owns a dedicated worker thread with its own Qt event loop and network access
// managers so stream fetching and buffering run completely off the desktop and
// playback runtime threads.
class HostStreamFetcher final : public QObject {
    Q_OBJECT

public:
    explicit HostStreamFetcher(QObject *parent = nullptr);
    ~HostStreamFetcher() override;

    HostStreamFetcher(const HostStreamFetcher &) = delete;
    HostStreamFetcher &operator=(const HostStreamFetcher &) = delete;

    std::shared_ptr<HostStreamSession> open(NetworkStreamRequest request);
    void cancelAll();

private:
    friend class HostStreamSession;
    class Worker;

    void ensureWorkerStarted();

    QThread *m_thread = nullptr;
    Worker *m_worker = nullptr;
    std::shared_ptr<HostStreamSession::WorkerBridge> m_bridge;
    std::weak_ptr<HostStreamSession> m_activeSession;
};
