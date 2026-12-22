#include "playback/HostStreamFetcher.h"

#include "core/PlaybackTiming.h"

#include <QDateTime>
#include <QHostAddress>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QThread>
#include <QTimer>

#include <gst/app/gstappsrc.h>
#include <gst/gst.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <optional>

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

QString headerString(QNetworkReply *reply, const QByteArray &name)
{
    if (reply == nullptr) return {};
    return QString::fromLatin1(reply->rawHeader(name)).trimmed();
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
    QPointer<QNetworkReply> reply;
    QPointer<QTimer> stallTimer;
    bool headersValidated = false;
    bool replyFinished = false;
    QNetworkReply::NetworkError replyError = QNetworkReply::NoError;
    qint64 requestStartOffset = 0;
    bool isContinuationRequest = false;
    bool sentRangeHeader = false;
    quint64 replyGeneration = 0;
    quint64 streamEpoch = 0;
    qint64 lastReplyBytesAvailable = 0;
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
};

class HostStreamFetcher::Worker final : public QObject {
public:
    explicit Worker(QObject *parent = nullptr)
        : QObject(parent)
    {
    }

    ~Worker() override = default;

    QNetworkAccessManager *managerFor(bool loopback)
    {
        if (loopback) {
            if (m_loopbackNam == nullptr) {
                m_loopbackNam = new QNetworkAccessManager(this);
                m_loopbackNam->setProxy(QNetworkProxy(QNetworkProxy::NoProxy));
                m_loopbackNam->setCache(nullptr);
                m_loopbackNam->setRedirectPolicy(QNetworkRequest::ManualRedirectPolicy);
            }
            return m_loopbackNam;
        }
        if (m_directNam == nullptr) {
            m_directNam = new QNetworkAccessManager(this);
            m_directNam->setCache(nullptr);
            m_directNam->setRedirectPolicy(QNetworkRequest::ManualRedirectPolicy);
        }
        return m_directNam;
    }

