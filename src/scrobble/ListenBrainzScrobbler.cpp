#include "scrobble/ListenBrainzScrobbler.h"

#include "core/QtEventLoopBridge.h"
#include "native/Crypto.h"
#include "native/Log.h"
#include "scrobble/ListenBrainzUrl.h"

#include <QJsonArray>
#include <QJsonDocument>

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>

namespace {
constexpr int maxListensPerImport = 99;
constexpr int maxConsecutiveSubmissionFailures = 3;
// Minimum seconds between "playing_now" resubmissions on play/resume, to
// prevent play-pause spam from flooding ListenBrainz with update requests.
constexpr qint64 kPlayingNowResubmitMinSecs = 30;
// Minimum seconds between eager "playing_now" updates for new track starts.
// Rapid skips are coalesced so only the latest selected track is submitted.
constexpr qint64 kTrackStartPlayingNowMinSecs = 10;

QString trackTitle(const Track &track)
{
    const QString title = track.persistedDisplayFields(Track::Destination::Private).title.trimmed();
    return title.isEmpty() ? track.filename : title;
}

QString artistName(const Track &track)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    return display.artistName.trimmed().isEmpty() ? display.albumArtistName.trimmed() : display.artistName.trimmed();
}

void addStringIfPresent(QJsonObject &object, const QString &key, const QString &value)
{
    if (!value.trimmed().isEmpty()) {
        object.insert(key, value.trimmed());
    }
}

void addArrayIfPresent(QJsonObject &object, const QString &key, const QString &value)
{
    if (!value.trimmed().isEmpty()) {
        object.insert(key, QJsonArray{value.trimmed()});
    }
}

qint64 currentWallSecs() noexcept
{
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace

ListenBrainzScrobbler::ListenBrainzScrobbler(muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::core::currentOrQtBridgedEventLoop())
    , m_retryTimer(*m_loop)
    , m_pendingAckRetryTimer(*m_loop)
    , m_trackStartPlayingNowTimer(*m_loop)
{
    m_retryTimer.setInterval(60000);
    m_pendingAckRetryTimer.setInterval(50);
    m_trackStartPlayingNowTimer.setSingleShot(true);
    m_retryTimer.onTimeout([this]() { uploadBacklog(); });
    m_pendingAckRetryTimer.onTimeout([this]() { retryPendingAckPersistence(); });
    m_trackStartPlayingNowTimer.onTimeout([this]() { submitPendingTrackStartPlayingNow(); });
}

ListenBrainzScrobbler::~ListenBrainzScrobbler()
{
    m_alive.invalidate();
    m_retryTimer.stop();
    m_pendingAckRetryTimer.stop();
    m_trackStartPlayingNowTimer.stop();
    m_http.shutdown();
    if (m_inFlightListen && m_inFlightListen->completed.has_value()
        && !m_inFlightListen->ackPersisted) {
        (void)persistPendingAck(m_inFlightListen->route, m_inFlightListen->queueEpoch,
                                *m_inFlightListen->completed);
    }
}

void ListenBrainzScrobbler::post(muzaiten::native::EventLoop::Task fn)
{
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), std::move(fn));
}

QString ListenBrainzScrobbler::RouteKey::digest() const
{
    muzaiten::native::Sha256Hasher hash;
    const auto feed = [&hash](std::string_view bytes) {
        const std::string lenStr = std::to_string(bytes.size());
        hash.update(lenStr);
        hash.update(":");
        hash.update(bytes);
        hash.update(";");
    };
    const auto feedQ = [&feed](const QString &value) {
        const QByteArray utf8 = value.toUtf8();
        feed(std::string_view(utf8.constData(), static_cast<size_t>(utf8.size())));
    };
    feed("muzaiten.scrobble.route.v1");
    feed("listenbrainz");
    feedQ(destinationId);
    feedQ(apiRoot);
    feedQ(token);
    feedQ(historyPath);
    feedQ(deliveryPath.file.path());
    feedQ(deliveryPath.generation);
    feed(deliveryPath.legacyBridge ? "1" : "0");
    return QString::fromStdString(hash.finalizeHex());
}

ListenBrainzScrobbler::RouteKey ListenBrainzScrobbler::currentRoute() const
{
    return {m_destinationId, m_apiRoot, m_token, m_historyPath, m_deliveryPath};
}

bool ListenBrainzScrobbler::matchesPausedRoute(const QString &destinationId, const QString &apiRoot,
                                               const QString &trimmedToken, const StoreFile &history,
                                               const ScrobbleDeliveryPath &delivery) const
{
    if (!m_inFlightListen) {
        return false;
    }
    const RouteKey &route = m_inFlightListen->route;
    return route.destinationId == destinationId
        && route.apiRoot == apiRoot
        && route.historyPath == history.path()
        && route.deliveryPath == delivery
        && (trimmedToken.isEmpty() || route.token == trimmedToken);
}

void ListenBrainzScrobbler::setSessionPermit(ScrobblePermit permit)
{
    if (m_sessionPermit == permit) return;
    m_sessionPermit = std::move(permit);
    m_pendingAckRetryTimer.stop();
    m_inFlightListen.reset();
    m_listenSubmissionInFlight = false;
    m_announcedPlayingNowPath.clear();
}

