#include "playback/HostStreamFetcher.h"

#include "core/PlaybackTiming.h"
#include "native/EventLoop.h"
#include "native/HttpClient.h"
#include "native/Url.h"

#include <gst/app/gstappsrc.h>
#include <gst/gst.h>

#include <arpa/inet.h>
#include <pthread.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr qint64 kMaxUrlBytes = 16384;
constexpr qint64 kReplyReadBufferBytes = 64 * 1024;
constexpr qint64 kAppsrcMaxBytes = 16 * 1024;
constexpr qint64 kAppsrcPushChunkBytes = 8 * 1024;
constexpr int kMaxRangeRetriesPerOffset = 2;
constexpr int kStallCheckIntervalMs = 200;
constexpr int kSeekStarvationRetryMs = 150;

bool isAdaptiveMimeType(const QString &rawContentType)
{
    const QString mime = rawContentType.section(QLatin1Char(';'), 0, 0).trimmed().toLower();
    return mime == QLatin1String("application/vnd.apple.mpegurl")
        || mime == QLatin1String("application/x-mpegurl")
        || mime == QLatin1String("audio/mpegurl")
        || mime == QLatin1String("audio/x-mpegurl")
        || mime == QLatin1String("application/dash+xml");
}

bool looksLikeAdaptiveManifest(const QByteArray &prefix)
{
    QByteArray trimmed = prefix.trimmed();
    if (trimmed.startsWith("\xEF\xBB\xBF")) trimmed.remove(0, 3);
    if (trimmed.startsWith("#EXTM3U")) return true;
    const QByteArray upper = trimmed.left(64).toUpper();
    if (upper.startsWith("<MPD") || (upper.startsWith("<?XML") && upper.contains("<MPD"))) {
        return true;
    }
    return false;
}

QString headerString(const std::vector<muzaiten::native::HttpHeader> &headers, std::string_view name)
{
    const auto value = muzaiten::native::findHttpHeader(headers, name);
    if (!value) return {};
    return QString::fromLatin1(value->data(), static_cast<qsizetype>(value->size())).trimmed();
}

bool isLoopbackIpLiteral(const QString &host)
{
    QString raw = host.trimmed();
    if (raw.startsWith(QLatin1Char('[')) && raw.endsWith(QLatin1Char(']')) && raw.size() >= 2) {
        raw = raw.mid(1, raw.size() - 2);
    }
    const QByteArray utf8 = raw.toLatin1();
    if (utf8.isEmpty()) return false;

    in_addr v4{};
    if (::inet_pton(AF_INET, utf8.constData(), &v4) == 1) {
        return (ntohl(v4.s_addr) & 0xFF000000u) == 0x7F000000u;
    }

    in6_addr v6{};
    if (::inet_pton(AF_INET6, utf8.constData(), &v6) == 1) {
        if (IN6_IS_ADDR_LOOPBACK(&v6)) return true;
        if (IN6_IS_ADDR_V4MAPPED(&v6) && v6.s6_addr[12] == 127) return true;
    }
    return false;
}

GQuark seekGenerationQuark()
{
    static const GQuark quark = g_quark_from_static_string("muzaiten-host-fetcher-seek-gen");
    return quark;
}

GstPadProbeReturn onAppsrcSrcPadProbe(GstPad *, GstPadProbeInfo *info, gpointer userData)
{
    auto *ref = static_cast<std::shared_ptr<HostStreamSession> *>(userData);
    if (ref == nullptr || !(*ref) || info == nullptr) return GST_PAD_PROBE_OK;
    const auto &session = *ref;
    const GstPadProbeType type = GST_PAD_PROBE_INFO_TYPE(info);
    if ((type & GST_PAD_PROBE_TYPE_BUFFER) != 0) {
        GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
        if (buf != nullptr) {
            const quint64 bufGen = static_cast<quint64>(GPOINTER_TO_SIZE(
                gst_mini_object_get_qdata(GST_MINI_OBJECT_CAST(buf), seekGenerationQuark())));
            if (bufGen != 0 && bufGen != session->seekGeneration()) {
                return GST_PAD_PROBE_DROP;
            }
        }
    } else if ((type & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) != 0) {
        GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
        if (ev != nullptr && GST_EVENT_TYPE(ev) == GST_EVENT_EOS) {
            if (session->eosSeekGeneration() != session->seekGeneration()) {
                return GST_PAD_PROBE_DROP;
            }
        }
    }
    return GST_PAD_PROBE_OK;
}

} // namespace

StreamFetcherMode defaultStreamFetcherMode()
{
    return StreamFetcherMode::Host;
}

StreamFetcherMode resolveStreamFetcherMode(const QString &settingOverride)
{
    const QByteArray env = qgetenv("MUZAITEN_STREAM_FETCHER").trimmed().toLower();
    if (env == "host") return StreamFetcherMode::Host;
    if (env == "gstreamer") return StreamFetcherMode::GStreamer;

    const QString setting = settingOverride.trimmed().toLower();
    if (setting == QLatin1String("host")) return StreamFetcherMode::Host;
    if (setting == QLatin1String("gstreamer")) return StreamFetcherMode::GStreamer;
    return defaultStreamFetcherMode();
}

qint64 resolveStreamBufferBytes(int profileStreamBufferMb)
{
    int mb = profileStreamBufferMb > 0 ? profileStreamBufferMb : kDefaultStreamBufferMb;
    const QByteArray env = qgetenv("MUZAITEN_STREAM_BUFFER_MB").trimmed();
    if (!env.isEmpty()) {
        bool ok = false;
        const int parsed = env.toInt(&ok);
        if (ok && parsed > 0) mb = parsed;
    }
    mb = std::clamp(mb, 1, 256);
    return static_cast<qint64>(mb) * 1024 * 1024;
}

struct HostStreamSession::WorkerContext {
    muzaiten::native::HttpClient::RequestId requestId = 0;
    muzaiten::native::EventLoop::TimerId stallTimerId = 0;
    bool headersValidated = false;
    bool requestFinished = false;
    bool transferHadError = false;
    bool httpPaused = false;
    bool drainingClosedPeer = false;
    bool drainScheduled = false;
    qint64 requestStartOffset = 0;
    bool isContinuationRequest = false;
    bool sentRangeHeader = false;
    quint64 replyGeneration = 0;
    quint64 streamEpoch = 0;
    QByteArray pendingBytes;
    qsizetype pendingOffset = 0;

    qint64 pendingBytesRemaining() const
    {
        return pendingOffset < pendingBytes.size()
            ? static_cast<qint64>(pendingBytes.size() - pendingOffset)
            : 0;
    }

    void clearPendingBytes()
    {
        pendingBytes.clear();
        pendingOffset = 0;
    }

    void appendPending(std::span<const uint8_t> chunk)
    {
        if (chunk.empty()) return;
        if (pendingOffset > 0) {
            if (pendingOffset >= pendingBytes.size()) {
                clearPendingBytes();
            } else if (pendingOffset >= kReplyReadBufferBytes) {
                pendingBytes.remove(0, pendingOffset);
                pendingOffset = 0;
            }
        }
        pendingBytes.append(reinterpret_cast<const char *>(chunk.data()),
                            static_cast<qsizetype>(chunk.size()));
    }
};

class HostStreamFetcher::Worker final {
public:
    Worker(muzaiten::native::EventLoop &loop, muzaiten::native::HttpClient &http)
        : m_loop(loop)
        , m_http(http)
    {
    }

    ~Worker() = default;

    void startSession(const std::shared_ptr<HostStreamSession> &session)
    {
        if (!session || session->isCancelled()) return;

        QString url = session->m_request.url;
        if (!HostStreamSession::validateUrlPolicy(url, session->m_request.deliveryKind)
            || session->isExpired()) {
            session->emitTimingStage("fetcher-open", false);
            session->failSession(true, QStringLiteral("Media source violates the delivery policy"));
            return;
        }
        session->m_request.url = url;
        session->emitTimingStage("fetcher-open", true);

        qint64 startOffset = 0;
        std::optional<StreamContinuationState> notifyState;
        {
            std::lock_guard lock(session->m_mutex);
            if (session->setContinuationStateLocked(StreamContinuationState::Opening)) {
                notifyState = StreamContinuationState::Opening;
            }
            startOffset = session->m_buffer.windowEnd();
        }
        if (notifyState) session->notifyContinuationState(*notifyState);

        const bool isRanged = session->m_request.representation.mode == StreamRepresentation::Mode::Ranged;
        if (isRanged && startOffset > 0 && startOffset >= session->m_request.representation.contentLength) {
            bool markLow = false;
            std::optional<StreamContinuationState> completedState;
            {
                std::lock_guard lock(session->m_mutex);
                session->m_buffer.setEof(true);
                if (!session->m_lowWatermarkMarked) {
                    session->m_lowWatermarkMarked = true;
                    markLow = true;
                }
                if (session->setContinuationStateLocked(StreamContinuationState::Completed)) {
                    completedState = StreamContinuationState::Completed;
                }
            }
            if (markLow) session->emitTimingStage("fetcher-low-watermark", true);
            if (completedState) session->notifyContinuationState(*completedState);
            session->notifyReadFinishedOnce();
            session->pushToAppsrc();
            return;
        }

        openHttpRequest(session, startOffset, /*isContinuation=*/startOffset > 0);
    }

    void resumeSession(const std::shared_ptr<HostStreamSession> &session)
    {
        if (!session || session->isCancelled()) return;
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr) return;
        ensureStallTimer(session);
        drainPending(session, ctx->replyGeneration, /*allowResumeHttp=*/true);
    }

    void reopenRangeSession(const std::shared_ptr<HostStreamSession> &session, qint64 offset, quint64 epoch)
    {
        if (!session || session->isCancelled()) return;
        if (session->m_request.representation.mode != StreamRepresentation::Mode::Ranged) return;
        {
            std::lock_guard lock(session->m_mutex);
            if (epoch != session->m_streamEpoch) return;
        }
        abortCurrentReply(session);
        if (session->isExpired() || !session->mayContinueNow()) {
            rejectContinuation(session, QStringLiteral("Stream handle expired before continuation"));
            return;
        }
        openHttpRequest(session, offset, /*isContinuation=*/true);
    }

    void cancelSession(const std::shared_ptr<HostStreamSession> &session)
    {
        if (!session) return;
        abortCurrentReply(session);
        session->notifyReadFinishedOnce();
    }

