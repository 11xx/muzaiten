#include "runtime/ArtworkTelemetry.h"

#include "native/Crypto.h"
#include "native/Fs.h"

#include <QJsonDocument>
#include <QJsonObject>

#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <vector>

namespace muzaiten::runtime {

namespace {

QByteArray randomBytesQ(size_t count)
{
    const auto bytes = muzaiten::native::randomBytes(count);
    return QByteArray(reinterpret_cast<const char *>(bytes.data()), static_cast<qsizetype>(bytes.size()));
}

QString fallbackStateDir()
{
    const auto xdgState = muzaiten::native::xdgStateHome();
    if (!xdgState.empty()) {
        return QString::fromStdString((xdgState / "muzaiten").string());
    }
    std::error_code ec;
    return QString::fromStdString((std::filesystem::temp_directory_path(ec) / "muzaiten-state").string());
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
    : m_sessionId(QString::fromStdString(muzaiten::native::randomHex(8)))
    , m_sessionSalt(randomBytesQ(32))
{
}

ArtworkTelemetry::~ArtworkTelemetry()
{
    shutdown();
}

qint64 ArtworkTelemetry::monotonicUs() noexcept
{
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return static_cast<qint64>(ts.tv_sec) * 1'000'000LL + static_cast<qint64>(ts.tv_nsec) / 1'000LL;
}

void ArtworkTelemetry::configureFromEnvironment(const QString &stateDir)
{
    {
        std::scoped_lock lock(m_mutex);
        m_stateDir = stateDir.trimmed();
        if (m_tracePath.isEmpty()) {
            m_tracePath = defaultTracePathLocked();
        }
    }
    bool envEnabled = false;
    const QString envVal = qEnvironmentVariable("MUZAITEN_DEBUG_TELEMETRY").trimmed().toLower();
    if (envVal == QLatin1String("1") || envVal == QLatin1String("true") || envVal == QLatin1String("yes")) {
        envEnabled = true;
    }
    if (!envEnabled && processDebugTelemetryEnabled()) {
        envEnabled = true;
    }
    if (envEnabled) {
        setEnabled(true);
    }
}

QString ArtworkTelemetry::sessionId() const
{
    return m_sessionId;
}

QString ArtworkTelemetry::tracePath() const
{
    std::scoped_lock lock(m_mutex);
    return m_tracePath.isEmpty() ? defaultTracePathLocked() : m_tracePath;
}

QString ArtworkTelemetry::hashAccountId(const QString &rawAccountId) const
{
    if (rawAccountId.isEmpty()) {
        return {};
    }
    muzaiten::native::Sha256Hasher hash;
    hash.update(std::string_view(m_sessionSalt.constData(), static_cast<size_t>(m_sessionSalt.size())));
    hash.update(std::string_view(":", 1));
    const QByteArray rawUtf8 = rawAccountId.toUtf8();
    hash.update(std::string_view(rawUtf8.constData(), static_cast<size_t>(rawUtf8.size())));
    const std::string hex = hash.finalizeHex();
    return QStringLiteral("conn_") + QString::fromLatin1(hex.data(), 12);
}

QString ArtworkTelemetry::defaultTracePathLocked() const
{
    const QString base = m_stateDir.isEmpty() ? fallbackStateDir() : m_stateDir;
    const auto p = std::filesystem::path(base.toStdString()) / "telemetry" / (m_sessionId.toStdString() + "-runtime.jsonl");
    return QString::fromStdString(p.string());
}

void ArtworkTelemetry::ensureWriterStartedLocked()
{
    if (m_writerStarted || m_stopping) {
        return;
    }
    m_writerStarted = true;
    m_writer = std::thread([this]() { writerLoop(); });
}

void ArtworkTelemetry::setEnabled(bool enable, const QString &pathOverride)
{
    std::unique_lock lock(m_mutex);
    if (m_stopping) {
        return;
    }
    if (!pathOverride.trimmed().isEmpty()) {
        const QString cleaned = pathOverride.trimmed();
        if (cleaned != m_tracePath) {
            m_tracePath = cleaned;
            m_pathDirty = true;
        }
    } else if (m_tracePath.isEmpty()) {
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
        st.tracePath = m_tracePath.isEmpty() ? defaultTracePathLocked() : m_tracePath;
    }
    st.eventsWritten = m_eventsWritten.load(std::memory_order_relaxed);
    st.eventsDropped = m_eventsDropped.load(std::memory_order_relaxed);
    return st;
}

QByteArray ArtworkTelemetry::serializeRecord(const QueuedRecord &rec) const
{
    QJsonObject fields;
    const auto &e = rec.ev;
    if (!e.source.isEmpty()) fields.insert(QStringLiteral("source"), e.source);
    if (!e.extensionId.isEmpty()) fields.insert(QStringLiteral("extension_id"), e.extensionId);
    if (!e.accountHash.isEmpty()) fields.insert(QStringLiteral("account_hash"), e.accountHash);
    if (e.tier > 0) fields.insert(QStringLiteral("tier"), e.tier);
    if (e.deliveredTier > 0) fields.insert(QStringLiteral("delivered_tier"), e.deliveredTier);
    if (e.forceCheck) fields.insert(QStringLiteral("force_check"), true);
    if (e.metaCacheHit) fields.insert(QStringLiteral("meta_cache_hit"), true);
    if (e.metaCacheBlockedByPin) fields.insert(QStringLiteral("meta_cache_blocked_by_pin"), true);
    if (e.coreFallback) fields.insert(QStringLiteral("core_fallback"), true);
    if (e.batchCount > 0) fields.insert(QStringLiteral("batch_count"), e.batchCount);
    if (e.bytes > 0) fields.insert(QStringLiteral("bytes"), e.bytes);
    if (e.clientId > 0) fields.insert(QStringLiteral("client_id"), e.clientId);

    if (e.waitUs >= 0) fields.insert(QStringLiteral("wait_us"), e.waitUs);
    if (e.dispatchUs >= 0) fields.insert(QStringLiteral("dispatch_us"), e.dispatchUs);
    if (e.readyUs >= 0) fields.insert(QStringLiteral("ready_us"), e.readyUs);

    QJsonObject root{
        {QStringLiteral("proc"), QStringLiteral("runtime")},
        {QStringLiteral("subsystem"), e.subsystem.isEmpty() ? QStringLiteral("artwork") : e.subsystem},
        {QStringLiteral("event"), e.event},
        {QStringLiteral("ts_mono_us"), rec.tsMonoUs},
        {QStringLiteral("ts_wall_ms"), rec.tsWallMs},
        {QStringLiteral("session_id"), m_sessionId},
        {QStringLiteral("req_id"), e.reqId},
        {QStringLiteral("subject_key"), hashAccountId(e.subjectKey)},
        {QStringLiteral("verdict"), e.verdict},
        {QStringLiteral("reason_code"), e.reasonCode},
        {QStringLiteral("fields"), fields},
    };
    QByteArray line = QJsonDocument(root).toJson(QJsonDocument::Compact);
    line.append('\n');
    return line;
}

void ArtworkTelemetry::writerLoop()
{
    std::ofstream file;
    QString openPath;
    std::vector<QueuedRecord> batch;
    batch.reserve(256);

    for (;;) {
        bool closeAfterBatch = false;
        QString targetPath;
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
            targetPath = m_tracePath.isEmpty() ? defaultTracePathLocked() : m_tracePath;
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
            if (!file.is_open() && !targetPath.isEmpty()) {
                const std::filesystem::path targetFs(targetPath.toStdString());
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
                    const QByteArray line = serializeRecord(rec);
                    file.write(line.constData(), line.size());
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