void ListenBrainzScrobbler::retireInFlight()
{
    m_pendingAckRetryTimer.stop();
    m_inFlightListen.reset();
    m_listenSubmissionInFlight = false;
    (void)clearDurablePendingAck();
}

PendingAckWriteResult ListenBrainzScrobbler::persistPendingAck(const RouteKey &route,
                                                               const ScrobbleQueueEpoch &queueEpoch,
                                                               const CompletedListenOutcome &outcome)
{
    const bool ok = outcome.transportOk
        && outcome.status >= 200 && outcome.status < 300;
    if (!ok || !route.isValid()) {
        return PendingAckWriteResult::Saved;
    }
    ScrobblePendingAck ack;
    ack.routeDigest = route.digest();
    ack.queueEpoch = queueEpoch;
    ack.acceptedIds = outcome.submittedIds;
    ack.settledAcceptedCount = outcome.settledCount;
    if (ack.isEmpty()) {
        return PendingAckWriteResult::Saved;
    }
    return m_history.savePendingAck(route.destinationId, ack);
}

void ListenBrainzScrobbler::retainUnpersistedAck(const std::shared_ptr<InFlightListen> &inFlight)
{
    if (!inFlight || !inFlight->completed.has_value()) {
        return;
    }
    const PendingAckWriteResult saved =
        persistPendingAck(inFlight->route, inFlight->queueEpoch, *inFlight->completed);
    if (saved == PendingAckWriteResult::Saved) {
        inFlight->ackPersisted = true;
        m_pendingAckRetryTimer.stop();
        return;
    }
    if (saved == PendingAckWriteResult::StaleEpoch) {
        m_pendingAckRetryTimer.stop();
        if (m_inFlightListen == inFlight) {
            m_inFlightListen.reset();
        }
        return;
    }
    inFlight->ackPersisted = false;
    if (!m_pendingAckRetryTimer.isActive()) {
        m_pendingAckRetryTimer.start();
    }
    submissionFailed(m_destinationId, QStringLiteral("Could not save scrobble delivery"));
}

void ListenBrainzScrobbler::retryPendingAckPersistence()
{
    if (!m_inFlightListen || !m_inFlightListen->completed.has_value()
        || m_inFlightListen->ackPersisted) {
        m_pendingAckRetryTimer.stop();
        return;
    }
    if (canUpload() && scrobbleCurrent(m_inFlightListen->permit)
        && currentRoute() == m_inFlightListen->route) {
        m_pendingAckRetryTimer.stop();
        settleCompletedListen();
        return;
    }
    const PendingAckWriteResult saved =
        persistPendingAck(m_inFlightListen->route, m_inFlightListen->queueEpoch,
                          *m_inFlightListen->completed);
    if (saved == PendingAckWriteResult::Saved) {
        m_inFlightListen->ackPersisted = true;
        m_pendingAckRetryTimer.stop();
    } else if (saved == PendingAckWriteResult::StaleEpoch) {
        m_pendingAckRetryTimer.stop();
        m_inFlightListen.reset();
    }
}

bool ListenBrainzScrobbler::clearDurablePendingAck()
{
    if (!m_destinationId.isEmpty()) {
        return m_history.clearPendingAck(m_destinationId);
    }
    return true;
}

bool ListenBrainzScrobbler::settlePersistedAck()
{
    if (!canUpload()) {
        return false;
    }
    const auto loaded = m_history.loadPendingAck(m_destinationId);
    if (!loaded) {
        submissionFailed(m_destinationId, QStringLiteral("Could not save scrobble delivery"));
        return false;
    }
    if (!*loaded) {
        return true;
    }
    const auto currentEpoch = m_history.queueEpoch(m_destinationId);
    if (!currentEpoch) {
        submissionFailed(m_destinationId, QStringLiteral("Could not save scrobble delivery"));
        return false;
    }
    ScrobblePendingAck ack = **loaded;
    if (ack.isEmpty() || ack.routeDigest != currentRoute().digest() || ack.queueEpoch != *currentEpoch) {
        if (!m_history.clearPendingAck(m_destinationId)) {
            submissionFailed(m_destinationId, QStringLiteral("Could not save scrobble delivery"));
            return false;
        }
        return true;
    }
    if (!canUpload()) {
        return false;
    }
    if (!ack.acceptedIds.isEmpty()) {
        int settledNow = 0;
        QStringList remainingIds = ack.acceptedIds;
        if (!m_history.ensureOpen()) {
            submissionFailed(m_destinationId, QStringLiteral("Could not save scrobble delivery"));
            return false;
        }
        const DeliverySettlement settled = m_history.settleDelivered(
            m_destinationId, ack.acceptedIds, &settledNow, &remainingIds, ack.queueEpoch);
        if (settled == DeliverySettlement::StaleEpoch) {
            if (!m_history.clearPendingAck(m_destinationId)) {
                submissionFailed(m_destinationId, QStringLiteral("Could not save scrobble delivery"));
                return false;
            }
            return canUpload();
        }
        if (settled == DeliverySettlement::Failed) {
            ack.settledAcceptedCount += settledNow;
            ack.acceptedIds = std::move(remainingIds);
            const PendingAckWriteResult saved = m_history.savePendingAck(m_destinationId, ack);
            if (saved == PendingAckWriteResult::StaleEpoch) {
                if (!m_history.clearPendingAck(m_destinationId)) {
                    submissionFailed(m_destinationId, QStringLiteral("Could not save scrobble delivery"));
                    return false;
                }
                return canUpload();
            }
            if (saved == PendingAckWriteResult::Failed && !m_inFlightListen) {
                auto retained = std::make_shared<InFlightListen>();
                retained->permit = m_sessionPermit;
                retained->route = currentRoute();
                retained->queueEpoch = ack.queueEpoch;
                CompletedListenOutcome partial;
                partial.status = 200;
                partial.transportOk = true;
                partial.submittedIds = ack.acceptedIds;
                partial.settledCount = ack.settledAcceptedCount;
                retained->completed = std::move(partial);
                retained->ackPersisted = false;
                m_inFlightListen = std::move(retained);
                if (!m_pendingAckRetryTimer.isActive()) {
                    m_pendingAckRetryTimer.start();
                }
            }
            submissionFailed(m_destinationId, QStringLiteral("Could not save scrobble delivery"));
            return false;
        }
        ack.settledAcceptedCount += settledNow;
        ack.acceptedIds.clear();
    }
    const int totalSettled = ack.settledAcceptedCount;
    if (!m_history.clearPendingAck(m_destinationId)) {
        submissionFailed(m_destinationId, QStringLiteral("Could not save scrobble delivery"));
        return false;
    }
    if (totalSettled > 0) {
        backlogProcessed(m_destinationId, totalSettled, 0,
                              m_history.pendingCount(m_destinationId));
    }
    return canUpload();
}