private:
    void abortCurrentReply(const std::shared_ptr<HostStreamSession> &session)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr) return;
        ++ctx->replyGeneration;
        if (ctx->stallTimerId != 0) {
            m_loop.cancelTimer(ctx->stallTimerId);
            ctx->stallTimerId = 0;
        }
        if (ctx->requestId != 0) {
            const auto oldId = ctx->requestId;
            ctx->requestId = 0;
            session->m_readerOpen.store(false, std::memory_order_release);
            m_http.cancel(oldId);
        }
        ctx->headersValidated = false;
        ctx->requestFinished = false;
        ctx->transferHadError = false;
        ctx->httpPaused = false;
        ctx->drainingClosedPeer = false;
        ctx->drainScheduled = false;
        ctx->clearPendingBytes();
    }

    void ensureStallTimer(const std::shared_ptr<HostStreamSession> &session)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr) return;
        if (ctx->stallTimerId == 0) {
            std::weak_ptr<HostStreamSession> weak = session;
            ctx->stallTimerId = m_loop.scheduleEvery(
                std::chrono::milliseconds(kStallCheckIntervalMs),
                [this, weak]() {
                    if (auto live = weak.lock()) checkContinuationStall(live);
                });
        }
    }

    void openHttpRequest(const std::shared_ptr<HostStreamSession> &session, qint64 offset, bool isContinuation)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr || session->isCancelled()) return;
        abortCurrentReply(session);

        const QString &url = session->m_request.url;
        const bool loopback = url.startsWith(QLatin1String("http://"), Qt::CaseInsensitive);

        muzaiten::native::HttpRequest req;
        req.method = "GET";
        req.url = url.toStdString();
        req.redirectPolicy = muzaiten::native::RedirectPolicy::None;
        req.connectTimeout = std::chrono::milliseconds(15000);
        req.timeout = std::chrono::milliseconds(0);
        req.bypassProxy = loopback;
        req.http1Only = loopback;
        req.readBufferSize = static_cast<size_t>(kReplyReadBufferBytes);
        req.headers.push_back({"Accept-Encoding", "identity"});

        const bool isRanged = session->m_request.representation.mode == StreamRepresentation::Mode::Ranged;
        const bool sendRange = isRanged && (offset > 0 || isContinuation);
        if (sendRange) {
            req.headers.push_back({"Range", "bytes=" + std::to_string(offset) + "-"});
            std::lock_guard lock(session->m_mutex);
            ++session->m_rangeRequestsSent;
        }

        const quint64 gen = ++ctx->replyGeneration;
        ctx->headersValidated = false;
        ctx->requestFinished = false;
        ctx->transferHadError = false;
        ctx->httpPaused = false;
        ctx->drainingClosedPeer = false;
        ctx->drainScheduled = false;
        ctx->requestStartOffset = offset;
        ctx->isContinuationRequest = isContinuation;
        ctx->sentRangeHeader = sendRange;

        {
            std::lock_guard lock(session->m_mutex);
            ctx->streamEpoch = session->m_streamEpoch;
            session->m_lastNetworkActivityMs = HostStreamSession::monotonicMs();
            session->m_watermarks.noteReadResumed(session->m_lastNetworkActivityMs);
        }

        std::weak_ptr<HostStreamSession> weak = session;
        ctx->requestId = m_http.sendStream(
            std::move(req),
            [this, weak, gen](int statusCode, const std::vector<muzaiten::native::HttpHeader> &headers) {
                if (auto live = weak.lock()) {
                    validateHeaders(live, gen, statusCode, headers);
                }
            },
            [this, weak, gen](std::span<const uint8_t> chunk) -> muzaiten::native::ChunkAction {
                if (auto live = weak.lock()) {
                    return onChunkReceived(live, gen, chunk);
                }
                return muzaiten::native::ChunkAction::Continue;
            },
            [this, weak, gen](muzaiten::native::HttpResponse resp) {
                if (auto live = weak.lock()) {
                    onRequestFinished(live, gen, resp);
                }
            });
        session->m_readerOpen.store(true, std::memory_order_release);
        ensureStallTimer(session);
    }

    bool validateHeaders(const std::shared_ptr<HostStreamSession> &session, quint64 gen,
                         int status, const std::vector<muzaiten::native::HttpHeader> &headers)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr || ctx->replyGeneration != gen || session->isCancelled()) {
            return false;
        }
        if (ctx->headersValidated) return true;
        if (status <= 0) return false;

        const QString contentType = headerString(headers, "Content-Type");
        const QString contentRange = headerString(headers, "Content-Range");
        const QString responseEtag = headerString(headers, "ETag");
        const QString responseIdentity = headerString(headers, "X-Muzaiten-Representation-Id");
        qint64 responseContentLength = -1;
        const QString clRaw = headerString(headers, "Content-Length");
        if (!clRaw.isEmpty()) {
            bool ok = false;
            const qint64 parsed = clRaw.toLongLong(&ok);
            if (ok && parsed >= 0) responseContentLength = parsed;
        }

        const bool redirect = (status >= 300 && status < 400) || !headerString(headers, "Location").isEmpty();
        const bool adaptive = isAdaptiveMimeType(contentType);

        const auto markInitialHeaders = [&](bool ok, const char *reason = nullptr) {
            bool firstHeaders = false;
            {
                std::lock_guard lock(session->m_mutex);
                if (!session->m_headersReceived) {
                    session->m_headersReceived = true;
                    firstHeaders = true;
                }
            }
            if (firstHeaders) {
                session->emitHeadersHook(ok, reason);
            }
        };

        if (redirect || adaptive) {
            {
                std::lock_guard lock(session->m_mutex);
                session->m_lastFailureCode = QStringLiteral("delivery_policy_violation");
            }
            markInitialHeaders(false, "delivery_policy_violation");
            abortCurrentReply(session);
            session->failSession(true, QStringLiteral("Media source violates the delivery policy"));
            return false;
        }

        const auto &rep = session->m_request.representation;
        if (ctx->isContinuationRequest && ctx->requestStartOffset > 0) {
            if (!rep.acceptsContinuation(ctx->requestStartOffset, status, contentRange,
                                         responseEtag, responseIdentity)) {
                abortCurrentReply(session);
                rejectContinuation(session, QStringLiteral("Stream continuation validation failed"));
                return false;
            }
        } else {
            const bool okInitial = rep.acceptsInitialResponse(status, responseContentLength,
                                                              contentRange, responseEtag, responseIdentity);
            if (!okInitial) {
                const bool rejected = ctx->isContinuationRequest && rep.mode == StreamRepresentation::Mode::Ranged;
                const char *code = rejected ? "continuation_rejected" : "source_open_failed";
                {
                    std::lock_guard lock(session->m_mutex);
                    session->m_lastFailureCode = QString::fromLatin1(code);
                }
                markInitialHeaders(false, code);
                abortCurrentReply(session);
                if (ctx->isContinuationRequest && rep.mode == StreamRepresentation::Mode::Ranged) {
                    rejectContinuation(session, QStringLiteral("Stream continuation validation failed"));
                } else {
                    session->failSession(false, QStringLiteral("Stream playback failed"));
                }
                return false;
            }
            markInitialHeaders(true);
            if (responseContentLength > 0 && status == 200) {
                {
                    std::lock_guard lock(session->m_mutex);
                    session->m_declaredResponseTotal = responseContentLength;
                    if (session->m_request.durationMs > 0) {
                        session->m_watermarks.observeDurationAndLength(responseContentLength,
                                                                       session->m_request.durationMs);
                    }
                }
                if (session->m_request.representation.contentLength <= 0) {
                    session->updateAppsrcSize(responseContentLength);
                }
            }
        }

        ctx->headersValidated = true;
        {
            std::lock_guard lock(session->m_mutex);
            ctx->streamEpoch = session->m_streamEpoch;
            session->m_lastNetworkActivityMs = HostStreamSession::monotonicMs();
            session->m_watermarks.noteReadResumed(session->m_lastNetworkActivityMs);
        }
        return true;
    }

    muzaiten::native::ChunkAction onChunkReceived(
        const std::shared_ptr<HostStreamSession> &session, quint64 gen, std::span<const uint8_t> chunk)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr || ctx->replyGeneration != gen || ctx->requestId == 0 || session->isCancelled()) {
            return muzaiten::native::ChunkAction::Continue;
        }
        if (!ctx->headersValidated || chunk.empty()) {
            return muzaiten::native::ChunkAction::Continue;
        }

        ctx->appendPending(chunk);
        {
            std::lock_guard lock(session->m_mutex);
            session->m_lastNetworkActivityMs = HostStreamSession::monotonicMs();
        }

        // Coalesce sub-64 KiB libcurl write callbacks within the same socket
        // read burst so the stream buffer receives 64 KiB chunks (matching
        // socket read-buffer granularity) without exposing tiny partial writes
        // that can trigger false preroll underruns before the rest of the
        // burst is delivered. Smaller/trickle bursts flush immediately on the
        // next event-loop tick right after curl_multi_socket_action returns.
        if (ctx->pendingBytesRemaining() >= kReplyReadBufferBytes) {
            drainPending(session, gen, /*allowResumeHttp=*/false);
        } else if (!ctx->drainScheduled) {
            ctx->drainScheduled = true;
            std::weak_ptr<HostStreamSession> weak = session;
            m_loop.post([this, weak, gen]() {
                if (auto live = weak.lock()) {
                    auto *c = live->m_workerCtx.get();
                    if (c == nullptr || c->replyGeneration != gen) return;
                    c->drainScheduled = false;
                    drainPending(live, gen, /*allowResumeHttp=*/true);
                }
            });
        }

        const qint64 pauseLimit = ctx->drainingClosedPeer
            ? std::max<qint64>(kReplyReadBufferBytes, 1024 * 1024)
            : kReplyReadBufferBytes;
        if (ctx->replyGeneration == gen && ctx->requestId != 0
            && ctx->pendingBytesRemaining() >= pauseLimit) {
            ctx->httpPaused = true;
            return muzaiten::native::ChunkAction::Pause;
        }
        return muzaiten::native::ChunkAction::Continue;
    }

    void drainPending(const std::shared_ptr<HostStreamSession> &session, quint64 gen, bool allowResumeHttp)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr || ctx->replyGeneration != gen || session->isCancelled()) return;
        if (!ctx->headersValidated) return;

        while (ctx->replyGeneration == gen && !session->isCancelled()) {
            const qint64 available = ctx->pendingBytesRemaining();
            if (available <= 0) {
                ctx->clearPendingBytes();
                break;
            }

            qint64 maxTake = 0;
            bool shouldPause = false;
            std::optional<StreamContinuationState> pausedNotify;
            {
                std::lock_guard lock(session->m_mutex);
                if (session->m_fatalError || session->m_rejected || ctx->streamEpoch != session->m_streamEpoch) {
                    abortCurrentReply(session);
                    return;
                }
                if (session->m_forwardSkipTarget >= 0) {
                    maxTake = std::min<qint64>(available, kReplyReadBufferBytes);
                } else if (session->m_pausedAtHighWatermark
                           || session->m_watermarks.shouldPauseReading(session->m_buffer.bufferedAheadBytes())) {
                    shouldPause = true;
                    session->m_pausedAtHighWatermark = true;
                    if (session->m_continuationState != StreamContinuationState::Stalled
                        && session->setContinuationStateLocked(StreamContinuationState::PausedAtHighWatermark)) {
                        pausedNotify = StreamContinuationState::PausedAtHighWatermark;
                    }
                } else {
                    const qint64 room = session->m_buffer.capacityBytes() - session->m_buffer.bufferedAheadBytes();
                    if (room <= 0) {
                        shouldPause = true;
                        session->m_pausedAtHighWatermark = true;
                        if (session->m_continuationState != StreamContinuationState::Stalled
                            && session->setContinuationStateLocked(StreamContinuationState::PausedAtHighWatermark)) {
                            pausedNotify = StreamContinuationState::PausedAtHighWatermark;
                        }
                    } else {
                        qint64 limit = std::min<qint64>({available, kReplyReadBufferBytes, room});
                        if (session->m_buffer.capacityBytes() >= 2 * kReplyReadBufferBytes) {
                            const double highBytesD = session->m_watermarks.highWatermarkSec()
                                * session->m_watermarks.bytesPerSecond();
                            if (std::isfinite(highBytesD) && highBytesD > 0.0) {
                                const qint64 highBytes = static_cast<qint64>(std::ceil(highBytesD));
                                const qint64 headroom = highBytes - session->m_buffer.bufferedAheadBytes();
                                if (headroom > 0) {
                                    limit = std::min<qint64>(limit, headroom);
                                }
                            }
                        }
                        maxTake = limit;
                    }
                }
            }

            if (pausedNotify) session->notifyContinuationState(*pausedNotify);
            if (shouldPause) {
                return;
            }
            if (maxTake <= 0) break;

            const char *srcData = ctx->pendingBytes.constData() + ctx->pendingOffset;
            const qint64 srcLen = maxTake;

            bool adaptiveManifestDetected = false;
            bool emitFirstByte = false;
            bool emitLowWatermark = false;
            bool pausedAfterSpill = false;
            bool staleEpoch = false;
            std::optional<StreamContinuationState> activeNotify;

            {
                std::lock_guard lock(session->m_mutex);
                if (session->m_fatalError || session->m_rejected || ctx->streamEpoch != session->m_streamEpoch) {
                    staleEpoch = true;
                } else {
                    // Sniff the initial bytes at offset 0 for adaptive manifests and WAV byteRate.
                    if (!session->m_sniffChecked && session->m_streamWriteOffset < 128) {
                        const qint64 sniffHave = session->m_sniffPrefix.size();
                        const qint64 skip = std::max<qint64>(0, sniffHave - session->m_streamWriteOffset);
                        const qint64 need = 128 - sniffHave;
                        if (need > 0 && skip < srcLen) {
                            const qint64 copyLen = std::min<qint64>(need, srcLen - skip);
                            session->m_sniffPrefix.append(srcData + skip, static_cast<qsizetype>(copyLen));
                        }
                        if (looksLikeAdaptiveManifest(session->m_sniffPrefix)) {
                            adaptiveManifestDetected = true;
                        } else if (session->m_sniffPrefix.size() >= 44) {
                            session->m_watermarks.observeWavHeader(session->m_sniffPrefix);
                            session->m_sniffChecked = true;
                        }
                    }

                    if (!adaptiveManifestDetected) {
                        const qint64 now = HostStreamSession::monotonicMs();
                        session->m_hasReadAnyBodyBytes = true;
                        session->m_waitingForInitialBytes = false;
                        session->m_reopeningForSeek = false;
                        session->m_continuationStallMarkedForCurrentHold = false;
                        if (session->setContinuationStateLocked(StreamContinuationState::Active)) {
                            activeNotify = StreamContinuationState::Active;
                        }

                        if (!session->m_firstByteReceived) {
                            session->m_firstByteReceived = true;
                            emitFirstByte = true;
                        }

                        // Append without ever dropping already-read bytes: a concurrent backward
                        // in-buffer seek or a small buffer during forward-skip can leave less free
                        // space than srcLen. Retain any unaccepted tail in ctx->pendingBytes.
                        qint64 consumed = 0;
                        while (consumed < srcLen) {
                            const qint64 remaining = srcLen - consumed;
                            if (session->m_forwardSkipTarget >= 0) {
                                const qint64 accepted = session->m_buffer.append(srcData + consumed, remaining);
                                if (accepted > 0) {
                                    consumed += accepted;
                                    session->m_streamWriteOffset = session->m_buffer.windowEnd();
                                    if (session->m_buffer.windowEnd() <= session->m_forwardSkipTarget) {
                                        session->m_buffer.advanceReadToEnd();
                                    } else {
                                        session->m_buffer.seekWithinBuffer(session->m_forwardSkipTarget);
                                        session->m_forwardSkipTarget = -1;
                                    }
                                } else if (session->m_buffer.windowEnd() <= session->m_forwardSkipTarget) {
                                    session->m_buffer.advanceReadToEnd();
                                } else {
                                    break;
                                }
                            } else {
                                const qint64 accepted = session->m_buffer.append(srcData + consumed, remaining);
                                consumed += accepted;
                                session->m_streamWriteOffset = session->m_buffer.windowEnd();
                                if (accepted == 0 || consumed < srcLen) {
                                    break;
                                }
                            }
                        }

                        if (consumed > 0) {
                            session->m_watermarks.noteNetworkChunk(consumed, now);
                            session->m_lastNetworkActivityMs = now;
                            session->m_totalBytesReceived += consumed;
                            ctx->pendingOffset += static_cast<qsizetype>(consumed);
                            if (ctx->pendingOffset >= ctx->pendingBytes.size()) {
                                ctx->clearPendingBytes();
                            }
                        }

                        if (consumed < srcLen) {
                            pausedAfterSpill = true;
                            session->m_pausedAtHighWatermark = true;
                            if (session->m_continuationState != StreamContinuationState::Stalled
                                && session->setContinuationStateLocked(StreamContinuationState::PausedAtHighWatermark)) {
                                activeNotify = StreamContinuationState::PausedAtHighWatermark;
                            }
                        }

                        if (!session->m_lowWatermarkMarked
                            && session->m_watermarks.crossedLowWatermark(session->m_buffer.bufferedAheadBytes(), false)) {
                            session->m_lowWatermarkMarked = true;
                            emitLowWatermark = true;
                        }
                        if (!pausedAfterSpill
                            && session->m_forwardSkipTarget < 0
                            && !session->m_buffer.eof()
                            && session->m_watermarks.shouldPauseReading(session->m_buffer.bufferedAheadBytes())) {
                            session->m_pausedAtHighWatermark = true;
                            if (session->setContinuationStateLocked(StreamContinuationState::PausedAtHighWatermark)) {
                                activeNotify = StreamContinuationState::PausedAtHighWatermark;
                            }
                        }
                    }
                }
            }

            if (staleEpoch) {
                abortCurrentReply(session);
                return;
            }
            if (adaptiveManifestDetected) {
                abortCurrentReply(session);
                session->failSession(true, QStringLiteral("Media source violates the delivery policy"));
                return;
            }
            if (activeNotify) session->notifyContinuationState(*activeNotify);
            if (emitFirstByte) session->emitTimingStage("fetcher-first-byte", true);
            if (emitLowWatermark) session->emitTimingStage("fetcher-low-watermark", true);

            session->pushToAppsrc();
            if (pausedAfterSpill) break;
        }

        if (allowResumeHttp && ctx->replyGeneration == gen && ctx->httpPaused
            && ctx->requestId != 0 && ctx->pendingBytesRemaining() < kReplyReadBufferBytes) {
            ctx->httpPaused = false;
            m_http.resume(ctx->requestId);
        }

        if (ctx->replyGeneration == gen && ctx->requestFinished && ctx->pendingBytesRemaining() == 0) {
            completeReply(session, gen);
        }
    }

    void onRequestFinished(const std::shared_ptr<HostStreamSession> &session, quint64 gen,
                           const muzaiten::native::HttpResponse &resp)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr || ctx->replyGeneration != gen || session->isCancelled()) {
            return;
        }
        ctx->requestId = 0;
        ctx->httpPaused = false;
        session->m_readerOpen.store(false, std::memory_order_release);
        ctx->requestFinished = true;
        ctx->transferHadError = !resp.transportOk();

        if (!ctx->headersValidated && resp.statusCode > 0) {
            if (!validateHeaders(session, gen, resp.statusCode, resp.headers)) return;
        }
        const qint64 bufferedInWorker = ctx->pendingBytesRemaining();
        if (bufferedInWorker > 0 && ctx->headersValidated) {
            const bool isRanged = session->m_request.representation.mode == StreamRepresentation::Mode::Ranged;
            std::optional<StreamContinuationState> stalledNotify;
            bool emitStall = false;
            bool emitTerminal = false;
            bool staleEpoch = false;
            {
                std::lock_guard lock(session->m_mutex);
                if (ctx->streamEpoch != session->m_streamEpoch) {
                    staleEpoch = true;
                } else {
                    const qint64 expectedTotal = isRanged
                        ? session->m_request.representation.contentLength
                        : session->m_declaredResponseTotal;
                    const qint64 finalOffset = session->m_buffer.windowEnd() + bufferedInWorker;
                    const bool premature = ctx->transferHadError
                        || (expectedTotal > 0 && finalOffset < expectedTotal);
                    if (premature && session->m_hasReadAnyBodyBytes) {
                        const bool canRetryRange = isRanged
                            && finalOffset < session->m_request.representation.contentLength
                            && (session->m_lastRetryOffset != finalOffset
                                || session->m_rangeRetriesAtOffset < kMaxRangeRetriesPerOffset);
                        const bool terminalNow = !canRetryRange;
                        if (!session->m_continuationStallMarkedForCurrentHold
                            || (terminalNow && !session->m_continuationTerminalNotified)) {
                            session->m_continuationStallMarkedForCurrentHold = true;
                            if (terminalNow) session->m_continuationTerminalNotified = true;
                            emitStall = true;
                            emitTerminal = terminalNow;
                        }
                        if (session->setContinuationStateLocked(StreamContinuationState::Stalled)) {
                            stalledNotify = StreamContinuationState::Stalled;
                        }
                    }
                }
            }
            if (staleEpoch) {
                abortCurrentReply(session);
                return;
            }
            if (stalledNotify) session->notifyContinuationState(*stalledNotify);
            if (emitStall) {
                session->emitTimingStage("fetcher-continuation-stalled", false);
                session->notifyContinuationStalled(emitTerminal);
            }
            drainPending(session, gen, /*allowResumeHttp=*/false);
            return;
        }
        completeReply(session, gen);
    }

    void completeReply(const std::shared_ptr<HostStreamSession> &session, quint64 gen)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr || ctx->replyGeneration != gen || session->isCancelled()) return;

        const bool hadError = ctx->transferHadError;
        const bool headersOk = ctx->headersValidated;
        const quint64 replyEpoch = ctx->streamEpoch;
        abortCurrentReply(session);

        const bool isRanged = session->m_request.representation.mode == StreamRepresentation::Mode::Ranged;
        qint64 windowEnd = 0;
        qint64 expectedTotal = -1;
        bool hadBody = false;
        bool tryRangeRecover = false;
        bool markLowWatermark = false;
        bool isCompleted = false;
        bool canReopenRange = false;
        std::optional<StreamContinuationState> notifyState;

        {
            std::lock_guard lock(session->m_mutex);
            if (session->m_fatalError || session->m_rejected || replyEpoch != session->m_streamEpoch) return;
            windowEnd = session->m_buffer.windowEnd();
            canReopenRange = isRanged && session->m_buffer.windowStart() > 0;
            expectedTotal = isRanged ? session->m_request.representation.contentLength
                                     : session->m_declaredResponseTotal;
            hadBody = session->m_hasReadAnyBodyBytes;

            const bool premature = hadError
                || (expectedTotal > 0 && windowEnd < expectedTotal);

            if (!premature && headersOk) {
                session->m_buffer.setEof(true);
                session->m_forwardSkipTarget = -1;
                if (!session->m_lowWatermarkMarked) {
                    session->m_lowWatermarkMarked = true;
                    markLowWatermark = true;
                }
                if (session->setContinuationStateLocked(StreamContinuationState::Completed)) {
                    notifyState = StreamContinuationState::Completed;
                }
                isCompleted = true;
            } else if (isRanged && headersOk && windowEnd < session->m_request.representation.contentLength) {
                if (session->m_lastRetryOffset != windowEnd) {
                    session->m_lastRetryOffset = windowEnd;
                    session->m_rangeRetriesAtOffset = 0;
                }
                if (session->m_rangeRetriesAtOffset < kMaxRangeRetriesPerOffset) {
                    ++session->m_rangeRetriesAtOffset;
                    tryRangeRecover = true;
                }
            }
        }

        if (markLowWatermark) session->emitTimingStage("fetcher-low-watermark", true);
        if (notifyState) session->notifyContinuationState(*notifyState);

        if (tryRangeRecover) {
            if (session->isExpired() || !session->mayContinueNow()) {
                rejectContinuation(session, QStringLiteral("Stream handle expired before continuation"));
                return;
            }
            openHttpRequest(session, windowEnd, /*isContinuation=*/true);
            return;
        }

        if (isCompleted) {
            if (expectedTotal <= 0 && windowEnd > 0) {
                session->updateAppsrcSize(windowEnd);
            }
            if (!canReopenRange) session->notifyReadFinishedOnce();
            session->pushToAppsrc();
            return;
        }

        if (!headersOk || !hadBody) {
            bool needHeadersFail = false;
            QByteArray failureCode;
            {
                std::lock_guard lock(session->m_mutex);
                if (session->m_lastFailureCode.isEmpty()) {
                    session->m_lastFailureCode = QStringLiteral("source_open_failed");
                }
                failureCode = session->m_lastFailureCode.toUtf8();
                if (!session->m_headersReceived) {
                    session->m_headersReceived = true;
                    needHeadersFail = true;
                }
            }
            if (needHeadersFail) {
                session->emitHeadersHook(false, failureCode.constData());
            }
            session->failSession(false, QStringLiteral("Stream playback failed"));
            return;
        }

        // Premature drop after buffered audio: surface dead continuation immediately
        // as terminal so the playback owner can recover or fail promptly.
        std::optional<StreamContinuationState> stalledNotify;
        bool emitStall = false;
        {
            std::lock_guard lock(session->m_mutex);
            session->m_lastFailureCode = QStringLiteral("stream_truncated");
            if (!session->m_continuationTerminalNotified) {
                session->m_continuationStallMarkedForCurrentHold = true;
                session->m_continuationTerminalNotified = true;
                emitStall = true;
            }
            if (session->setContinuationStateLocked(StreamContinuationState::Stalled)) {
                stalledNotify = StreamContinuationState::Stalled;
            }
        }
        if (stalledNotify) session->notifyContinuationState(*stalledNotify);
        if (emitStall) {
            session->emitTimingStage("fetcher-continuation-stalled", false);
            session->notifyContinuationStalled(/*terminal=*/true);
        }
        session->notifyReadFinishedOnce();
    }

    void checkContinuationStall(const std::shared_ptr<HostStreamSession> &session)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr || (ctx->requestId == 0 && !ctx->requestFinished) || session->isCancelled()) return;

        // While libcurl is paused at backpressure, probe the underlying socket
        // for peer half-close/reset. Once the peer has closed (TCP FIN/RST),
        // resume libcurl briefly to drain the already-buffered tail and let
        // libcurl deliver the exact CURLE_OK or CURLE_PARTIAL_FILE completion.
        if (ctx->httpPaused && ctx->requestId != 0 && !ctx->drainingClosedPeer) {
            const auto peer = m_http.inspectPausedPeer(ctx->requestId);
            if (peer.peerClosed) {
                ctx->drainingClosedPeer = true;
                ctx->httpPaused = false;
                m_http.resume(ctx->requestId);
                return;
            }
        }

        // While paused at the high watermark, a full 64 KiB read-ahead buffer
        // (or a full stream buffer with spillover, or an already-completed
        // transfer) proves backpressure is engaged rather than a silent
        // upstream stall.
        const qint64 pending = ctx->pendingBytesRemaining();
        bool stalledNow = false;
        bool tryRangeRetry = false;
        qint64 retryOffset = 0;
        std::optional<StreamContinuationState> stalledNotify;

        {
            std::lock_guard lock(session->m_mutex);
            if (session->m_fatalError || session->m_rejected || session->m_buffer.eof()
                || session->m_waitingForInitialBytes
                || session->m_reopeningForSeek || !session->m_firstByteReceived
                || session->m_continuationStallMarkedForCurrentHold) {
                return;
            }
            const bool bufferFullWithSpill =
                (session->m_buffer.bufferedAheadBytes() >= session->m_buffer.capacityBytes()) && pending > 0;
            const bool backpressured = ctx->requestFinished
                || pending >= kReplyReadBufferBytes
                || bufferFullWithSpill;
            if (session->m_pausedAtHighWatermark && backpressured) {
                return;
            }
            const bool isRanged = session->m_request.representation.mode == StreamRepresentation::Mode::Ranged;
            const int stallThresholdMs = (isRanged && session->m_seekInFlight
                                          && session->m_buffer.bufferedAheadBytes() == 0)
                ? std::min(session->m_request.continuationStallTimeoutMs, kSeekStarvationRetryMs)
                : session->m_request.continuationStallTimeoutMs;
            const qint64 elapsed = HostStreamSession::monotonicMs() - session->m_lastNetworkActivityMs;
            if (elapsed < stallThresholdMs) {
                return;
            }
            session->m_continuationStallMarkedForCurrentHold = true;
            if (session->setContinuationStateLocked(StreamContinuationState::Stalled)) {
                stalledNotify = StreamContinuationState::Stalled;
            }
            stalledNow = true;

            if (isRanged && !session->m_pausedAtHighWatermark
                && session->m_buffer.windowEnd() < session->m_request.representation.contentLength) {
                const qint64 end = session->m_buffer.windowEnd();
                if (session->m_lastRetryOffset != end) {
                    session->m_lastRetryOffset = end;
                    session->m_rangeRetriesAtOffset = 0;
                }
                if (session->m_rangeRetriesAtOffset < kMaxRangeRetriesPerOffset) {
                    ++session->m_rangeRetriesAtOffset;
                    tryRangeRetry = true;
                    retryOffset = end;
                }
            }
        }

        if (!stalledNow) return;
        if (stalledNotify) session->notifyContinuationState(*stalledNotify);
        session->emitTimingStage("fetcher-continuation-stalled", false);
        session->notifyContinuationStalled(/*terminal=*/false);

        if (tryRangeRetry) {
            if (session->isExpired() || !session->mayContinueNow()) {
                rejectContinuation(session, QStringLiteral("Stream handle expired before continuation"));
                return;
            }
            openHttpRequest(session, retryOffset, /*isContinuation=*/true);
        }
    }

    void rejectContinuation(const std::shared_ptr<HostStreamSession> &session, const QString &reason)
    {
        bool firstReject = false;
        std::optional<StreamContinuationState> rejectNotify;
        {
            std::lock_guard lock(session->m_mutex);
            if (session->m_rejected || session->m_cancelled.load(std::memory_order_acquire)) return;
            session->m_rejected = true;
            session->m_lastFailureCode = QStringLiteral("continuation_rejected");
            if (session->setContinuationStateLocked(StreamContinuationState::Rejected)) {
                rejectNotify = StreamContinuationState::Rejected;
            }
            firstReject = true;
        }
        if (!firstReject) return;
        if (rejectNotify) session->notifyContinuationState(*rejectNotify);
        session->emitTimingStage("fetcher-continuation-stalled", false);
        session->notifyReadFinishedOnce();
        if (!session->notifyContinuationRejected(reason)) {
            session->failSession(false, reason);
        }
    }

    muzaiten::native::EventLoop &m_loop;
    muzaiten::native::HttpClient &m_http;
};