    void startSession(const std::shared_ptr<HostStreamSession> &session)
    {
        if (!session || session->isCancelled()) return;

        QUrl url = session->m_request.url;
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
        drainReply(session, ctx->replyGeneration);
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
        if (session->m_workerCtx && session->m_workerCtx->stallTimer) {
            session->m_workerCtx->stallTimer->stop();
            session->m_workerCtx->stallTimer->deleteLater();
            session->m_workerCtx->stallTimer = nullptr;
        }
        session->notifyReadFinishedOnce();
    }

private:
    void abortCurrentReply(const std::shared_ptr<HostStreamSession> &session)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr) return;
        ++ctx->replyGeneration;
        if (ctx->stallTimer) ctx->stallTimer->stop();
        if (ctx->reply) {
            QNetworkReply *old = ctx->reply;
            ctx->reply = nullptr;
            session->m_readerOpen.store(false, std::memory_order_release);
            old->disconnect(this);
            old->abort();
            old->deleteLater();
        }
        ctx->headersValidated = false;
        ctx->replyFinished = false;
        ctx->replyError = QNetworkReply::NoError;
        ctx->lastReplyBytesAvailable = 0;
        ctx->clearPendingBytes();
    }

    void ensureStallTimer(const std::shared_ptr<HostStreamSession> &session)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr) return;
        if (ctx->stallTimer == nullptr) {
            ctx->stallTimer = new QTimer(this);
            ctx->stallTimer->setInterval(kStallCheckIntervalMs);
            std::weak_ptr<HostStreamSession> weak = session;
            connect(ctx->stallTimer, &QTimer::timeout, this, [this, weak]() {
                if (auto live = weak.lock()) checkContinuationStall(live);
            });
        }
        if (!ctx->stallTimer->isActive()) {
            ctx->stallTimer->start();
        }
    }

    void openHttpRequest(const std::shared_ptr<HostStreamSession> &session, qint64 offset, bool isContinuation)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr || session->isCancelled()) return;
        abortCurrentReply(session);

        const QUrl &url = session->m_request.url;
        const bool loopback = url.scheme().compare(QLatin1String("http"), Qt::CaseInsensitive) == 0;
        QNetworkAccessManager *nam = managerFor(loopback);

        QNetworkRequest req(url);
        req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
        req.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
        req.setAttribute(QNetworkRequest::CacheSaveControlAttribute, false);
        req.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
        req.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
        req.setAttribute(QNetworkRequest::AutoDeleteReplyOnFinishAttribute, false);
        req.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
        if (loopback) {
            req.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
        }
        req.setRawHeader("Accept-Encoding", "identity");

        const bool isRanged = session->m_request.representation.mode == StreamRepresentation::Mode::Ranged;
        const bool sendRange = isRanged && (offset > 0 || isContinuation);
        if (sendRange) {
            req.setRawHeader("Range", "bytes=" + QByteArray::number(offset) + "-");
            std::lock_guard lock(session->m_mutex);
            ++session->m_rangeRequestsSent;
        }

        const quint64 gen = ++ctx->replyGeneration;
        ctx->headersValidated = false;
        ctx->replyFinished = false;
        ctx->replyError = QNetworkReply::NoError;
        ctx->lastReplyBytesAvailable = 0;
        ctx->requestStartOffset = offset;
        ctx->isContinuationRequest = isContinuation;
        ctx->sentRangeHeader = sendRange;

        {
            std::lock_guard lock(session->m_mutex);
            ctx->streamEpoch = session->m_streamEpoch;
            session->m_lastNetworkActivityMs = HostStreamSession::monotonicMs();
            session->m_watermarks.noteReadResumed(session->m_lastNetworkActivityMs);
        }

        QNetworkReply *reply = nam->get(req);
        reply->setReadBufferSize(kReplyReadBufferBytes);
        ctx->reply = reply;
        session->m_readerOpen.store(true, std::memory_order_release);
        ensureStallTimer(session);

        std::weak_ptr<HostStreamSession> weak = session;
        connect(reply, &QNetworkReply::metaDataChanged, this, [this, weak, gen]() {
            if (auto live = weak.lock()) validateHeadersIfNeeded(live, gen);
        });
        connect(reply, &QNetworkReply::readyRead, this, [this, weak, gen]() {
            if (auto live = weak.lock()) drainReply(live, gen);
        });
        connect(reply, &QNetworkReply::finished, this, [this, weak, gen]() {
            if (auto live = weak.lock()) onReplyFinished(live, gen);
        });
    }

    bool validateHeadersIfNeeded(const std::shared_ptr<HostStreamSession> &session, quint64 gen)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr || ctx->replyGeneration != gen || ctx->reply == nullptr || session->isCancelled()) {
            return false;
        }
        if (ctx->headersValidated) return true;

        QNetworkReply *reply = ctx->reply;
        const QVariant statusAttr = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
        if (!statusAttr.isValid()) return false;

        const int status = statusAttr.toInt();
        const QString contentType = headerString(reply, "Content-Type");
        const QString contentRange = headerString(reply, "Content-Range");
        const QString responseEtag = headerString(reply, "ETag");
        const QString responseIdentity = headerString(reply, "X-Muzaiten-Representation-Id");
        qint64 responseContentLength = -1;
        const QString clRaw = headerString(reply, "Content-Length");
        if (!clRaw.isEmpty()) {
            bool ok = false;
            const qint64 parsed = clRaw.toLongLong(&ok);
            if (ok && parsed >= 0) responseContentLength = parsed;
        }

        const bool redirect = (status >= 300 && status < 400) || !headerString(reply, "Location").isEmpty();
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

    void drainReply(const std::shared_ptr<HostStreamSession> &session, quint64 gen)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr || ctx->replyGeneration != gen || session->isCancelled()) return;
        if (ctx->reply == nullptr) return;
        if (!validateHeadersIfNeeded(session, gen)) return;

        while (ctx->reply != nullptr && ctx->replyGeneration == gen && !session->isCancelled()) {
            const qint64 pendingAvail = ctx->pendingBytesRemaining();
            qint64 available = pendingAvail;
            if (pendingAvail == 0) {
                ctx->clearPendingBytes();
                available = ctx->reply->bytesAvailable();
                if (available > ctx->lastReplyBytesAvailable) {
                    ctx->lastReplyBytesAvailable = available;
                    std::lock_guard lock(session->m_mutex);
                    session->m_lastNetworkActivityMs = HostStreamSession::monotonicMs();
                }
            }
            if (available <= 0) break;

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
                } else if (session->m_watermarks.shouldPauseReading(session->m_buffer.bufferedAheadBytes())) {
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
                        maxTake = std::min<qint64>({available, kReplyReadBufferBytes, room});
                    }
                }
            }

            if (pausedNotify) session->notifyContinuationState(*pausedNotify);
            if (shouldPause) {
                // Keep the stall timer active while paused so a silent hold
                // (when the reply read buffer is not full) or premature close
                // surfaces promptly without treating genuine backpressure as a stall.
                return;
            }
            if (maxTake <= 0) break;

            bool fromNetwork = false;
            QByteArray freshChunk;
            const char *srcData = nullptr;
            qint64 srcLen = 0;
            if (pendingAvail == 0) {
                freshChunk = ctx->reply->read(maxTake);
                ctx->lastReplyBytesAvailable = ctx->reply ? ctx->reply->bytesAvailable() : 0;
                if (freshChunk.isEmpty()) break;
                fromNetwork = true;
                srcData = freshChunk.constData();
                srcLen = freshChunk.size();
            } else {
                srcData = ctx->pendingBytes.constData() + ctx->pendingOffset;
                srcLen = pendingAvail;
            }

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
                    if (fromNetwork) {
                        // Sniff the initial bytes at offset 0 for adaptive manifests and WAV byteRate.
                        if (!session->m_sniffChecked && session->m_streamWriteOffset < 128) {
                            const qsizetype need = static_cast<qsizetype>(128 - session->m_sniffPrefix.size());
                            if (need > 0) {
                                session->m_sniffPrefix.append(freshChunk.left(need));
                            }
                            if (looksLikeAdaptiveManifest(session->m_sniffPrefix)) {
                                adaptiveManifestDetected = true;
                            } else if (session->m_sniffPrefix.size() >= 44) {
                                session->m_watermarks.observeWavHeader(session->m_sniffPrefix);
                                session->m_sniffChecked = true;
                            }
                        }
                    }

                    if (!adaptiveManifestDetected) {
                        const qint64 now = HostStreamSession::monotonicMs();
                        if (fromNetwork) {
                            session->m_watermarks.noteNetworkChunk(freshChunk.size(), now);
                            session->m_lastNetworkActivityMs = now;
                            session->m_totalBytesReceived += freshChunk.size();
                        }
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

                        if (consumed < srcLen) {
                            if (fromNetwork) {
                                ctx->pendingBytes = freshChunk.mid(static_cast<qsizetype>(consumed));
                                ctx->pendingOffset = 0;
                            } else {
                                ctx->pendingOffset += static_cast<qsizetype>(consumed);
                            }
                            pausedAfterSpill = true;
                            session->m_pausedAtHighWatermark = true;
                            if (session->m_continuationState != StreamContinuationState::Stalled
                                && session->setContinuationStateLocked(StreamContinuationState::PausedAtHighWatermark)) {
                                activeNotify = StreamContinuationState::PausedAtHighWatermark;
                            }
                        } else if (!fromNetwork) {
                            ctx->clearPendingBytes();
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
            if (pausedAfterSpill) return;
        }

        if (ctx->replyGeneration == gen && ctx->replyFinished
            && ctx->pendingBytesRemaining() == 0
            && (ctx->reply == nullptr || ctx->reply->bytesAvailable() == 0)) {
            completeReply(session, gen);
        }
    }

    void onReplyFinished(const std::shared_ptr<HostStreamSession> &session, quint64 gen)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr || ctx->replyGeneration != gen || ctx->reply == nullptr || session->isCancelled()) {
            return;
        }
        session->m_readerOpen.store(false, std::memory_order_release);
        ctx->replyFinished = true;
        ctx->replyError = ctx->reply->error();

        if (!ctx->headersValidated && ctx->reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).isValid()) {
            if (!validateHeadersIfNeeded(session, gen)) return;
        }
        const qint64 bufferedInWorker = ctx->pendingBytesRemaining()
            + (ctx->reply ? ctx->reply->bytesAvailable() : 0);
        if (ctx->reply && bufferedInWorker > 0 && ctx->headersValidated) {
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
                    const bool premature = (ctx->replyError != QNetworkReply::NoError)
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
            drainReply(session, gen);
            return;
        }
        completeReply(session, gen);
    }

    void completeReply(const std::shared_ptr<HostStreamSession> &session, quint64 gen)
    {
        auto *ctx = session->m_workerCtx.get();
        if (ctx == nullptr || ctx->replyGeneration != gen || session->isCancelled()) return;

        const QNetworkReply::NetworkError err = ctx->replyError;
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

            const bool premature = (err != QNetworkReply::NoError)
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
        if (ctx == nullptr || ctx->reply == nullptr || session->isCancelled()) return;

        // While paused at the high watermark, a full reply read buffer (or an
        // already-completed reply) proves backpressure is engaged rather than a
        // silent upstream stall. Only open receive capacity that remains silent
        // past the threshold counts as a stalled continuation.
        const bool backpressured = ctx->replyFinished
            || ctx->pendingBytesRemaining() > 0
            || ctx->reply->bytesAvailable() >= kReplyReadBufferBytes;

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

    QNetworkAccessManager *m_loopbackNam = nullptr;
    QNetworkAccessManager *m_directNam = nullptr;
};