void ListenBrainzScrobbler::applyConfiguration(ScrobblePermit permit, const QString &destinationId,
                                               const QString &displayName, const QString &apiRoot,
                                               bool enabled, bool uploadAllowed, const QString &token,
                                               const StoreFile &history, const ScrobbleDeliveryPath &delivery,
                                               bool updatePermit, bool preserveSameRouteInFlight,
                                               bool credentialPending)
{
    const QString trimmedToken = token.trimmed();
    const RouteKey newRoute{destinationId, apiRoot, trimmedToken, history.path(), delivery};
    const ScrobblePermit effectivePermit = updatePermit ? permit : m_sessionPermit;
    const bool activeConfig = enabled && uploadAllowed && !credentialPending
        && scrobbleCurrent(effectivePermit) && newRoute.isValid();
    // Keep an already-dispatched listen submission (or its retained outcome)
    // across temporary pauses: per-destination disable, offline mode, or a
    // pending credential lookup on the same route. Confirmed disconnects,
    // confirmed missing credentials, and route replacements retire it.
    const bool holdInFlight = (!enabled || !uploadAllowed || credentialPending) && scrobbleCurrent(effectivePermit);
    const bool confirmedMissingCredentials = scrobbleCurrent(effectivePermit) && enabled && uploadAllowed
        && !credentialPending && !newRoute.isValid();
    const bool retireExistingRoute = (m_hasHadActiveRoute && !preserveSameRouteInFlight)
        || confirmedMissingCredentials;

    if (m_inFlightListen) {
        if (m_inFlightListen->requestId == 0 && !m_inFlightListen->completed.has_value()) {
            m_pendingAckRetryTimer.stop();
            m_inFlightListen.reset();
        } else if (preserveSameRouteInFlight && activeConfig && m_inFlightListen->route == newRoute) {
            m_inFlightListen->permit = effectivePermit;
        } else if (preserveSameRouteInFlight && holdInFlight
                   && matchesPausedRoute(destinationId, apiRoot, trimmedToken, history, delivery)) {
            m_inFlightListen->permit = effectivePermit;
        } else {
            m_pendingAckRetryTimer.stop();
            m_inFlightListen.reset();
        }
    }

    if (updatePermit && m_sessionPermit != permit) {
        m_sessionPermit = std::move(permit);
        if (!m_inFlightListen) {
            m_announcedPlayingNowPath.clear();
        }
    }

    if (retireExistingRoute) {
        (void)clearDurablePendingAck();
    }

    m_destinationId = destinationId;
    m_displayName = displayName;
    m_apiRoot = apiRoot;
    m_enabled = enabled;
    m_uploadAllowed = uploadAllowed;
    m_token = trimmedToken;
    m_historyPath = history.path();
    m_deliveryPath = delivery;
    m_consecutiveFailures = 0;
    m_history.select(history, delivery, destinationId);
    if (retireExistingRoute) {
        (void)clearDurablePendingAck();
    }
    if (activeConfig) {
        m_hasHadActiveRoute = true;
    }
    m_listenSubmissionInFlight = (m_inFlightListen && m_inFlightListen->requestId != 0);

    if (!canUpload()) {
        m_retryTimer.stop();
        // A destination that cannot upload announces nothing, so whatever it
        // announced before is no longer standing on the server: forget it and
        // let a later re-enable announce the current track again.
        m_announcedPlayingNowPath.clear();
        if (m_inFlightListen && m_inFlightListen->completed.has_value()
            && !m_inFlightListen->ackPersisted) {
            retryPendingAckPersistence();
        }
        return;
    }

    m_retryTimer.start();
    if (m_inFlightListen && m_inFlightListen->completed.has_value()) {
        settleCompletedListen();
        return;
    }
    uploadBacklog();
}