struct HostStreamSession::WorkerBridge {
    std::mutex mutex;
    std::condition_variable readyCv;
    muzaiten::native::EventLoop *loop = nullptr;
    HostStreamFetcher::Worker *worker = nullptr;
    bool ready = false;
    bool stopped = false;
    std::jthread thread;

    void start()
    {
        std::unique_lock lock(mutex);
        if (thread.joinable() || stopped) return;
        thread = std::jthread([this]() {
            ::pthread_setname_np(::pthread_self(), "mzt-stream");
            muzaiten::native::EventLoop evLoop;
            muzaiten::native::HttpClient http(evLoop);
            HostStreamFetcher::Worker w(evLoop, http);
            bool shouldRun = false;
            {
                std::lock_guard guard(mutex);
                loop = &evLoop;
                worker = &w;
                ready = true;
                shouldRun = !stopped;
                if (!shouldRun) {
                    evLoop.quit();
                }
            }
            readyCv.notify_all();

            if (shouldRun) {
                evLoop.run();
            }

            {
                std::lock_guard guard(mutex);
                stopped = true;
                loop = nullptr;
                worker = nullptr;
            }
        });
        readyCv.wait(lock, [this]() { return ready || stopped; });
    }

    void stop()
    {
        std::jthread toJoin;
        {
            std::lock_guard lock(mutex);
            stopped = true;
            if (loop != nullptr) {
                loop->quit();
            }
            readyCv.notify_all();
            if (thread.joinable() && thread.get_id() != std::this_thread::get_id()) {
                toJoin = std::move(thread);
            }
        }
        if (toJoin.joinable()) {
            toJoin.join();
        }
    }