struct HostStreamSession::WorkerBridge {
    std::mutex mutex;
    HostStreamFetcher::Worker *worker = nullptr;
    bool stopped = false;

    void dispatchStart(const std::shared_ptr<HostStreamSession> &session)
    {
        std::lock_guard lock(mutex);
        if (stopped || worker == nullptr) return;
        QMetaObject::invokeMethod(worker, [w = worker, session]() {
            w->startSession(session);
        }, Qt::QueuedConnection);
    }

    void dispatchResume(const std::shared_ptr<HostStreamSession> &session)
    {
        std::lock_guard lock(mutex);
        if (stopped || worker == nullptr) return;
        QMetaObject::invokeMethod(worker, [w = worker, session]() {
            w->resumeSession(session);
        }, Qt::QueuedConnection);
    }

    void dispatchReopenRange(const std::shared_ptr<HostStreamSession> &session, qint64 offset, quint64 epoch)
    {
        std::lock_guard lock(mutex);
        if (stopped || worker == nullptr) return;
        QMetaObject::invokeMethod(worker, [w = worker, session, offset, epoch]() {
            w->reopenRangeSession(session, offset, epoch);
        }, Qt::QueuedConnection);
    }

    void dispatchCancel(const std::shared_ptr<HostStreamSession> &session)
    {
        std::lock_guard lock(mutex);
        if (stopped || worker == nullptr) return;
        QMetaObject::invokeMethod(worker, [w = worker, session]() {
            w->cancelSession(session);
        }, Qt::QueuedConnection);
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

bool HostStreamSession::validateUrlPolicy(QUrl &url, const QString &deliveryKind)
{
    if (!url.isValid() || url.isRelative()) return false;
    if (url.toEncoded().size() > kMaxUrlBytes) return false;
    if (!url.userInfo().isEmpty() || url.host().isEmpty()) return false;

    const QString scheme = url.scheme().toLower();
    if (scheme == QLatin1String("http")
        && url.host().compare(QLatin1String("localhost"), Qt::CaseInsensitive) == 0) {
        url.setHost(QStringLiteral("127.0.0.1"));
    }

    QHostAddress addr;
    const bool loopback = addr.setAddress(url.host()) && addr.isLoopback();
    if (deliveryKind == QLatin1String("loopback-gateway")) {
        return scheme == QLatin1String("http") && loopback;
    }
    return scheme == QLatin1String("https") || (scheme == QLatin1String("http") && loopback);
}

qint64 HostStreamSession::monotonicMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

qint64 HostStreamSession::currentWallMs() const
{
    if (m_request.clock) return m_request.clock();
    return QDateTime::currentMSecsSinceEpoch();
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
        std::lock_guard lock(m_bridge->mutex);
        m_bridge->stopped = true;
        m_bridge->worker = nullptr;
    }
    if (m_thread != nullptr) {
        if (m_worker != nullptr) {
            QMetaObject::invokeMethod(m_worker, [worker = m_worker]() {
                delete worker;
            }, Qt::BlockingQueuedConnection);
            m_worker = nullptr;
        }
        m_thread->quit();
        m_thread->wait();
        delete m_thread;
        m_thread = nullptr;
    }
}

void HostStreamFetcher::ensureWorkerStarted()
{
    if (m_thread != nullptr) return;
    m_thread = new QThread;
    m_thread->setObjectName(QStringLiteral("muzaiten-stream-fetcher"));
    m_worker = new Worker;
    m_worker->moveToThread(m_thread);
    m_bridge = std::make_shared<HostStreamSession::WorkerBridge>();
    m_bridge->worker = m_worker;
    m_thread->start();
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