void ListenBrainzScrobbler::configureWithPermit(ScrobblePermit permit, const QString &destinationId,
                                                const QString &displayName, const QString &apiRoot,
                                                bool enabled, bool uploadAllowed, const QString &token,
                                                const StoreFile &history, const ScrobbleDeliveryPath &delivery,
                                                bool preserveSameRouteInFlight, bool credentialPending)
{
    applyConfiguration(std::move(permit), destinationId, displayName, apiRoot, enabled, uploadAllowed, token,
                       history, delivery, /*updatePermit=*/true, preserveSameRouteInFlight, credentialPending);
}

void ListenBrainzScrobbler::configure(const QString &destinationId, const QString &displayName,
                                      const QString &apiRoot, bool enabled, bool uploadAllowed,
                                      const QString &token, const StoreFile &history, const ScrobbleDeliveryPath &delivery)
{
    applyConfiguration(m_sessionPermit, destinationId, displayName, apiRoot, enabled, uploadAllowed, token,
                       history, delivery, /*updatePermit=*/false, /*preserveSameRouteInFlight=*/true,
                       /*credentialPending=*/false);
}

void ListenBrainzScrobbler::trackStarted(const Track &track)
{
    m_currentTrack = track;
    m_hasCurrentTrack = true;
    m_playing = true;
    submitPlayingNowForTrackStart(track);
}

void ListenBrainzScrobbler::resumeTrack(const Track &track, qint64 elapsedMs, bool playing)
{
    Q_UNUSED(elapsedMs);
    adoptCurrentTrack(track, playing);
}

void ListenBrainzScrobbler::adoptCurrentTrack(const Track &track, bool playing)
{
    m_currentTrack = track;
    m_hasCurrentTrack = true;
    m_playing = playing;
    if (!playing || !canUpload() || track.path == m_announcedPlayingNowPath) {
        return;
    }

    submitPlayingNowForTrackStart(track);
}

void ListenBrainzScrobbler::playbackStateChanged(bool playing)
{
    if (!m_hasCurrentTrack || m_playing == playing) {
        return;
    }

    m_playing = playing;
    if (m_playing) {
        resendNowPlaying();
    }
}

void ListenBrainzScrobbler::resendNowPlaying()
{
    if (!m_hasCurrentTrack || !m_playing) {
        return;
    }
    // Rate-limit to avoid flooding ListenBrainz when the user rapidly toggles
    // play/pause or the offline switch.
    const qint64 now = currentWallSecs();
    if (now - m_lastPlayingNowSecs >= kPlayingNowResubmitMinSecs) {
        submitPlayingNow(m_currentTrack);
    }
}

void ListenBrainzScrobbler::uploadBacklog()
{
    if (!canUpload() || m_listenSubmissionInFlight
        || (m_inFlightListen && m_inFlightListen->requestId != 0)) {
        return;
    }
    if (m_inFlightListen && m_inFlightListen->completed.has_value()) {
        if (currentRoute() == m_inFlightListen->route && scrobbleCurrent(m_inFlightListen->permit)) {
            settleCompletedListen();
        }
        return;
    }
    if (!m_history.ensureOpen() || !canUpload()) {
        return;
    }
    if (!settlePersistedAck()) {
        return;
    }

    QJsonArray listens;
    QStringList submittedIds;
    ScrobbleQueueEpoch submittedEpoch;
    int staleRetries = 0;
    while (listens.isEmpty()) {
        if (!canUpload()) {
            return;
        }
        const auto batchRead = m_history.readUnsentBatch(m_destinationId, maxListensPerImport);
        if (!batchRead || batchRead->rows.isEmpty() || !canUpload()) {
            return;
        }
        submittedEpoch = batchRead->epoch;
        const QList<ScrobbleDeliveryStore::Listen> &rows = batchRead->rows;
        // Rows the service can never accept (no artist/title) are marked sent
        // up front; left unsent at the head of the queue they would block
        // every valid listen behind them forever.
        QStringList skippedIds;
        for (const ScrobbleDeliveryStore::Listen &row : rows) {
            if (!hasMinimumMetadata(row.track, /*warn=*/false)) {
                skippedIds.push_back(row.id);
                continue;
            }
            listens.append(listenObject(row.track, row.listenedAtSecs));
            submittedIds.push_back(row.id);
        }
        if (!skippedIds.isEmpty()) {
            int skippedSettled = 0;
            const auto skippedOutcome = m_history.settleDelivered(
                m_destinationId, skippedIds, &skippedSettled, nullptr, submittedEpoch);
            if (skippedSettled > 0) {
                backlogProcessed(m_destinationId, 0, skippedSettled, m_history.pendingCount(m_destinationId));
            }
            if (skippedOutcome == DeliverySettlement::StaleEpoch) {
                listens = {};
                submittedIds.clear();
                if (++staleRetries >= 6) return;
                continue;
            }
            if (skippedOutcome == DeliverySettlement::Failed) {
                return;
            }
        }
        if (!canUpload()) {
            return;
        }
        if (!listens.isEmpty()) {
            const auto latestEpoch = m_history.queueEpoch(m_destinationId);
            if (!latestEpoch) {
                return;
            }
            if (*latestEpoch != submittedEpoch) {
                listens = {};
                submittedIds.clear();
                if (++staleRetries >= 6) return;
                continue;
            }
        }
        if (skippedIds.isEmpty() && listens.isEmpty()) {
            return;
        }
    }
    if (!canUpload()) {
        return;
    }

    QJsonObject body;
    body.insert(QStringLiteral("listen_type"), QStringLiteral("import"));
    body.insert(QStringLiteral("payload"), listens);
    submitPayload(body, SubmissionKind::Listen, submittedIds, submittedEpoch);
}

