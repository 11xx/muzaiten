#include "runtime/ArtworkTelemetry.h"

#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <vector>

namespace muzaiten::runtime {

namespace {

std::string fallbackStateDir()
{
    const auto xdgState = muzaiten::native::xdgStateHome();
    if (!xdgState.empty()) {
        return (xdgState / "muzaiten").string();
    }
    std::error_code ec;
    return (std::filesystem::temp_directory_path(ec) / "muzaiten-state").string();
}

std::atomic<bool> gProcessDebugTelemetryEnabled{false};

} // namespace

void ArtworkTelemetry::setProcessDebugTelemetryEnabled(bool enabled) noexcept
{
    gProcessDebugTelemetryEnabled.store(enabled, std::memory_order_release);
}

bool ArtworkTelemetry::processDebugTelemetryEnabled() noexcept
{
    return gProcessDebugTelemetryEnabled.load(std::memory_order_acquire);
}

ArtworkTelemetry::ArtworkTelemetry()
    : m_sessionId(muzaiten::native::randomHex(8))
    , m_sessionSalt(muzaiten::native::randomBytes(32))
{
}

ArtworkTelemetry::~ArtworkTelemetry()
{
    shutdown();
}

std::int64_t ArtworkTelemetry::monotonicUs() noexcept
{
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return static_cast<std::int64_t>(ts.tv_sec) * 1'000'000LL + static_cast<std::int64_t>(ts.tv_nsec) / 1'000LL;
}

void ArtworkTelemetry::configureFromEnvironment(const std::string &stateDir)
{
    {
        std::scoped_lock lock(m_mutex);
        m_stateDir = muzaiten::native::trimUnicode(stateDir);
        if (m_tracePath.empty()) {
            m_tracePath = defaultTracePathLocked();
        }
    }
    bool envEnabled = false;
    if (const char *rawEnv = std::getenv("MUZAITEN_DEBUG_TELEMETRY")) {
        const std::string envVal = muzaiten::native::toLowerAscii(muzaiten::native::trim(rawEnv));
        if (envVal == "1" || envVal == "true" || envVal == "yes") {
            envEnabled = true;
        }
    }
    if (!envEnabled && processDebugTelemetryEnabled()) {
        envEnabled = true;
    }
    if (envEnabled) {
        setEnabled(true);
    }
}

std::string ArtworkTelemetry::sessionId() const
{
    return m_sessionId;
}

std::string ArtworkTelemetry::tracePath() const
{
    std::scoped_lock lock(m_mutex);
    return m_tracePath.empty() ? defaultTracePathLocked() : m_tracePath;
}

std::string ArtworkTelemetry::hashAccountId(const std::string &rawAccountId) const
{
    if (rawAccountId.empty()) {
        return {};
    }
    muzaiten::native::Sha256Hasher hash;
    hash.update(std::span<const std::uint8_t>(m_sessionSalt));
    hash.update(std::string_view(":", 1));
    hash.update(std::string_view(rawAccountId));
    const std::string hex = hash.finalizeHex();
    return "conn_" + hex.substr(0, 12);
}

std::string ArtworkTelemetry::defaultTracePathLocked() const
{
    const std::string base = m_stateDir.empty() ? fallbackStateDir() : m_stateDir;
    const auto p = std::filesystem::path(base) / "telemetry" / (m_sessionId + "-runtime.jsonl");
    return p.string();
}

void ArtworkTelemetry::ensureWriterStartedLocked()
{
    if (m_writerStarted || m_stopping) {
        return;
    }
    m_writerStarted = true;
    m_writer = std::thread([this]() { writerLoop(); });
}

void ArtworkTelemetry::setEnabled(bool enable, const std::string &pathOverride)
{
    std::unique_lock lock(m_mutex);
    if (m_stopping) {
        return;
    }
    const std::string cleaned = muzaiten::native::trimUnicode(pathOverride);
    if (!cleaned.empty()) {
        if (cleaned != m_tracePath) {
            m_tracePath = cleaned;
            m_pathDirty = true;
        }
    } else if (m_tracePath.empty()) {
        m_tracePath = defaultTracePathLocked();
    }

    if (enable) {
        m_closeFileRequested = false;
        ensureWriterStartedLocked();
        m_enabled.store(true, std::memory_order_release);
        m_cv.notify_one();
    } else {
        m_enabled.store(false, std::memory_order_release);
        if (m_writerStarted) {
            m_closeFileRequested = true;
            m_cv.notify_one();
            m_flushCv.wait(lock, [this]() {
                return m_stopping || (m_queue.empty() && !m_closeFileRequested);
            });
        }
    }
}

void ArtworkTelemetry::emitEvent(ArtworkTelemetryEvent ev)
{
    if (!enabled()) {
        return;
    }
    QueuedRecord rec;
    rec.tsMonoUs = monotonicUs();
    rec.tsWallMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    rec.ev = std::move(ev);

    std::scoped_lock lock(m_mutex);
    if (!m_enabled.load(std::memory_order_relaxed) || m_stopping) {
        return;
    }
    if (m_queue.size() >= kMaxQueueDepth) {
        m_eventsDropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    m_queue.push_back(std::move(rec));
    m_cv.notify_one();
}

void ArtworkTelemetry::shutdown()
{
    m_enabled.store(false, std::memory_order_release);
    std::thread toJoin;
    {
        std::scoped_lock lock(m_mutex);
        m_stopping = true;
        m_cv.notify_all();
        m_flushCv.notify_all();
        if (m_writerStarted && m_writer.joinable()) {
            toJoin = std::move(m_writer);
            m_writerStarted = false;
        }
    }
    if (toJoin.joinable()) {
        toJoin.join();
    }
}

ArtworkTelemetryStatus ArtworkTelemetry::status() const
{
    ArtworkTelemetryStatus st;
    st.enabled = enabled();
    st.sessionId = m_sessionId;
    {
        std::scoped_lock lock(m_mutex);
        st.tracePath = m_tracePath.empty() ? defaultTracePathLocked() : m_tracePath;
    }
    st.eventsWritten = m_eventsWritten.load(std::memory_order_relaxed);
    st.eventsDropped = m_eventsDropped.load(std::memory_order_relaxed);
    return st;
}

std::string ArtworkTelemetry::serializeRecord(const QueuedRecord &rec) const
{
    using muzaiten::native::Json;
    Json fields = Json::object();
    const auto &e = rec.ev;
    if (!e.source.empty()) fields["source"] = e.source;
    if (!e.extensionId.empty()) fields["extension_id"] = e.extensionId;
    if (!e.accountHash.empty()) fields["account_hash"] = e.accountHash;
    if (e.tier > 0) fields["tier"] = e.tier;
    if (e.deliveredTier > 0) fields["delivered_tier"] = e.deliveredTier;
    if (e.forceCheck) fields["force_check"] = true;
    if (e.metaCacheHit) fields["meta_cache_hit"] = true;
    if (e.metaCacheBlockedByPin) fields["meta_cache_blocked_by_pin"] = true;
    if (e.coreFallback) fields["core_fallback"] = true;
    if (e.batchCount > 0) fields["batch_count"] = e.batchCount;
    if (e.bytes > 0) fields["bytes"] = e.bytes;
    if (e.clientId > 0) fields["client_id"] = e.clientId;

    if (e.waitUs >= 0) fields["wait_us"] = e.waitUs;
    if (e.dispatchUs >= 0) fields["dispatch_us"] = e.dispatchUs;
    if (e.readyUs >= 0) fields["ready_us"] = e.readyUs;

    Json root = {
        {"proc", "runtime"},
        {"subsystem", e.subsystem.empty() ? std::string("artwork") : e.subsystem},
        {"event", e.event},
        {"ts_mono_us", rec.tsMonoUs},
        {"ts_wall_ms", rec.tsWallMs},
        {"session_id", m_sessionId},
        {"req_id", e.reqId},
        {"subject_key", hashAccountId(e.subjectKey)},
        {"verdict", e.verdict},
        {"reason_code", e.reasonCode},
        {"fields", std::move(fields)},
    };
    std::string line = muzaiten::native::dumpJson(root);
    line.push_back('\n');
    return line;
}

void ArtworkTelemetry::writerLoop()
{
    std::ofstream file;
    std::string openPath;
    std::vector<QueuedRecord> batch;
    batch.reserve(256);

    for (;;) {
        bool closeAfterBatch = false;
        std::string targetPath;
        bool pathDirty = false;
        {
            std::unique_lock lock(m_mutex);
            m_cv.wait(lock, [this]() {
                return m_stopping || !m_queue.empty() || m_closeFileRequested || m_pathDirty;
            });
            while (!m_queue.empty() && batch.size() < 256) {
                batch.push_back(std::move(m_queue.front()));
                m_queue.pop_front();
            }
            targetPath = m_tracePath.empty() ? defaultTracePathLocked() : m_tracePath;
            pathDirty = m_pathDirty;
            m_pathDirty = false;
            closeAfterBatch = m_closeFileRequested && m_queue.empty();
            if (batch.empty() && !closeAfterBatch && !pathDirty && m_stopping) {
                break;
            }
        }

        if ((pathDirty || openPath != targetPath) && file.is_open()) {
            file.flush();
            file.close();
            openPath.clear();
        }

        if (!batch.empty()) {
            if (!file.is_open() && !targetPath.empty()) {
                const std::filesystem::path targetFs(targetPath);
                if (targetFs.has_parent_path()) {
                    (void)muzaiten::native::ensureDir(targetFs.parent_path());
                }
                file.open(targetFs, std::ios::out | std::ios::app | std::ios::binary);
                if (file.is_open()) {
                    openPath = targetPath;
                }
            }
            if (file.is_open()) {
                std::uint64_t written = 0;
                for (const auto &rec : batch) {
                    const std::string line = serializeRecord(rec);
                    file.write(line.data(), static_cast<std::streamsize>(line.size()));
                    if (file.good()) {
                        ++written;
                    }
                }
                file.flush();
                if (written > 0) {
                    m_eventsWritten.fetch_add(written, std::memory_order_relaxed);
                }
            }
            batch.clear();
        }

        if (closeAfterBatch) {
            if (file.is_open()) {
                file.flush();
                file.close();
                openPath.clear();
            }
            std::scoped_lock lock(m_mutex);
            if (m_queue.empty()) {
                m_closeFileRequested = false;
                m_flushCv.notify_all();
            }
        }

        {
            std::scoped_lock lock(m_mutex);
            if (m_stopping && m_queue.empty()) {
                break;
            }
        }
    }

    if (file.is_open()) {
        file.flush();
        file.close();
    }
}

} // namespace muzaiten::runtime