    void dispatchStart(const std::shared_ptr<HostStreamSession> &session)
    {
        std::lock_guard lock(mutex);
        if (stopped || loop == nullptr || worker == nullptr) return;
        loop->post([w = worker, session]() {
            w->startSession(session);
        });
    }

    void dispatchResume(const std::shared_ptr<HostStreamSession> &session)
    {
        std::lock_guard lock(mutex);
        if (stopped || loop == nullptr || worker == nullptr) return;
        loop->post([w = worker, session]() {
            w->resumeSession(session);
        });
    }

    void dispatchReopenRange(const std::shared_ptr<HostStreamSession> &session, qint64 offset, quint64 epoch)
    {
        std::lock_guard lock(mutex);
        if (stopped || loop == nullptr || worker == nullptr) return;
        loop->post([w = worker, session, offset, epoch]() {
            w->reopenRangeSession(session, offset, epoch);
        });
    }

    void dispatchCancel(const std::shared_ptr<HostStreamSession> &session)
    {
        std::lock_guard lock(mutex);
        if (stopped || loop == nullptr || worker == nullptr) return;
        loop->post([w = worker, session]() {
            w->cancelSession(session);
        });
    }
};

HostStreamSession::HostStreamSession(std::shared_ptr<WorkerBridge> bridge, NetworkStreamRequest request)
    : m_bridge(std::move(bridge))
    , m_request(std::move(request))
    , m_buffer(m_request.bufferCapacityBytes)
    , m_watermarks([&] {
        StreamWatermarks::Config cfg;
        cfg.capacityBytes = m_request.bufferCapacityBytes;
        if (m_request.prefetchWholeTrack && m_request.durationMs > 0) {
            const double durationSec = static_cast<double>(m_request.durationMs) / 1000.0 + 1.0;
            cfg.baseHighSec = durationSec;
            cfg.maxHighSec = durationSec;
        }
        return cfg;
    }())
    , m_allowSequentialForwardSkip(m_request.allowSequentialForwardSkip)
    , m_workerCtx(std::make_unique<WorkerContext>())
{
    m_watermarks.setHandleHint(m_request.bitrateKbps, m_request.sampleRateHz, m_request.bitDepth,
                               m_request.channels, m_request.codec,
                               m_request.representation.contentLength, m_request.durationMs);
    if (!m_request.initialOpeningBytes.isEmpty()) {
        const qint64 seeded = m_buffer.seedOpening(m_request.initialOpeningBytes);
        m_streamWriteOffset = seeded;
        m_totalBytesReceived = seeded;
        m_hasReadAnyBodyBytes = seeded > 0;
        m_watermarks.observeWavHeader(m_request.initialOpeningBytes.left(128));
    }
}