void ListenBrainzScrobbler::validateToken(const QString &destinationId, quint64 requestId, const QString &apiRoot,
                                          const QString &token, ScrobblePermit permit)
{
    if (!scrobbleCurrent(permit)) return;
    muzaiten::native::HttpRequest request;
    request.method = "GET";
    request.url = ListenBrainzUrl::validateTokenUrl(apiRoot).toStdString();
    request.timeout = std::chrono::milliseconds(30000);
    request.redirectPolicy = muzaiten::native::RedirectPolicy::SameOrigin;
    request.headers.push_back({"Accept", "application/json"});
    request.headers.push_back({"Authorization", "Token " + token.trimmed().toStdString()});
    request.beforeStart = [permit]() { return scrobbleCurrent(permit); };

    muzaiten::native::HttpClient::RequestId httpReqId = 0;
    scrobbleDispatchIfCurrent(permit, [&] {
        httpReqId = m_http.send(
            std::move(request),
            [this, loop = m_loop, alive = m_alive.token(), destinationId, requestId, permit, token](
                muzaiten::native::HttpResponse resp) {
                muzaiten::native::postGuarded(
                    *loop, alive,
                    [this, resp = std::move(resp), destinationId, requestId, permit, token]() {
                        if (!scrobbleCurrent(permit)) return;
                        const int status = resp.statusCode;
                        const QByteArray rawBody = resp.body.empty()
                            ? QByteArray()
                            : QByteArray(reinterpret_cast<const char *>(resp.body.data()),
                                         static_cast<qsizetype>(resp.body.size()));
                        const QJsonObject body = QJsonDocument::fromJson(rawBody).object();
                        const QString errCode = resp.timedOut
                            ? QStringLiteral("timeout")
                            : QString::number(resp.curlErrorCode);
                        auto result = testResult(status, errCode, body);
                        if (result.userName.contains(token)) result.userName.clear();
                        tokenValidated(destinationId, requestId, result);
                    });
            });
    });
    if (httpReqId == 0) return;
}

ScrobbleTestResult ListenBrainzScrobbler::testResult(int status, const QString &errorString, const QJsonObject &body)
{
    ScrobbleTestResult result;
    // No HTTP status means no answer: the connection failed, timed out, or was
    // closed before the service said anything. The token was never judged.
    if (status <= 0) {
        result.error = QStringLiteral("Could not reach the server: %1").arg(errorString);
        return result;
    }
    if (status == 200 && body.value(QStringLiteral("valid")).toBool()) {
        result.outcome = ScrobbleTestResult::Outcome::Accepted;
        result.userName = body.value(QStringLiteral("user_name")).toString();
        return result;
    }
    if (status == 200 || status == 401 || status == 403) {
        result.outcome = ScrobbleTestResult::Outcome::Rejected;
        return result;
    }
    // The service answered, but not about the token: a 500 or a proxy's error
    // page says nothing about the credentials either.
    result.error = QStringLiteral("The server answered %1.").arg(status);
    return result;
}

void ListenBrainzScrobbler::submitPlayingNow(const Track &track)
{
    if (!canUpload() || !hasMinimumMetadata(track)) {
        return;
    }

    QJsonArray payload;
    QJsonObject nowPlaying;
    nowPlaying.insert(QStringLiteral("track_metadata"), metadataObject(track));
    payload.append(nowPlaying);

    QJsonObject body;
    body.insert(QStringLiteral("listen_type"), QStringLiteral("playing_now"));
    body.insert(QStringLiteral("payload"), payload);
    if (submitPayload(body, SubmissionKind::PlayingNow)) {
        m_lastPlayingNowSecs = currentWallSecs();
        m_announcedPlayingNowPath = track.path;
    }
}

void ListenBrainzScrobbler::submitPlayingNowForTrackStart(const Track &track)
{
    const qint64 now = currentWallSecs();
    if (m_lastPlayingNowSecs == 0 || now - m_lastPlayingNowSecs >= kTrackStartPlayingNowMinSecs) {
        m_hasPendingTrackStartPlayingNow = false;
        m_trackStartPlayingNowTimer.stop();
        submitPlayingNow(track);
        return;
    }

    m_pendingTrackStartPlayingNow = track;
    m_hasPendingTrackStartPlayingNow = true;
    const qint64 delayMs = std::max<qint64>(1, (kTrackStartPlayingNowMinSecs - (now - m_lastPlayingNowSecs)) * 1000);
    m_trackStartPlayingNowTimer.start(static_cast<int>(delayMs));
}

