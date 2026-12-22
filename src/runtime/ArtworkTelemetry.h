#pragma once

#include <QString>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>

namespace muzaiten::runtime {

// Typed, allowlisted Tier A artwork provenance event.
// Sensitive identifiers (such as account/connection IDs) must be passed only
// as per-session salted hashes produced by ArtworkTelemetry::hashAccountId().
struct ArtworkTelemetryEvent {
    QString subsystem = QStringLiteral("artwork");
    QString event;
    qint64 reqId = 0;
    QString subjectKey;
    QString verdict;
    QString reasonCode;

    // Allowlisted typed fields (omitted from JSON when empty/zero/false).
    QString source;
    QString extensionId;
    QString accountHash;
    int tier = 0;
    int deliveredTier = 0;
    bool forceCheck = false;
    bool metaCacheHit = false;
    bool metaCacheBlockedByPin = false;
    bool coreFallback = false;
    int batchCount = 0;
    qint64 bytes = 0;
    qint64 clientId = 0;
    // Negative durations are absent. A measured zero is meaningful.
    qint64 waitUs = -1;
    qint64 dispatchUs = -1;
    qint64 readyUs = -1;
};

struct ArtworkTelemetryStatus {
    bool enabled = false;
    QString sessionId;
    QString tracePath;
    std::uint64_t eventsWritten = 0;
    std::uint64_t eventsDropped = 0;
};

// Always-compiled, runtime-gated Tier A provenance telemetry writer.
// When disabled, enabled() is a single relaxed atomic load with zero
// allocations, zero formatting, and zero file I/O.
class ArtworkTelemetry final {
public:
    static constexpr std::size_t kMaxQueueDepth = 8192;

    ArtworkTelemetry();
    ~ArtworkTelemetry();

    ArtworkTelemetry(const ArtworkTelemetry &) = delete;
    ArtworkTelemetry &operator=(const ArtworkTelemetry &) = delete;

    // Configures default output directory (<stateDir>/telemetry/<session>-runtime.jsonl)
    // and activates capture if MUZAITEN_DEBUG_TELEMETRY=1 or --debug-telemetry is set.
    void configureFromEnvironment(const QString &stateDir);

    // Records the process-wide --debug-telemetry CLI flag parsed at startup.
    static void setProcessDebugTelemetryEnabled(bool enabled) noexcept;
    [[nodiscard]] static bool processDebugTelemetryEnabled() noexcept;

    // Fast-path check: call before constructing an ArtworkTelemetryEvent.
    [[nodiscard]] bool enabled() const noexcept
    {
        return m_enabled.load(std::memory_order_relaxed);
    }

    [[nodiscard]] QString sessionId() const;
    [[nodiscard]] QString tracePath() const;

    // Salted per-session hash for connection/account identifiers ("conn_<12hex>").
    // Returns empty string when rawAccountId is empty.
    [[nodiscard]] QString hashAccountId(const QString &rawAccountId) const;

    // Enables or disables live Tier A JSONL capture. Optionally overrides output path.
    // Disabling flushes pending queued events to disk before closing the file.
    void setEnabled(bool enable, const QString &pathOverride = {});

    // Enqueues a typed event for asynchronous JSONL writing.
    // Drops immediately without blocking when disabled or when the queue is full.
    void emitEvent(ArtworkTelemetryEvent ev);

    // Flushes any queued events to disk and stops the writer thread.
    void shutdown();

    [[nodiscard]] ArtworkTelemetryStatus status() const;

    // System-wide monotonic clock in microseconds (CLOCK_MONOTONIC).
    [[nodiscard]] static qint64 monotonicUs() noexcept;

private:
    struct QueuedRecord {
        qint64 tsMonoUs = 0;
        qint64 tsWallMs = 0;
        ArtworkTelemetryEvent ev;
    };

    void ensureWriterStartedLocked();
    void writerLoop();
    QByteArray serializeRecord(const QueuedRecord &rec) const;
    QString defaultTracePathLocked() const;

    std::atomic<bool> m_enabled{false};
    std::atomic<std::uint64_t> m_eventsWritten{0};
    std::atomic<std::uint64_t> m_eventsDropped{0};

    QString m_sessionId;
    QByteArray m_sessionSalt;

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::condition_variable m_flushCv;
    QString m_stateDir;
    QString m_tracePath;
    bool m_pathDirty = false;
    bool m_writerStarted = false;
    bool m_stopping = false;
    bool m_closeFileRequested = false;
    std::deque<QueuedRecord> m_queue;
    std::thread m_writer;
};

} // namespace muzaiten::runtime
