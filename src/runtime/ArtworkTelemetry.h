#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace muzaiten::runtime {

// Typed, allowlisted Tier A artwork provenance event.
// Sensitive identifiers (such as account/connection IDs) must be passed only
// as per-session salted hashes produced by ArtworkTelemetry::hashAccountId().
struct ArtworkTelemetryEvent {
    std::string subsystem = "artwork";
    std::string event;
    std::int64_t reqId = 0;
    std::string subjectKey;
    std::string verdict;
    std::string reasonCode;

    // Allowlisted typed fields (omitted from JSON when empty/zero/false).
    std::string source;
    std::string extensionId;
    std::string accountHash;
    int tier = 0;
    int deliveredTier = 0;
    bool forceCheck = false;
    bool metaCacheHit = false;
    bool metaCacheBlockedByPin = false;
    bool coreFallback = false;
    int batchCount = 0;
    std::int64_t bytes = 0;
    std::int64_t clientId = 0;
    // Negative durations are absent. A measured zero is meaningful.
    std::int64_t waitUs = -1;
    std::int64_t dispatchUs = -1;
    std::int64_t readyUs = -1;
};

struct ArtworkTelemetryStatus {
    bool enabled = false;
    std::string sessionId;
    std::string tracePath;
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
    void configureFromEnvironment(const std::string &stateDir);

    // Records the process-wide --debug-telemetry CLI flag parsed at startup.
    static void setProcessDebugTelemetryEnabled(bool enabled) noexcept;
    [[nodiscard]] static bool processDebugTelemetryEnabled() noexcept;

    // Fast-path check: call before constructing an ArtworkTelemetryEvent.
    [[nodiscard]] bool enabled() const noexcept
    {
        return m_enabled.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::string sessionId() const;
    [[nodiscard]] std::string tracePath() const;

    // Salted per-session hash for connection/account identifiers ("conn_<12hex>").
    // Returns empty string when rawAccountId is empty.
    [[nodiscard]] std::string hashAccountId(const std::string &rawAccountId) const;

    // Enables or disables live Tier A JSONL capture. Optionally overrides output path.
    // Disabling flushes pending queued events to disk before closing the file.
    void setEnabled(bool enable, const std::string &pathOverride = {});

    // Enqueues a typed event for asynchronous JSONL writing.
    // Drops immediately without blocking when disabled or when the queue is full.
    void emitEvent(ArtworkTelemetryEvent ev);

    // Flushes any queued events to disk and stops the writer thread.
    void shutdown();

    [[nodiscard]] ArtworkTelemetryStatus status() const;

    // System-wide monotonic clock in microseconds (CLOCK_MONOTONIC).
    [[nodiscard]] static std::int64_t monotonicUs() noexcept;

private:
    struct QueuedRecord {
        std::int64_t tsMonoUs = 0;
        std::int64_t tsWallMs = 0;
        ArtworkTelemetryEvent ev;
    };

    void ensureWriterStartedLocked();
    void writerLoop();
    std::string serializeRecord(const QueuedRecord &rec) const;
    std::string defaultTracePathLocked() const;

    std::atomic<bool> m_enabled{false};
    std::atomic<std::uint64_t> m_eventsWritten{0};
    std::atomic<std::uint64_t> m_eventsDropped{0};

    std::string m_sessionId;
    std::vector<std::uint8_t> m_sessionSalt;

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::condition_variable m_flushCv;
    std::string m_stateDir;
    std::string m_tracePath;
    bool m_pathDirty = false;
    bool m_writerStarted = false;
    bool m_stopping = false;
    bool m_closeFileRequested = false;
    std::deque<QueuedRecord> m_queue;
    std::thread m_writer;
};

} // namespace muzaiten::runtime