void ListenBrainzScrobbler::submitPendingTrackStartPlayingNow()
{
    if (!m_hasPendingTrackStartPlayingNow) {
        return;
    }

    const Track track = m_pendingTrackStartPlayingNow;
    m_hasPendingTrackStartPlayingNow = false;
    if (!m_playing || !m_hasCurrentTrack || track.path != m_currentTrack.path) {
        return;
    }

    submitPlayingNow(track);
}

bool ListenBrainzScrobbler::submitPayload(const QJsonObject &payload, SubmissionKind kind, const QStringList &submittedIds,
                                          ScrobbleQueueEpoch submittedEpoch)
{
    const QByteArray body = QJsonDocument(payload).toJson(QJsonDocument::Compact);

    muzaiten::native::HttpRequest request;
    request.method = "POST";
    request.url = ListenBrainzUrl::submitListensUrl(m_apiRoot).toStdString();
    request.timeout = std::chrono::milliseconds(30000);
    request.redirectPolicy = muzaiten::native::RedirectPolicy::SameOrigin;
    request.headers.push_back({"Content-Type", "application/json"});
    request.headers.push_back({"Accept", "application/json"});
    request.headers.push_back({"Authorization", "Token " + m_token.toStdString()});
    if (!body.isEmpty()) {
        const auto *bytes = reinterpret_cast<const uint8_t *>(body.constData());
        request.body.assign(bytes, bytes + body.size());
    }

    // Linearize permit revocation against HTTP dispatch so no POST can begin
    // after the issuing thread revokes the upload permit.
    const ScrobblePermit permit = m_sessionPermit;
    request.beforeStart = [permit]() { return scrobbleCurrent(permit); };

    std::shared_ptr<InFlightListen> inFlight;
    muzaiten::native::HttpClient::RequestId httpReqId = 0;
    bool dispatched = false;
    scrobbleDispatchIfCurrent(permit, [&] {
        if (!canUpload()) {
            return;
        }
        if (kind == SubmissionKind::Listen) {
            m_listenSubmissionInFlight = true;
            inFlight = std::make_shared<InFlightListen>();
            inFlight->permit = permit;
            inFlight->route = currentRoute();
            inFlight->queueEpoch = submittedEpoch;
            inFlight->submittedIds = submittedIds;
            m_inFlightListen = inFlight;
        }
        httpReqId = m_http.send(
            std::move(request),
            [this, loop = m_loop, alive = m_alive.token(), kind, submittedIds, permit, inFlight](
                muzaiten::native::HttpResponse resp) {
                muzaiten::native::postGuarded(
                    *loop, alive,
                    [this, resp = std::move(resp), kind, submittedIds, permit, inFlight]() {
                        if (kind == SubmissionKind::Listen) {
                            if (!inFlight || m_inFlightListen != inFlight || inFlight->requestId == 0) {
                                return;
                            }
                            inFlight->requestId = 0;
                            CompletedListenOutcome outcome;
                            outcome.submittedIds = inFlight->submittedIds;
                            outcome.status = resp.statusCode;
                            outcome.transportOk = resp.transportOk();
                            outcome.transportErrorCode = resp.curlErrorCode;
                            if (const auto resetHeader = resp.header("X-RateLimit-Reset-In")) {
                                bool parsedResetIn = false;
                                const qint64 resetInSecs = QString::fromLatin1(
                                    resetHeader->data(), static_cast<qsizetype>(resetHeader->size()))
                                    .trimmed().toLongLong(&parsedResetIn);
                                if (parsedResetIn && resetInSecs > 0) {
                                    outcome.hasRateLimitResetIn = true;
                                    outcome.rateLimitResetInSecs = resetInSecs;
                                }
                            }
                            m_listenSubmissionInFlight = false;
                            inFlight->completed = std::move(outcome);
                            if (canUpload() && scrobbleCurrent(inFlight->permit) && currentRoute() == inFlight->route) {
                                settleCompletedListen();
                            } else {
                                retainUnpersistedAck(inFlight);
                            }
                            return;
                        }
                        if (!scrobbleCurrent(permit) || !canUpload()) return;
                        handleSubmissionFinished(resp, kind, submittedIds);
                    });
            });
        if (httpReqId == 0) {
            if (inFlight) {
                m_listenSubmissionInFlight = false;
                if (m_inFlightListen == inFlight) {
                    m_inFlightListen.reset();
                }
            }
            return;
        }
        if (inFlight) {
            inFlight->requestId = httpReqId;
        }
        dispatched = true;
    });
    return dispatched;
}

QJsonObject ListenBrainzScrobbler::listenObject(const Track &track, qint64 listenedAt) const
{
    QJsonObject listen;
    listen.insert(QStringLiteral("listened_at"), listenedAt);
    listen.insert(QStringLiteral("track_metadata"), metadataObject(track));
    return listen;
}

QJsonObject ListenBrainzScrobbler::metadataObject(const Track &track) const
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    QJsonObject metadata;
    metadata.insert(QStringLiteral("artist_name"), artistName(track));
    metadata.insert(QStringLiteral("track_name"), trackTitle(track));
    addStringIfPresent(metadata, QStringLiteral("release_name"), display.albumTitle);
    metadata.insert(QStringLiteral("additional_info"), additionalInfoObject(track));
    return metadata;
}