HostStreamSession::~HostStreamSession()
{
    detachAppsrc();
}

bool HostStreamSession::validateUrlPolicy(QString &url, const QString &deliveryKind)
{
    const std::string raw = url.toStdString();
    if (raw.size() > static_cast<std::size_t>(kMaxUrlBytes)) return false;
    auto parsed = muzaiten::native::parseUrl(raw);
    if (!parsed || !parsed->hasAuthority) return false;
    if (!parsed->userInfo.empty() || parsed->authority.find('@') != std::string::npos || parsed->host.empty()) return false;

    const std::string &scheme = parsed->scheme;
    if (scheme == "http" && muzaiten::native::toLowerAscii(parsed->host) == "localhost") {
        parsed->host = "127.0.0.1";
        parsed->ipv6Host = false;
        url = QString::fromStdString(parsed->toString());
    }

    const QString hostQ = QString::fromStdString(parsed->host);
    const bool loopback = isLoopbackIpLiteral(hostQ);
    if (deliveryKind == QLatin1String("loopback-gateway")) {
        return scheme == "http" && loopback;
    }
    return scheme == "https" || (scheme == "http" && loopback);
}

qint64 HostStreamSession::monotonicMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

qint64 HostStreamSession::currentWallMs() const
{
    if (m_request.clock) return m_request.clock();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

bool HostStreamSession::isExpired() const
{
    return m_request.expiresAtMs > 0 && currentWallMs() >= m_request.expiresAtMs;
}

bool HostStreamSession::mayContinueNow() const
{
    std::function<bool()> hook;
    {
        std::lock_guard lock(m_mutex);
        hook = m_request.mayContinue;
    }
    return !hook || hook();
}

void HostStreamSession::emitTimingStage(const char *stage, bool ok)
{
    std::function<void(const char *, bool)> hook;
    quint64 attempt = 0;
    {
        std::lock_guard lock(m_mutex);
        hook = m_request.timingHook;
        attempt = m_request.timingAttempt;
    }
    if (hook) {
        hook(stage, ok);
    } else if (attempt != 0) {
        PlaybackTiming::mark(attempt, stage, ok);
    }
}

void HostStreamSession::emitHeadersHook(bool ok, const char *reason)
{
    std::function<void(bool, const char *)> hook;
    quint64 attempt = 0;
    {
        std::lock_guard lock(m_mutex);
        hook = m_request.headersHook;
        attempt = m_request.timingAttempt;
    }
    if (hook) {
        hook(ok, reason);
    } else if (attempt != 0) {
        PlaybackTiming::mark(attempt, "source-headers", ok, reason);
    }
}

void HostStreamSession::emitFirstBufferHook()
{
    std::function<void()> hook;
    {
        std::lock_guard lock(m_mutex);
        hook = m_request.firstBufferHook;
    }
    if (hook) {
        hook();
    } else {
        emitTimingStage("source-first-buffer", true);
    }
}

void HostStreamSession::notifyContinuationStalled(bool terminal)
{
    std::function<void(bool)> hook;
    {
        std::lock_guard lock(m_mutex);
        hook = m_request.continuationStalled;
    }
    if (hook) {
        hook(terminal);
    }
}

bool HostStreamSession::notifyContinuationRejected(const QString &reason)
{
    std::function<void(const QString &)> hook;
    {
        std::lock_guard lock(m_mutex);
        hook = m_request.continuationRejected;
    }
    if (hook) {
        hook(reason);
        return true;
    }
    return false;
}

void HostStreamSession::notifyFatalError(const QString &message)
{
    std::function<void(const QString &)> hook;
    {
        std::lock_guard lock(m_mutex);
        hook = m_request.fatalError;
    }
    if (hook) {
        hook(message);
    }
}

void HostStreamSession::rebindRuntimeHooks(RuntimeHooks hooks)
{
    bool alreadyFatal = false;
    QString fatalMessage;
    bool alreadyRejected = false;
    bool alreadyTerminalStall = false;
    {
        std::lock_guard lock(m_mutex);
        m_request.timingAttempt = hooks.timingAttempt;
        m_request.continuationStallTimeoutMs = std::max(100, hooks.continuationStallTimeoutMs);
        m_request.mayContinue = std::move(hooks.mayContinue);
        m_request.timingHook = std::move(hooks.timingHook);
        m_request.headersHook = std::move(hooks.headersHook);
        m_request.firstBufferHook = std::move(hooks.firstBufferHook);
        m_request.continuationStalled = std::move(hooks.continuationStalled);
        m_request.continuationRejected = std::move(hooks.continuationRejected);
        m_request.fatalError = std::move(hooks.fatalError);
        alreadyFatal = m_fatalError;
        fatalMessage = m_fatalMessage;
        alreadyRejected = m_rejected;
        alreadyTerminalStall = m_continuationTerminalNotified;
    }
    if (m_cancelled.load(std::memory_order_acquire)) return;
    if (alreadyFatal) {
        notifyFatalError(fatalMessage);
    } else if (alreadyRejected) {
        notifyContinuationRejected(QStringLiteral("Stream continuation validation failed"));
    } else if (alreadyTerminalStall) {
        notifyContinuationStalled(/*terminal=*/true);
    }
}

bool HostStreamSession::setContinuationStateLocked(StreamContinuationState state)
{
    if (m_continuationState == state) return false;
    m_continuationState = state;
    return true;
}

void HostStreamSession::notifyContinuationState(StreamContinuationState state) const
{
    if (m_request.continuationStateChanged) {
        m_request.continuationStateChanged(state);
    }
}

void HostStreamSession::notifyReadFinishedOnce()
{
    if (!m_readFinishedNotified.exchange(true, std::memory_order_acq_rel)) {
        if (m_request.readFinished) {
            m_request.readFinished();
        }
    }
}

void HostStreamSession::updateAppsrcSize(qint64 totalBytes)
{
    if (totalBytes <= 0) return;
    GstElement *src = nullptr;
    {
        std::lock_guard lock(m_appsrcMutex);
        if (m_appsrc != nullptr) {
            src = GST_ELEMENT(gst_object_ref(m_appsrc));
        }
    }
    if (src != nullptr) {
        gst_app_src_set_size(GST_APP_SRC(src), totalBytes);
        gst_object_unref(src);
    }
}

void HostStreamSession::attachAppsrc(GstElement *appsrc)
{
    if (appsrc == nullptr || !GST_IS_APP_SRC(appsrc)) return;

    qint64 knownSize = m_request.representation.contentLength;
    if (knownSize <= 0) {
        std::lock_guard lock(m_mutex);
        knownSize = m_declaredResponseTotal;
    }
    GstAppSrc *src = GST_APP_SRC(appsrc);
    gst_app_src_set_stream_type(src, GST_APP_STREAM_TYPE_SEEKABLE);
    gst_app_src_set_size(src, knownSize > 0 ? knownSize : -1);
    gst_app_src_set_max_bytes(src, kAppsrcMaxBytes);
    g_object_set(G_OBJECT(appsrc),
                 "format", GST_FORMAT_BYTES,
                 "block", FALSE,
                 "min-percent", 50,
                 nullptr);

    GstAppSrcCallbacks callbacks{};
    callbacks.need_data = +[](GstAppSrc *s, guint len, gpointer data) {
        HostStreamSession::onAppsrcNeedData(s, len, data);
    };
    callbacks.enough_data = +[](GstAppSrc *s, gpointer data) {
        HostStreamSession::onAppsrcEnoughData(s, data);
    };
    callbacks.seek_data = +[](GstAppSrc *s, guint64 off, gpointer data) -> gboolean {
        return HostStreamSession::onAppsrcSeekData(s, off, data);
    };

    GstElement *old = nullptr;
    unsigned long oldProbeId = 0;
    unsigned long newProbeId = 0;
    if (GstPad *srcPad = gst_element_get_static_pad(appsrc, "src")) {
        auto *probeRef = new std::shared_ptr<HostStreamSession>(shared_from_this());
        newProbeId = gst_pad_add_probe(
            srcPad,
            static_cast<GstPadProbeType>(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM),
            onAppsrcSrcPadProbe, probeRef, HostStreamSession::destroyCallbackRef);
        gst_object_unref(srcPad);
    }

    {
        std::lock_guard lock(m_appsrcMutex);
        old = std::exchange(m_appsrc, GST_ELEMENT(gst_object_ref(appsrc)));
        oldProbeId = std::exchange(m_srcPadProbeId, newProbeId);
    }
    if (old != nullptr) {
        if (oldProbeId != 0) {
            if (GstPad *oldPad = gst_element_get_static_pad(old, "src")) {
                gst_pad_remove_probe(oldPad, oldProbeId);
                gst_object_unref(oldPad);
            }
        }
        gst_object_unref(old);
    }

    auto *ref = new std::shared_ptr<HostStreamSession>(shared_from_this());
    gst_app_src_set_callbacks(src, &callbacks, ref, HostStreamSession::destroyCallbackRef);

    bool alreadyFatal = false;
    bool policyViolation = false;
    bool needsPush = false;
    {
        std::lock_guard lock(m_mutex);
        alreadyFatal = m_fatalError;
        policyViolation = m_fatalPolicyViolation;
        needsPush = m_appsrcNeedsData && (m_buffer.bufferedAheadBytes() > 0 || m_buffer.eof());
    }
    if (alreadyFatal) {
        postAppsrcError(policyViolation,
                        policyViolation ? "Media source violates the delivery policy" : "Stream playback failed");
    } else if (needsPush) {
        pushToAppsrc();
    }
}

void HostStreamSession::detachAppsrc()
{
    GstElement *old = nullptr;
    unsigned long oldProbeId = 0;
    {
        std::lock_guard lock(m_appsrcMutex);
        old = std::exchange(m_appsrc, nullptr);
        oldProbeId = std::exchange(m_srcPadProbeId, 0);
    }
    if (old != nullptr) {
        if (oldProbeId != 0) {
            if (GstPad *oldPad = gst_element_get_static_pad(old, "src")) {
                gst_pad_remove_probe(oldPad, oldProbeId);
                gst_object_unref(oldPad);
            }
        }
        GstAppSrcCallbacks empty{};
        gst_app_src_set_callbacks(GST_APP_SRC(old), &empty, nullptr, nullptr);
        gst_object_unref(old);
    }
}

void HostStreamSession::cancel()
{
    if (m_cancelled.exchange(true, std::memory_order_acq_rel)) return;
    detachAppsrc();
    if (m_bridge) {
        m_bridge->dispatchCancel(shared_from_this());
    }
}

void HostStreamSession::observeDurationMs(qint64 durationMs)
{
    if (durationMs <= 0) return;
    std::lock_guard lock(m_mutex);
    const qint64 total = m_request.representation.contentLength > 0
        ? m_request.representation.contentLength
        : m_declaredResponseTotal;
    if (total > 0) {
        m_watermarks.observeDurationAndLength(total, durationMs);
    }
}

void HostStreamSession::observeBitrateBps(double bytesPerSec)
{
    if (bytesPerSec <= 0.0) return;
    std::lock_guard lock(m_mutex);
    m_watermarks.observeContainerBitrate(bytesPerSec);
}

void HostStreamSession::observeDecoderProgress(qint64 positionMs)
{
    if (positionMs < 0) return;
    std::lock_guard lock(m_mutex);
    m_watermarks.observeDecoderProgress(m_buffer.readOffset(), positionMs);
}

void HostStreamSession::setAllowSequentialForwardSkip(bool allow)
{
    std::lock_guard lock(m_mutex);
    m_allowSequentialForwardSkip = allow;
}

void HostStreamSession::setSeekInFlight(bool inFlight)
{
    std::lock_guard lock(m_mutex);
    m_seekInFlight = inFlight;
}

bool HostStreamSession::consumeSequentialSeekRejected()
{
    std::lock_guard lock(m_mutex);
    return std::exchange(m_sequentialSeekRejected, false);
}

bool HostStreamSession::isTimeBuffered(qint64 targetMs, qint64 currentPositionMs) const
{
    std::lock_guard lock(m_mutex);
    const qint64 clampedTarget = std::max<qint64>(0, targetMs);
    const qint64 windowStart = m_buffer.windowStart();
    const qint64 windowEnd = m_buffer.windowEnd();
    if (m_buffer.eof() && windowStart == 0) {
        return true;
    }
    const double bps = m_watermarks.bytesPerSecond();
    if (bps > 0.0) {
        const qint64 minBufferedMs = (windowStart == 0)
            ? 0
            : static_cast<qint64>(std::floor((static_cast<double>(windowStart) / bps) * 1000.0));
        if (clampedTarget < minBufferedMs) {
            return false;
        }
        if (m_buffer.eof()) {
            return true;
        }
        const qint64 maxByBytes = static_cast<qint64>(
            std::floor((static_cast<double>(windowEnd) / bps) * 1000.0));
        const qint64 maxByPos = (currentPositionMs >= 0)
            ? currentPositionMs
                + static_cast<qint64>(std::floor(m_watermarks.bufferedSeconds(m_buffer.bufferedAheadBytes()) * 1000.0))
            : maxByBytes;
        const qint64 maxBufferedMs = std::max(maxByBytes, maxByPos);
        return clampedTarget + 150 <= maxBufferedMs;
    }
    return clampedTarget == 0 && windowStart == 0 && windowEnd > 0;
}

bool HostStreamSession::hasOpeningBuffered() const
{
    std::lock_guard lock(m_mutex);
    return m_buffer.windowStart() == 0 && m_buffer.windowEnd() > 0;
}

bool HostStreamSession::canRewindToStart() const
{
    std::lock_guard lock(m_mutex);
    if (m_cancelled.load(std::memory_order_acquire) || m_fatalError || m_rejected) return false;
    if (m_buffer.windowStart() == 0 && m_buffer.windowEnd() > 0) return true;
    return m_request.representation.mode == StreamRepresentation::Mode::Ranged
        && m_request.representation.contentLength > 0
        && !isExpired();
}

bool HostStreamSession::rewindToStartForReattach(const QByteArray &cachedOpening)
{
    bool wakeWorker = false;
    qint64 reopenOffset = -1;
    quint64 reopenEpoch = 0;
    std::optional<StreamContinuationState> stateNotify;
    {
        std::lock_guard lock(m_mutex);
        if (m_cancelled.load(std::memory_order_acquire) || m_fatalError || m_rejected) return false;
        if (m_buffer.windowStart() == 0 && m_buffer.windowEnd() > 0) {
            m_buffer.seekWithinBuffer(0);
            m_forwardSkipTarget = -1;
            m_sequentialSeekRejected = false;
            m_eosPushed = false;
            m_appsrcNeedsData = false;
            m_seekGeneration.fetch_add(1, std::memory_order_acq_rel);
            m_eosSeekGeneration.store(0, std::memory_order_release);
            if (m_pausedAtHighWatermark && !m_buffer.eof()
                && m_watermarks.shouldResumeReading(m_buffer.bufferedAheadBytes())) {
                m_pausedAtHighWatermark = false;
                m_lastNetworkActivityMs = monotonicMs();
                m_watermarks.noteReadResumed(m_lastNetworkActivityMs);
                m_continuationStallMarkedForCurrentHold = false;
                if (setContinuationStateLocked(StreamContinuationState::Active)) {
                    stateNotify = StreamContinuationState::Active;
                }
                wakeWorker = true;
            }
        } else if (m_request.representation.mode == StreamRepresentation::Mode::Ranged
                   && m_request.representation.contentLength > 0
                   && !isExpired()) {
            ++m_rangeSeeks;
            m_forwardSkipTarget = -1;
            m_sequentialSeekRejected = false;
            m_eosPushed = false;
            m_appsrcNeedsData = false;
            m_pausedAtHighWatermark = false;
            m_continuationStallMarkedForCurrentHold = false;
            m_rangeRetriesAtOffset = 0;
            m_lastRetryOffset = -1;
            m_seekGeneration.fetch_add(1, std::memory_order_acq_rel);
            m_eosSeekGeneration.store(0, std::memory_order_release);
            if (!cachedOpening.isEmpty()) {
                ++m_streamEpoch;
                const qint64 seeded = m_buffer.seedOpening(cachedOpening);
                m_streamWriteOffset = seeded;
                m_expectedStartOffset = seeded;
                if (seeded >= m_request.representation.contentLength) {
                    m_buffer.setEof(true);
                    m_reopeningForSeek = false;
                    m_waitingForInitialBytes = false;
                    if (setContinuationStateLocked(StreamContinuationState::Completed)) {
                        stateNotify = StreamContinuationState::Completed;
                    }
                } else {
                    m_reopeningForSeek = true;
                    m_waitingForInitialBytes = true;
                    if (setContinuationStateLocked(StreamContinuationState::Opening)) {
                        stateNotify = StreamContinuationState::Opening;
                    }
                    reopenOffset = seeded;
                    reopenEpoch = m_streamEpoch;
                }
            } else {
                ++m_streamEpoch;
                m_buffer.resetAtOffset(0);
                m_streamWriteOffset = 0;
                m_expectedStartOffset = 0;
                m_reopeningForSeek = true;
                m_waitingForInitialBytes = true;
                if (setContinuationStateLocked(StreamContinuationState::Opening)) {
                    stateNotify = StreamContinuationState::Opening;
                }
                reopenOffset = 0;
                reopenEpoch = m_streamEpoch;
            }
        } else {
            return false;
        }
    }
    if (stateNotify) notifyContinuationState(*stateNotify);
    if (reopenOffset >= 0 && m_bridge) {
        m_bridge->dispatchReopenRange(shared_from_this(), reopenOffset, reopenEpoch);
    } else if (wakeWorker && m_bridge) {
        m_bridge->dispatchResume(shared_from_this());
    }
    return true;
}

qint64 HostStreamSession::totalBytesReceived() const
{
    std::lock_guard lock(m_mutex);
    return m_totalBytesReceived;
}

QString HostStreamSession::lastFailureCode() const
{
    std::lock_guard lock(m_mutex);
    return m_lastFailureCode;
}

StreamContinuationState HostStreamSession::continuationState() const
{
    std::lock_guard lock(m_mutex);
    return m_continuationState;
}

HostStreamStats HostStreamSession::stats() const
{
    std::lock_guard lock(m_mutex);
    HostStreamStats out;
    out.capacityBytes = m_buffer.capacityBytes();
    out.storedBytes = m_buffer.storedBytes();
    out.bufferedAheadBytes = m_buffer.bufferedAheadBytes();
    out.retainedBehindBytes = m_buffer.retainedBehindBytes();
    out.windowStart = m_buffer.windowStart();
    out.windowEnd = m_buffer.windowEnd();
    out.readOffset = m_buffer.readOffset();
    out.totalBytesReceived = m_totalBytesReceived;
    out.bytesPerSecond = m_watermarks.bytesPerSecond();
    out.bufferedSeconds = m_watermarks.bufferedSeconds(out.bufferedAheadBytes);
    out.lowWatermarkSec = m_watermarks.lowWatermarkSec();
    out.highWatermarkSec = m_watermarks.highWatermarkSec();
    out.jitterSec = m_watermarks.jitterSec();
    out.eof = m_buffer.eof();
    out.pausedAtHighWatermark = m_pausedAtHighWatermark;
    out.rangeRequestsSent = m_rangeRequestsSent;
    out.inBufferSeeks = m_inBufferSeeks;
    out.rangeSeeks = m_rangeSeeks;
    out.underruns = m_underruns;
    out.continuationState = m_continuationState;
    return out;
}

QByteArray HostStreamSession::snapshotOpening(qint64 maxBytes) const
{
    std::lock_guard lock(m_mutex);
    return m_buffer.snapshotOpening(maxBytes);
}

QByteArray HostStreamSession::readBytes(qint64 maxBytes, qint64 *outOffset)
{
    QByteArray slice;
    bool wakeWorker = false;
    std::optional<StreamContinuationState> activeNotify;
    {
        std::lock_guard lock(m_mutex);
        if (m_cancelled.load(std::memory_order_acquire) || m_fatalError || m_rejected) return {};
        slice = m_buffer.read(maxBytes, outOffset);
        if (slice.isEmpty() && !m_buffer.eof() && m_firstByteReceived && !m_waitingForInitialBytes) {
            ++m_underruns;
            m_watermarks.noteUnderrun(monotonicMs());
        }
        if (m_pausedAtHighWatermark && !m_buffer.eof()
            && m_watermarks.shouldResumeReading(m_buffer.bufferedAheadBytes())) {
            m_pausedAtHighWatermark = false;
            m_lastNetworkActivityMs = monotonicMs();
            m_watermarks.noteReadResumed(m_lastNetworkActivityMs);
            m_continuationStallMarkedForCurrentHold = false;
            if (setContinuationStateLocked(StreamContinuationState::Active)) {
                activeNotify = StreamContinuationState::Active;
            }
            wakeWorker = true;
        }
    }
    if (activeNotify) notifyContinuationState(*activeNotify);
    if (wakeWorker && m_bridge) {
        m_bridge->dispatchResume(shared_from_this());
    }
    return slice;
}

bool HostStreamSession::requestSeek(qint64 offset)
{
    bool hasAppsrc = false;
    {
        std::lock_guard appsrcLock(m_appsrcMutex);
        hasAppsrc = (m_appsrc != nullptr);
    }
    bool wakeWorker = false;
    qint64 reopenOffset = -1;
    quint64 reopenEpoch = 0;
    std::optional<StreamContinuationState> stateNotify;
    {
        std::lock_guard lock(m_mutex);
        if (m_cancelled.load(std::memory_order_acquire) || m_fatalError || m_rejected) return false;

        if (offset == m_buffer.readOffset() || m_buffer.canSeekWithinBuffer(offset)) {
            if (m_buffer.canSeekWithinBuffer(offset)) {
                m_buffer.seekWithinBuffer(offset);
            }
            m_forwardSkipTarget = -1;
            if (offset != 0 || m_firstByteReceived) ++m_inBufferSeeks;
            if (m_pausedAtHighWatermark && !m_buffer.eof()
                && m_watermarks.shouldResumeReading(m_buffer.bufferedAheadBytes())) {
                m_pausedAtHighWatermark = false;
                m_lastNetworkActivityMs = monotonicMs();
                m_watermarks.noteReadResumed(m_lastNetworkActivityMs);
                m_continuationStallMarkedForCurrentHold = false;
                if (setContinuationStateLocked(StreamContinuationState::Active)) {
                    stateNotify = StreamContinuationState::Active;
                }
                wakeWorker = true;
            }
        } else if (m_request.representation.mode == StreamRepresentation::Mode::Ranged) {
            if (offset < 0 || offset >= m_request.representation.contentLength) return false;
            ++m_rangeSeeks;
            ++m_streamEpoch;
            m_buffer.resetAtOffset(offset);
            m_streamWriteOffset = offset;
            m_expectedStartOffset = offset;
            m_reopeningForSeek = true;
            m_waitingForInitialBytes = true;
            m_pausedAtHighWatermark = false;
            m_continuationStallMarkedForCurrentHold = false;
            m_rangeRetriesAtOffset = 0;
            m_lastRetryOffset = -1;
            if (setContinuationStateLocked(StreamContinuationState::Opening)) {
                stateNotify = StreamContinuationState::Opening;
            }
            reopenOffset = offset;
            reopenEpoch = m_streamEpoch;
        } else {
            if ((m_allowSequentialForwardSkip || m_seekInFlight) && !m_buffer.eof()
                && offset >= m_buffer.windowEnd()) {
                m_forwardSkipTarget = offset;
                m_buffer.advanceReadToEnd();
                if (m_pausedAtHighWatermark) {
                    m_pausedAtHighWatermark = false;
                    m_lastNetworkActivityMs = monotonicMs();
                    m_watermarks.noteReadResumed(m_lastNetworkActivityMs);
                    m_continuationStallMarkedForCurrentHold = false;
                    if (setContinuationStateLocked(StreamContinuationState::Active)) {
                        stateNotify = StreamContinuationState::Active;
                    }
                    wakeWorker = true;
                }
            } else {
                m_sequentialSeekRejected = true;
                return false;
            }
        }

        // Only advance seek generation and pause pushes once the seek is accepted,
        // so a refused upstream probe never disturbs an ongoing stream segment.
        m_seekGeneration.fetch_add(1, std::memory_order_acq_rel);
        m_eosSeekGeneration.store(0, std::memory_order_release);
        m_eosPushed = false;
        m_appsrcNeedsData = !hasAppsrc;
    }

    if (stateNotify) notifyContinuationState(*stateNotify);
    if (reopenOffset >= 0 && m_bridge) {
        m_bridge->dispatchReopenRange(shared_from_this(), reopenOffset, reopenEpoch);
    } else if (wakeWorker && m_bridge) {
        m_bridge->dispatchResume(shared_from_this());
    }
    return true;
}

void HostStreamSession::pushToAppsrc()
{
    if (m_cancelled.load(std::memory_order_acquire)) return;

    {
        std::lock_guard lock(m_mutex);
        if (m_pushInProgress) {
            m_pushRequested = true;
            return;
        }
        m_pushInProgress = true;
        m_pushRequested = false;
    }

    for (;;) {
        GstElement *src = nullptr;
        {
            std::lock_guard lock(m_appsrcMutex);
            if (m_appsrc != nullptr) {
                src = GST_ELEMENT(gst_object_ref(m_appsrc));
            }
        }

        QByteArray chunk;
        qint64 offset = 0;
        quint64 chunkGen = 0;
        bool sendEos = false;
        bool markFirstBuffer = false;
        bool wakeWorker = false;
        bool retry = false;
        bool done = false;
        std::optional<StreamContinuationState> activeNotify;

        {
            std::lock_guard lock(m_mutex);
            const bool requested = std::exchange(m_pushRequested, false);
            if (m_cancelled.load(std::memory_order_acquire) || m_fatalError || m_rejected) {
                m_pushInProgress = false;
                done = true;
            } else if (src == nullptr) {
                if (requested) {
                    retry = true;
                } else {
                    m_pushInProgress = false;
                    done = true;
                }
            } else if (!m_appsrcNeedsData) {
                m_pushInProgress = false;
                done = true;
            } else if (m_buffer.bufferedAheadBytes() > 0) {
                chunkGen = m_seekGeneration.load(std::memory_order_acquire);
                chunk = m_buffer.read(kAppsrcPushChunkBytes, &offset);
                if (!chunk.isEmpty() && !m_firstBufferPushed) {
                    m_firstBufferPushed = true;
                    markFirstBuffer = true;
                }
                if (m_pausedAtHighWatermark && !m_buffer.eof()
                    && m_watermarks.shouldResumeReading(m_buffer.bufferedAheadBytes())) {
                    m_pausedAtHighWatermark = false;
                    m_lastNetworkActivityMs = monotonicMs();
                    m_watermarks.noteReadResumed(m_lastNetworkActivityMs);
                    m_continuationStallMarkedForCurrentHold = false;
                    if (setContinuationStateLocked(StreamContinuationState::Active)) {
                        activeNotify = StreamContinuationState::Active;
                    }
                    wakeWorker = true;
                }
            } else if (m_buffer.eof() && !m_eosPushed) {
                chunkGen = m_seekGeneration.load(std::memory_order_acquire);
                m_eosSeekGeneration.store(chunkGen, std::memory_order_release);
                m_eosPushed = true;
                sendEos = true;
            } else {
                m_pushInProgress = false;
                done = true;
            }
        }

        if (done) {
            if (src != nullptr) gst_object_unref(src);
            return;
        }
        if (retry) {
            if (src != nullptr) gst_object_unref(src);
            continue;
        }

        if (activeNotify) notifyContinuationState(*activeNotify);
        if (wakeWorker && m_bridge) {
            m_bridge->dispatchResume(shared_from_this());
        }

        if (!chunk.isEmpty()) {
            if (m_seekGeneration.load(std::memory_order_acquire) != chunkGen) {
                gst_object_unref(src);
                continue;
            }
            GstBuffer *gstBuf = gst_buffer_new_allocate(nullptr, static_cast<gsize>(chunk.size()), nullptr);
            if (gstBuf == nullptr) {
                gst_object_unref(src);
                std::lock_guard lock(m_mutex);
                m_pushInProgress = false;
                return;
            }
            gst_buffer_fill(gstBuf, 0, chunk.constData(), static_cast<gsize>(chunk.size()));
            GST_BUFFER_OFFSET(gstBuf) = static_cast<guint64>(offset);
            GST_BUFFER_OFFSET_END(gstBuf) = static_cast<guint64>(offset + chunk.size());
            gst_mini_object_set_qdata(GST_MINI_OBJECT_CAST(gstBuf), seekGenerationQuark(),
                                      GSIZE_TO_POINTER(static_cast<gsize>(chunkGen)), nullptr);

            if (m_seekGeneration.load(std::memory_order_acquire) != chunkGen) {
                gst_buffer_unref(gstBuf);
                gst_object_unref(src);
                continue;
            }

            const GstFlowReturn ret = gst_app_src_push_buffer(GST_APP_SRC(src), gstBuf);
            gst_object_unref(src);
            if (markFirstBuffer) {
                emitFirstBufferHook();
            }
            if (ret != GST_FLOW_OK) {
                std::lock_guard lock(m_mutex);
                if (!m_pushRequested) {
                    m_pushInProgress = false;
                    return;
                }
            }
            continue;
        }

        if (sendEos) {
            if (m_seekGeneration.load(std::memory_order_acquire) != chunkGen) {
                gst_object_unref(src);
                continue;
            }
            gst_app_src_end_of_stream(GST_APP_SRC(src));
            gst_object_unref(src);
            std::lock_guard lock(m_mutex);
            if (!m_pushRequested) {
                m_pushInProgress = false;
                return;
            }
            continue;
        }

        gst_object_unref(src);
    }
}

void HostStreamSession::postAppsrcError(bool policyViolation, const char *message)
{
    GstElement *src = nullptr;
    {
        std::lock_guard lock(m_appsrcMutex);
        if (m_appsrc == nullptr) return;
        src = GST_ELEMENT(gst_object_ref(m_appsrc));
    }
    if (policyViolation) {
        GST_ELEMENT_ERROR(src, RESOURCE, SETTINGS, ("%s", message), (nullptr));
    } else {
        GST_ELEMENT_ERROR(src, RESOURCE, READ, ("%s", message), (nullptr));
    }
    gst_object_unref(src);
}

void HostStreamSession::failSession(bool policyViolation, const QString &hostMessage)
{
    bool firstFail = false;
    std::optional<StreamContinuationState> failNotify;
    {
        std::lock_guard lock(m_mutex);
        if (m_fatalError || m_cancelled.load(std::memory_order_acquire)) return;
        m_fatalError = true;
        m_fatalPolicyViolation = policyViolation;
        m_fatalMessage = hostMessage;
        m_lastFailureCode = policyViolation
            ? QStringLiteral("delivery_policy_violation")
            : QStringLiteral("source_open_failed");
        if (setContinuationStateLocked(StreamContinuationState::Failed)) {
            failNotify = StreamContinuationState::Failed;
        }
        firstFail = true;
    }
    if (!firstFail) return;
    if (failNotify) notifyContinuationState(*failNotify);
    notifyReadFinishedOnce();
    postAppsrcError(policyViolation,
                    policyViolation ? "Media source violates the delivery policy" : "Stream playback failed");
    notifyFatalError(hostMessage);
}

void HostStreamSession::onAppsrcNeedData(void *, unsigned int, void *userData)
{
    auto *ref = static_cast<std::shared_ptr<HostStreamSession> *>(userData);
    if (ref == nullptr || !(*ref)) return;
    auto session = *ref;
    if (session->m_cancelled.load(std::memory_order_acquire)) return;

    bool fatal = false;
    bool fatalPolicy = false;
    bool reopenStalledRangeForSeek = false;
    qint64 reopenOffset = -1;
    quint64 reopenEpoch = 0;
    {
        std::lock_guard lock(session->m_mutex);
        session->m_appsrcNeedsData = true;
        fatal = session->m_fatalError;
        fatalPolicy = session->m_fatalPolicyViolation;
        if (!fatal && session->m_buffer.bufferedAheadBytes() == 0 && !session->m_buffer.eof()
            && session->m_firstByteReceived && !session->m_waitingForInitialBytes
            && !session->m_reopeningForSeek && session->m_forwardSkipTarget < 0) {
            ++session->m_underruns;
            const qint64 now = monotonicMs();
            session->m_watermarks.noteUnderrun(now);
            const bool isRanged = session->m_request.representation.mode == StreamRepresentation::Mode::Ranged;
            const int seekThreshold = std::min(session->m_request.continuationStallTimeoutMs, kSeekStarvationRetryMs);
            if (isRanged && session->m_seekInFlight && !session->m_pausedAtHighWatermark
                && !session->m_fatalError && !session->m_rejected
                && (now - session->m_lastNetworkActivityMs) >= seekThreshold
                && session->m_buffer.windowEnd() < session->m_request.representation.contentLength) {
                const qint64 end = session->m_buffer.windowEnd();
                if (session->m_lastRetryOffset != end) {
                    session->m_lastRetryOffset = end;
                    session->m_rangeRetriesAtOffset = 0;
                }
                if (session->m_rangeRetriesAtOffset < kMaxRangeRetriesPerOffset) {
                    ++session->m_rangeRetriesAtOffset;
                    session->m_reopeningForSeek = true;
                    session->m_waitingForInitialBytes = true;
                    reopenStalledRangeForSeek = true;
                    reopenOffset = end;
                    reopenEpoch = session->m_streamEpoch;
                }
            }
        }
    }
    if (fatal) {
        session->postAppsrcError(fatalPolicy,
                                 fatalPolicy ? "Media source violates the delivery policy" : "Stream playback failed");
        return;
    }
    if (reopenStalledRangeForSeek && session->m_bridge) {
        session->m_bridge->dispatchReopenRange(session, reopenOffset, reopenEpoch);
    }
    session->pushToAppsrc();
}

void HostStreamSession::onAppsrcEnoughData(void *, void *userData)
{
    auto *ref = static_cast<std::shared_ptr<HostStreamSession> *>(userData);
    if (ref == nullptr || !(*ref)) return;
    auto session = *ref;
    std::lock_guard lock(session->m_mutex);
    session->m_appsrcNeedsData = false;
}

int HostStreamSession::onAppsrcSeekData(void *, unsigned long long offset, void *userData)
{
    auto *ref = static_cast<std::shared_ptr<HostStreamSession> *>(userData);
    if (ref == nullptr || !(*ref)) return FALSE;
    auto session = *ref;
    return session->requestSeek(static_cast<qint64>(offset)) ? TRUE : FALSE;
}

void HostStreamSession::destroyCallbackRef(void *userData)
{
    delete static_cast<std::shared_ptr<HostStreamSession> *>(userData);
}

HostStreamFetcher::HostStreamFetcher(QObject *parent)
    : QObject(parent)
{
}

HostStreamFetcher::~HostStreamFetcher()
{
    cancelAll();
    if (m_bridge) {
        m_bridge->stop();
    }
}

void HostStreamFetcher::ensureWorkerStarted()
{
    if (m_bridge) return;
    m_bridge = std::make_shared<HostStreamSession::WorkerBridge>();
    m_bridge->start();
}

std::shared_ptr<HostStreamSession> HostStreamFetcher::open(NetworkStreamRequest request)
{
    cancelAll();
    ensureWorkerStarted();
    auto session = std::make_shared<HostStreamSession>(m_bridge, std::move(request));
    m_activeSession = session;
    m_bridge->dispatchStart(session);
    return session;
}

void HostStreamFetcher::cancelAll()
{
    if (auto active = m_activeSession.lock()) {
        active->cancel();
    }
    m_activeSession.reset();
}