QJsonObject ListenBrainzScrobbler::additionalInfoObject(const Track &track) const
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    QJsonObject additionalInfo;
    if (!display.artistName.trimmed().isEmpty()) {
        additionalInfo.insert(QStringLiteral("artist_names"), QJsonArray{display.artistName.trimmed()});
    }
    addArrayIfPresent(additionalInfo, QStringLiteral("artist_mbids"), track.musicBrainz.artistId);
    addStringIfPresent(additionalInfo, QStringLiteral("release_mbid"), track.musicBrainz.releaseId);
    addStringIfPresent(additionalInfo, QStringLiteral("recording_mbid"), track.musicBrainz.recordingId);
    addStringIfPresent(additionalInfo, QStringLiteral("track_mbid"), track.musicBrainz.trackId);
    addArrayIfPresent(additionalInfo, QStringLiteral("work_mbids"), track.musicBrainz.workId);
    if (track.trackNumber > 0) {
        additionalInfo.insert(QStringLiteral("tracknumber"), QString::number(track.trackNumber));
    }
    if (display.durationMs > 0) {
        additionalInfo.insert(QStringLiteral("duration_ms"), display.durationMs);
    }
    additionalInfo.insert(QStringLiteral("media_player"), QStringLiteral("muzaiten"));
    additionalInfo.insert(QStringLiteral("submission_client"), QStringLiteral("muzaiten"));
    additionalInfo.insert(QStringLiteral("submission_client_version"), QString::number(kPayloadSchemaVersion));
    return additionalInfo;
}

bool ListenBrainzScrobbler::hasMinimumMetadata(const Track &track, bool warn) const
{
    const bool ok = !trackTitle(track).isEmpty() && !artistName(track).isEmpty();
    if (!ok && warn) {
        muzaiten::native::logWarn("muzaiten.listenbrainz",
            m_displayName.toStdString() + " cannot submit track without title and artist " + track.path.toStdString());
    }
    return ok;
}

bool ListenBrainzScrobbler::canUpload() const
{
    // Without a resolved API root there is nowhere to send, so an unconfigured
    // destination is inert rather than falling back to some default server.
    return scrobbleCurrent(m_sessionPermit) && m_enabled && m_uploadAllowed && !m_token.isEmpty() && !m_apiRoot.isEmpty();
}

void ListenBrainzScrobbler::settleCompletedListen()
{
    auto inFlight = m_inFlightListen;
    if (!inFlight || !inFlight->completed.has_value()) {
        return;
    }
    auto &outcome = *inFlight->completed;
    const int status = outcome.status;
    const QString errorString = outcome.transportOk
        ? QStringLiteral("0")
        : QString::number(outcome.transportErrorCode);
    const bool ok = outcome.transportOk && status >= 200 && status < 300;
    if (!ok) {
        const bool hasRateLimitResetIn = outcome.hasRateLimitResetIn;
        const qint64 rateLimitResetInSecs = outcome.rateLimitResetInSecs;
        if (m_inFlightListen == inFlight) {
            m_inFlightListen.reset();
        }
        const QString statusText = status > 0 ? QString::number(status) : QStringLiteral("network");
        const QString message = QStringLiteral("%1 submission failed (%2): %3").arg(m_displayName, statusText, errorString);
        muzaiten::native::logWarn("muzaiten.listenbrainz", message.toStdString());
        if (status == 401 || status == 403) {
            disableScrobbling(QStringLiteral("%1 rejected its token. Scrobbling to it has been disabled.").arg(m_displayName));
            return;
        }
        if (status == 429) {
            m_retryTimer.start(hasRateLimitResetIn
                ? static_cast<int>((std::min<qint64>(rateLimitResetInSecs, 86400) + 1) * 1000) : 60000);
            return;
        }
        submissionFailed(m_destinationId, message);
        if (status >= 400 && status < 500) {
            ++m_consecutiveFailures;
            if (m_consecutiveFailures >= maxConsecutiveSubmissionFailures) {
                disableScrobbling(QStringLiteral("%1 submissions failed %2 times. Scrobbling to it has been disabled.")
                                      .arg(m_displayName)
                                      .arg(maxConsecutiveSubmissionFailures));
            }
        }
        return;
    }

    m_consecutiveFailures = 0;
    if (m_enabled && m_retryTimer.interval() != 60000) {
        m_retryTimer.start(60000);
    }
    if (!outcome.submittedIds.isEmpty() || outcome.settledCount > 0) {
        if (!outcome.submittedIds.isEmpty()) {
            int settledNow = 0;
            QStringList remainingIds = outcome.submittedIds;
            const DeliverySettlement settled = m_history.ensureOpen()
                ? m_history.settleDelivered(m_destinationId, outcome.submittedIds, &settledNow,
                                            &remainingIds, inFlight->queueEpoch)
                : DeliverySettlement::Failed;
            if (settled == DeliverySettlement::StaleEpoch) {
                m_pendingAckRetryTimer.stop();
                if (m_inFlightListen == inFlight) {
                    m_inFlightListen.reset();
                }
                uploadBacklog();
                return;
            }
            if (settled == DeliverySettlement::Failed) {
                outcome.settledCount += settledNow;
                outcome.submittedIds = std::move(remainingIds);
                const PendingAckWriteResult saved =
                    persistPendingAck(inFlight->route, inFlight->queueEpoch, outcome);
                if (saved == PendingAckWriteResult::StaleEpoch) {
                    m_pendingAckRetryTimer.stop();
                    if (m_inFlightListen == inFlight) {
                        m_inFlightListen.reset();
                    }
                    uploadBacklog();
                    return;
                }
                inFlight->ackPersisted = (saved == PendingAckWriteResult::Saved);
                if (!inFlight->ackPersisted && !m_pendingAckRetryTimer.isActive()) {
                    m_pendingAckRetryTimer.start();
                }
                submissionFailed(m_destinationId, QStringLiteral("Could not save scrobble delivery"));
                return;
            }
            outcome.settledCount += settledNow;
            outcome.submittedIds.clear();
        }
        const int totalSettled = outcome.settledCount;
        m_pendingAckRetryTimer.stop();
        if (!clearDurablePendingAck()) {
            submissionFailed(m_destinationId, QStringLiteral("Could not save scrobble delivery"));
            return;
        }
        if (m_inFlightListen == inFlight) {
            m_inFlightListen.reset();
        }
        if (totalSettled > 0) {
            backlogProcessed(m_destinationId, totalSettled, 0,
                                  m_history.pendingCount(m_destinationId));
        }
        // Keep draining until the backlog is empty.
        uploadBacklog();
        return;
    }
    m_pendingAckRetryTimer.stop();
    if (!clearDurablePendingAck()) {
        submissionFailed(m_destinationId, QStringLiteral("Could not save scrobble delivery"));
        return;
    }
    if (m_inFlightListen == inFlight) {
        m_inFlightListen.reset();
    }
}

void ListenBrainzScrobbler::handleSubmissionFinished(const muzaiten::native::HttpResponse &response,
                                                     SubmissionKind kind, QStringList submittedIds)
{
    const int status = response.statusCode;
    const QString errorString = response.timedOut
        ? QStringLiteral("timeout")
        : QString::number(response.curlErrorCode);
    if (kind == SubmissionKind::Listen) {
        m_listenSubmissionInFlight = false;
    }
    const bool ok = response.transportOk() && status >= 200 && status < 300;
    if (!ok) {
        const QString statusText = status > 0 ? QString::number(status) : QStringLiteral("network");
        const QString message = QStringLiteral("%1 submission failed (%2): %3").arg(m_displayName, statusText, errorString);
        muzaiten::native::logWarn("muzaiten.listenbrainz", message.toStdString());
        if (status == 401 || status == 403) {
            disableScrobbling(QStringLiteral("%1 rejected its token. Scrobbling to it has been disabled.").arg(m_displayName));
            return;
        }
        if (status == 429) {
            // Rate limited: back off for the window the server reports
            // (X-RateLimit-Reset-In, seconds) and don't count it as a failure.
            bool parsedResetIn = false;
            qint64 resetInSecs = 0;
            if (const auto resetHeader = response.header("X-RateLimit-Reset-In")) {
                resetInSecs = QString::fromLatin1(
                    resetHeader->data(), static_cast<qsizetype>(resetHeader->size()))
                    .trimmed().toLongLong(&parsedResetIn);
            }
            m_retryTimer.start(parsedResetIn && resetInSecs > 0
                ? static_cast<int>((std::min<qint64>(resetInSecs, 86400) + 1) * 1000) : 60000);
            return;
        }
        submissionFailed(m_destinationId, message);
        // Only real listen submissions count toward permanent disablement.
        // 'playing now' updates are best-effort (a transient 429/500 on a
        // throttled ping must never disable scrobbling): this mirrors
        // LastFmScrobbler, where only scrobble failures touch the counter.
        //
        // A submission that never reached the service does not count either.
        // Turning a destination off leaves later listens unowed to it, so an
        // outage of a few minutes would cost the user history that the backlog
        // would otherwise have delivered once the server came back.
        if (kind == SubmissionKind::Listen && status >= 400 && status < 500) {
            ++m_consecutiveFailures;
            if (m_consecutiveFailures >= maxConsecutiveSubmissionFailures) {
                disableScrobbling(QStringLiteral("%1 submissions failed %2 times. Scrobbling to it has been disabled.")
                                      .arg(m_displayName)
                                      .arg(maxConsecutiveSubmissionFailures));
            }
        }
        return;
    }

    m_consecutiveFailures = 0;
    if (m_enabled && m_retryTimer.interval() != 60000) {
        m_retryTimer.start(60000);
    }
    if (kind == SubmissionKind::Listen && !submittedIds.isEmpty() && m_history.isOpen()) {
        int settledCount = 0;
        if (m_history.settleDelivered(m_destinationId, submittedIds, &settledCount) == DeliverySettlement::Failed) {
            submissionFailed(m_destinationId, QStringLiteral("Could not save scrobble delivery"));
            return;
        }
        if (settledCount > 0) {
            backlogProcessed(m_destinationId, settledCount, 0, m_history.pendingCount(m_destinationId));
        }
        // Keep draining until the backlog is empty.
        uploadBacklog();
    }
}

void ListenBrainzScrobbler::disableScrobbling(const QString &message)
{
    m_enabled = false;
    m_retryTimer.stop();
    disabledAfterFailures(m_destinationId, message);
}
