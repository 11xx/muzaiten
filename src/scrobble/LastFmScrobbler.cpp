#include "scrobble/LastFmScrobbler.h"

#include "native/EventLoop.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Log.h"

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>

namespace {

constexpr int maxScrobblesPerBatch = 50;
constexpr int authPollIntervalMs = 3000;
constexpr int maxAuthPollAttempts = 60;
// Minimum seconds between "now playing" resubmissions on play/resume, to
// prevent play-pause spam from flooding Last.fm with update requests.
constexpr qint64 kNowPlayingResubmitMinSecs = 30;
// Minimum seconds between eager "now playing" updates for new track starts.
// Rapid skips are coalesced so only the latest selected track is submitted.
constexpr qint64 kTrackStartNowPlayingMinSecs = 10;
constexpr int errorTokenNotAuthorized = 14;
constexpr int errorTokenExpired = 15;
constexpr auto authRootUrl = "https://www.last.fm/api/auth/";

void addCommonTrackParams(LastFmApi::Params &params, const LastFmApi::Scrobble &scrobble)
{
    LastFmApi::addParam(params, QStringLiteral("artist"), scrobble.artist);
    LastFmApi::addParam(params, QStringLiteral("track"), scrobble.track);
    LastFmApi::addParamIfPresent(params, QStringLiteral("album"), scrobble.album);
    if (!scrobble.albumArtist.trimmed().isEmpty()) {
        LastFmApi::addParam(params, QStringLiteral("albumArtist"), scrobble.albumArtist.trimmed());
    }
    if (scrobble.trackNumber > 0) {
        LastFmApi::addParam(params, QStringLiteral("trackNumber"), QString::number(scrobble.trackNumber));
    }
    LastFmApi::addParamIfPresent(params, QStringLiteral("mbid"), scrobble.mbid);
    if (scrobble.durationSecs > 0) {
        LastFmApi::addParam(params, QStringLiteral("duration"), QString::number(scrobble.durationSecs));
    }
}

QString responseErrorText(const LastFmApi::Response &response, const QString &transportMessage)
{
    if (response.parsed && !response.ok) {
        return QStringLiteral("Last.fm error %1").arg(response.errorCode);
    }
    return transportMessage.isEmpty() ? QStringLiteral("Last.fm request failed") : transportMessage;
}

// Partitions submitted IDs into service-accepted and service-ignored groups so
// partial local settlement retries preserve exact accepted vs. skipped counts.
void classifyScrobbleDispositions(const QStringList &submittedIds, const LastFmApi::Response &response,
                                  QStringList &acceptedIds, QStringList &skippedIds)
{
    acceptedIds.clear();
    skippedIds.clear();
    const qsizetype count = submittedIds.size();
    if (count == 0) {
        return;
    }
    if (response.ignoredCodes.size() == count) {
        for (qsizetype i = 0; i < count; ++i) {
            if (response.ignoredCodes.at(i) != 0) {
                skippedIds.push_back(submittedIds.at(i));
            } else {
                acceptedIds.push_back(submittedIds.at(i));
            }
        }
        return;
    }
    if (response.ignored == 0) {
        acceptedIds = submittedIds;
        return;
    }
    if (response.accepted == 0 && response.ignored > 0) {
        skippedIds = submittedIds;
        return;
    }
    if (response.ignored > 0) {
        const qsizetype targetSkipped = std::clamp<qsizetype>(response.ignored, 0, count);
        qsizetype skippedSoFar = 0;
        QStringList unassigned;
        const qsizetype known = std::min<qsizetype>(response.ignoredCodes.size(), count);
        for (qsizetype i = 0; i < known; ++i) {
            if (response.ignoredCodes.at(i) != 0) {
                skippedIds.push_back(submittedIds.at(i));
                ++skippedSoFar;
            } else {
                acceptedIds.push_back(submittedIds.at(i));
            }
        }
        for (qsizetype i = known; i < count; ++i) {
            unassigned.push_back(submittedIds.at(i));
        }
        const qsizetype remainingToSkip = std::max<qsizetype>(0, targetSkipped - skippedSoFar);
        const qsizetype takeAccepted = std::max<qsizetype>(0, unassigned.size() - remainingToSkip);
        for (qsizetype i = 0; i < unassigned.size(); ++i) {
            if (i < takeAccepted) {
                acceptedIds.push_back(unassigned.at(i));
            } else {
                skippedIds.push_back(unassigned.at(i));
            }
        }
        return;
    }
    for (qsizetype i = 0; i < count; ++i) {
        if (i < response.ignoredCodes.size() && response.ignoredCodes.at(i) != 0) {
            skippedIds.push_back(submittedIds.at(i));
        } else {
            acceptedIds.push_back(submittedIds.at(i));
        }
    }
}

qint64 currentWallSecs() noexcept
{
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

} // namespace

LastFmScrobbler::LastFmScrobbler(muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent())
    , m_retryTimer(*m_loop)
    , m_pendingAckRetryTimer(*m_loop)
    , m_authPollTimer(*m_loop)
    , m_trackStartNowPlayingTimer(*m_loop)
{
    m_retryTimer.setInterval(60000);
    m_pendingAckRetryTimer.setInterval(50);
    m_authPollTimer.setInterval(authPollIntervalMs);
    m_trackStartNowPlayingTimer.setSingleShot(true);
    m_retryTimer.onTimeout([this]() { uploadBacklog(); });
    m_pendingAckRetryTimer.onTimeout([this]() { retryPendingAckPersistence(); });
    m_authPollTimer.onTimeout([this]() { pollAuthSession(); });
    m_trackStartNowPlayingTimer.onTimeout([this]() { submitPendingTrackStartNowPlaying(); });
}

LastFmScrobbler::~LastFmScrobbler()
{
    m_alive.invalidate();
    m_retryTimer.stop();
    m_pendingAckRetryTimer.stop();
    m_authPollTimer.stop();
    m_trackStartNowPlayingTimer.stop();
    m_http.shutdown();
    if (m_inFlightScrobble && m_inFlightScrobble->completed.has_value()
        && !m_inFlightScrobble->ackPersisted) {
        (void)persistPendingAck(m_inFlightScrobble->route, m_inFlightScrobble->queueEpoch,
                                *m_inFlightScrobble->completed);
    }
}

void LastFmScrobbler::post(muzaiten::native::EventLoop::Task fn)
{
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), std::move(fn));
}

QString LastFmScrobbler::RouteKey::digest() const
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
    feed("lastfm");
    feedQ(apiEndpoint);
    feedQ(apiKey);
    feedQ(sharedSecret);
    feedQ(sessionKey);
    feedQ(historyPath);
    feed(deliveryPath.file.path());
    feedQ(deliveryPath.generation);
    feed(deliveryPath.legacyBridge ? "1" : "0");
    return QString::fromStdString(hash.finalizeHex());
}

LastFmScrobbler::RouteKey LastFmScrobbler::currentRoute() const
{
    return {m_apiEndpoint, m_apiKey, m_sharedSecret, m_sessionKey, m_historyPath, m_deliveryPath};
}

bool LastFmScrobbler::matchesPausedRoute(const QString &trimmedKey, const QString &trimmedSecret,
                                         const QString &trimmedSession, const StoreFile &history,
                                         const ScrobbleDeliveryPath &delivery) const
{
    if (!m_inFlightScrobble) {
        return false;
    }
    const RouteKey &route = m_inFlightScrobble->route;
    return route.apiEndpoint == m_apiEndpoint
        && route.historyPath == history.path()
        && route.deliveryPath == delivery
        && (trimmedKey.isEmpty() || route.apiKey == trimmedKey)
        && (trimmedSecret.isEmpty() || route.sharedSecret == trimmedSecret)
        && (trimmedSession.isEmpty() || route.sessionKey == trimmedSession);
}

void LastFmScrobbler::setSessionPermit(ScrobblePermit permit)
{
    if (m_sessionPermit == permit) return;
    m_sessionPermit = std::move(permit);
    m_pendingAckRetryTimer.stop();
    m_inFlightScrobble.reset();
    m_scrobbleSubmissionInFlight = false;
    m_announcedNowPlayingPath.clear();
}

void LastFmScrobbler::retireInFlight()
{
    m_pendingAckRetryTimer.stop();
    m_inFlightScrobble.reset();
    m_scrobbleSubmissionInFlight = false;
    (void)clearDurablePendingAck();
}

PendingAckWriteResult LastFmScrobbler::persistPendingAck(const RouteKey &route,
                                                         const ScrobbleQueueEpoch &queueEpoch,
                                                         const CompletedScrobbleOutcome &outcome)
{
    if (!outcome.response.parsed || !outcome.response.ok || !route.isValid()) {
        return PendingAckWriteResult::Saved;
    }
    ScrobblePendingAck ack;
    ack.routeDigest = route.digest();
    ack.queueEpoch = queueEpoch;
    ack.acceptedIds = outcome.remainingAcceptedIds;
    ack.skippedIds = outcome.remainingSkippedIds;
    ack.settledAcceptedCount = outcome.settledAcceptedCount;
    ack.settledSkippedCount = outcome.settledSkippedCount;
    if (ack.isEmpty()) {
        return PendingAckWriteResult::Saved;
    }
    return m_history.savePendingAck(ListenHistoryStore::LastFm, ack);
}

void LastFmScrobbler::retainUnpersistedAck(const std::shared_ptr<InFlightScrobble> &inFlight)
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
        if (m_inFlightScrobble == inFlight) {
            m_inFlightScrobble.reset();
        }
        return;
    }
    inFlight->ackPersisted = false;
    if (!m_pendingAckRetryTimer.isActive()) {
        m_pendingAckRetryTimer.start();
    }
    submissionFailed(QStringLiteral("Could not save scrobble delivery"));
}

void LastFmScrobbler::retryPendingAckPersistence()
{
    if (!m_inFlightScrobble || !m_inFlightScrobble->completed.has_value()
        || m_inFlightScrobble->ackPersisted) {
        m_pendingAckRetryTimer.stop();
        return;
    }
    if (canUpload() && scrobbleCurrent(m_inFlightScrobble->permit)
        && currentRoute() == m_inFlightScrobble->route) {
        m_pendingAckRetryTimer.stop();
        settleCompletedScrobble();
        return;
    }
    const PendingAckWriteResult saved =
        persistPendingAck(m_inFlightScrobble->route, m_inFlightScrobble->queueEpoch,
                          *m_inFlightScrobble->completed);
    if (saved == PendingAckWriteResult::Saved) {
        m_inFlightScrobble->ackPersisted = true;
        m_pendingAckRetryTimer.stop();
    } else if (saved == PendingAckWriteResult::StaleEpoch) {
        m_pendingAckRetryTimer.stop();
        m_inFlightScrobble.reset();
    }
}

bool LastFmScrobbler::clearDurablePendingAck()
{
    return m_history.clearPendingAck(ListenHistoryStore::LastFm);
}

bool LastFmScrobbler::settlePersistedAck()
{
    if (!canUpload()) {
        return false;
    }
    const auto loaded = m_history.loadPendingAck(ListenHistoryStore::LastFm);
    if (!loaded) {
        submissionFailed(QStringLiteral("Could not save scrobble delivery"));
        return false;
    }
    if (!*loaded) {
        return true;
    }
    const auto currentEpoch = m_history.queueEpoch(ListenHistoryStore::LastFm);
    if (!currentEpoch) {
        submissionFailed(QStringLiteral("Could not save scrobble delivery"));
        return false;
    }
    ScrobblePendingAck ack = **loaded;
    if (ack.isEmpty() || ack.routeDigest != currentRoute().digest() || ack.queueEpoch != *currentEpoch) {
        if (!m_history.clearPendingAck(ListenHistoryStore::LastFm)) {
            submissionFailed(QStringLiteral("Could not save scrobble delivery"));
            return false;
        }
        return true;
    }
    if (!canUpload()) {
        return false;
    }
    bool staleEpoch = false;
    auto settlePart = [&](QStringList &remaining, int &settledTotal) -> bool {
        if (remaining.isEmpty()) {
            return true;
        }
        int settledNow = 0;
        QStringList unsettled = remaining;
        if (!m_history.ensureOpen()) {
            submissionFailed(QStringLiteral("Could not save scrobble delivery"));
            return false;
        }
        const DeliverySettlement outcome = m_history.settleDelivered(
            ListenHistoryStore::LastFm, remaining, &settledNow, &unsettled, ack.queueEpoch);
        if (outcome == DeliverySettlement::StaleEpoch) {
            staleEpoch = true;
            return false;
        }
        if (outcome == DeliverySettlement::Failed) {
            settledTotal += settledNow;
            remaining = std::move(unsettled);
            const PendingAckWriteResult saved = m_history.savePendingAck(ListenHistoryStore::LastFm, ack);
            if (saved == PendingAckWriteResult::StaleEpoch) {
                staleEpoch = true;
                return false;
            }
            if (saved == PendingAckWriteResult::Failed && !m_inFlightScrobble) {
                auto retained = std::make_shared<InFlightScrobble>();
                retained->permit = m_sessionPermit;
                retained->route = currentRoute();
                retained->queueEpoch = ack.queueEpoch;
                CompletedScrobbleOutcome partial;
                partial.response.parsed = true;
                partial.response.ok = true;
                partial.remainingAcceptedIds = ack.acceptedIds;
                partial.remainingSkippedIds = ack.skippedIds;
                partial.settledAcceptedCount = ack.settledAcceptedCount;
                partial.settledSkippedCount = ack.settledSkippedCount;
                retained->completed = std::move(partial);
                retained->ackPersisted = false;
                m_inFlightScrobble = std::move(retained);
                if (!m_pendingAckRetryTimer.isActive()) {
                    m_pendingAckRetryTimer.start();
                }
            }
            submissionFailed(QStringLiteral("Could not save scrobble delivery"));
            return false;
        }
        settledTotal += settledNow;
        remaining.clear();
        return true;
    };
    if (!settlePart(ack.acceptedIds, ack.settledAcceptedCount)
        || !settlePart(ack.skippedIds, ack.settledSkippedCount)) {
        if (staleEpoch) {
            if (!m_history.clearPendingAck(ListenHistoryStore::LastFm)) {
                submissionFailed(QStringLiteral("Could not save scrobble delivery"));
                return false;
            }
            return canUpload();
        }
        return false;
    }
    const int totalAccepted = ack.settledAcceptedCount;
    const int totalSkipped = ack.settledSkippedCount;
    if (!m_history.clearPendingAck(ListenHistoryStore::LastFm)) {
        submissionFailed(QStringLiteral("Could not save scrobble delivery"));
        return false;
    }
    if (totalAccepted > 0 || totalSkipped > 0) {
        backlogProcessed(totalAccepted, totalSkipped,
                              m_history.pendingCount(ListenHistoryStore::LastFm));
    }
    return canUpload();
}

void LastFmScrobbler::applyConfiguration(ScrobblePermit permit, bool enabled, bool uploadAllowed,
                                         const QString &apiKey, const QString &sharedSecret,
                                         const QString &sessionKey, const StoreFile &history,
                                         const ScrobbleDeliveryPath &delivery, bool updatePermit,
                                         bool preserveSameRouteInFlight, bool credentialPending)
{
    const QString trimmedKey = apiKey.trimmed();
    const QString trimmedSecret = sharedSecret.trimmed();
    const QString trimmedSession = sessionKey.trimmed();
    const QString historyStr = QString::fromStdString(history.path());
    const RouteKey newRoute{m_apiEndpoint, trimmedKey, trimmedSecret, trimmedSession, historyStr, delivery};
    const ScrobblePermit effectivePermit = updatePermit ? permit : m_sessionPermit;
    const bool activeConfig = enabled && uploadAllowed && !credentialPending
        && scrobbleCurrent(effectivePermit) && newRoute.isValid();
    // Keep an already-dispatched scrobble submission (or its retained outcome)
    // across temporary pauses: per-destination disable, offline mode, or a
    // pending credential lookup on the same route. Confirmed disconnects,
    // confirmed missing credentials, and route replacements retire it.
    const bool holdInFlight = (!enabled || !uploadAllowed || credentialPending) && scrobbleCurrent(effectivePermit);
    const bool confirmedMissingCredentials = scrobbleCurrent(effectivePermit) && enabled && uploadAllowed
        && !credentialPending && !newRoute.isValid();
    const bool retireExistingRoute = (m_hasHadActiveRoute && !preserveSameRouteInFlight)
        || confirmedMissingCredentials;

    if (m_inFlightScrobble) {
        if (m_inFlightScrobble->requestId == 0 && !m_inFlightScrobble->completed.has_value()) {
            m_pendingAckRetryTimer.stop();
            m_inFlightScrobble.reset();
        } else if (preserveSameRouteInFlight && activeConfig && m_inFlightScrobble->route == newRoute) {
            m_inFlightScrobble->permit = effectivePermit;
        } else if (preserveSameRouteInFlight && holdInFlight
                   && matchesPausedRoute(trimmedKey, trimmedSecret, trimmedSession, history, delivery)) {
            m_inFlightScrobble->permit = effectivePermit;
        } else {
            m_pendingAckRetryTimer.stop();
            m_inFlightScrobble.reset();
        }
    }

    if (updatePermit && m_sessionPermit != permit) {
        m_sessionPermit = std::move(permit);
        if (!m_inFlightScrobble) {
            m_announcedNowPlayingPath.clear();
        }
    }

    if (retireExistingRoute) {
        (void)clearDurablePendingAck();
    }

    m_enabled = enabled;
    m_uploadAllowed = uploadAllowed;
    m_apiKey = trimmedKey;
    m_sharedSecret = trimmedSecret;
    m_sessionKey = trimmedSession;
    m_historyPath = historyStr;
    m_deliveryPath = delivery;
    m_history.select(history, delivery, ListenHistoryStore::LastFm);
    if (retireExistingRoute) {
        (void)clearDurablePendingAck();
    }
    if (activeConfig) {
        m_hasHadActiveRoute = true;
    }
    m_scrobbleSubmissionInFlight = (m_inFlightScrobble && m_inFlightScrobble->requestId != 0);

    if (!canUpload()) {
        m_retryTimer.stop();
        // Nothing is being announced any more, so whatever was announced before
        // is no longer standing on the service: forget it and let a later
        // re-enable announce the current track again.
        m_announcedNowPlayingPath.clear();
        if (m_inFlightScrobble && m_inFlightScrobble->completed.has_value()
            && !m_inFlightScrobble->ackPersisted) {
            retryPendingAckPersistence();
        }
        return;
    }

    m_retryTimer.start();
    if (m_inFlightScrobble && m_inFlightScrobble->completed.has_value()) {
        settleCompletedScrobble();
        return;
    }
    uploadBacklog();
}

void LastFmScrobbler::configureWithPermit(ScrobblePermit permit, bool enabled, bool uploadAllowed,
                                          const QString &apiKey, const QString &sharedSecret,
                                          const QString &sessionKey, const StoreFile &history,
                                          const ScrobbleDeliveryPath &delivery, bool preserveSameRouteInFlight,
                                          bool credentialPending)
{
    applyConfiguration(std::move(permit), enabled, uploadAllowed, apiKey, sharedSecret, sessionKey,
                       history, delivery, /*updatePermit=*/true, preserveSameRouteInFlight, credentialPending);
}

void LastFmScrobbler::setApiEndpoint(QString endpoint)
{
    if (m_apiEndpoint != endpoint) {
        m_inFlightScrobble.reset();
        m_scrobbleSubmissionInFlight = false;
    }
    m_apiEndpoint = std::move(endpoint);
}

void LastFmScrobbler::configure(bool enabled, bool uploadAllowed, const QString &apiKey, const QString &sharedSecret, const QString &sessionKey, const StoreFile &history, const ScrobbleDeliveryPath &delivery)
{
    applyConfiguration(m_sessionPermit, enabled, uploadAllowed, apiKey, sharedSecret, sessionKey,
                       history, delivery, /*updatePermit=*/false, /*preserveSameRouteInFlight=*/true,
                       /*credentialPending=*/false);
}

void LastFmScrobbler::trackStarted(const Track &track)
{
    m_currentTrack = track;
    m_hasCurrentTrack = true;
    m_playing = true;
    submitNowPlayingForTrackStart(track);
}

void LastFmScrobbler::resumeTrack(const Track &track, qint64 elapsedMs, bool playing)
{
    Q_UNUSED(elapsedMs);
    adoptCurrentTrack(track, playing);
}

void LastFmScrobbler::adoptCurrentTrack(const Track &track, bool playing)
{
    m_currentTrack = track;
    m_hasCurrentTrack = true;
    m_playing = playing;
    if (!playing || !canUpload() || track.path == m_announcedNowPlayingPath) {
        return;
    }

    submitNowPlayingForTrackStart(track);
}

void LastFmScrobbler::playbackStateChanged(bool playing)
{
    if (!m_hasCurrentTrack || m_playing == playing) {
        return;
    }

    m_playing = playing;
    if (m_playing) {
        resendNowPlaying();
    }
}

void LastFmScrobbler::resendNowPlaying()
{
    if (!m_hasCurrentTrack || !m_playing) {
        return;
    }
    // Rate-limit to avoid flooding Last.fm when the user rapidly toggles
    // play/pause or the offline switch.
    const qint64 now = currentWallSecs();
    if (now - m_lastNowPlayingSecs >= kNowPlayingResubmitMinSecs) {
        submitNowPlaying(m_currentTrack);
    }
}

void LastFmScrobbler::startAuthentication(const QString &apiKey, const QString &sharedSecret, quint64 attempt)
{
    cancelAuthentication();
    m_authAttempt = attempt;
    const QString trimmedApiKey = apiKey.trimmed();
    const QString trimmedSecret = sharedSecret.trimmed();
    if (trimmedApiKey.isEmpty() || trimmedSecret.isEmpty()) {
        authenticationFailed(m_authAttempt, QStringLiteral("Last.fm API key and shared secret are required."));
        return;
    }

    m_authPollTimer.stop();
    m_authPollAttempts = 0;
    m_authRequestInFlight = false;
    m_pendingAuthToken.clear();
    m_pendingAuthApiKey = trimmedApiKey;
    m_pendingAuthSecret = trimmedSecret;

    LastFmApi::Params params;
    LastFmApi::addParam(params, QStringLiteral("method"), QStringLiteral("auth.getToken"));
    LastFmApi::addParam(params, QStringLiteral("api_key"), m_pendingAuthApiKey);
    postParams(params, RequestKind::AuthToken);
}

void LastFmScrobbler::cancelAuthentication()
{
    ++m_authGeneration;
    m_authPollTimer.stop();
    m_authPollAttempts = 0;
    m_authRequestInFlight = false;
    m_pendingAuthToken.clear();
}

void LastFmScrobbler::pollAuthSession()
{
    if (m_authRequestInFlight || m_pendingAuthToken.isEmpty()) {
        return;
    }
    if (m_authPollAttempts >= maxAuthPollAttempts) {
        cancelAuthentication();
        authenticationFailed(m_authAttempt, QStringLiteral("Timed out waiting for Last.fm authorization. Try logging in again."));
        return;
    }

    ++m_authPollAttempts;
    m_authRequestInFlight = true;
    LastFmApi::Params params;
    LastFmApi::addParam(params, QStringLiteral("method"), QStringLiteral("auth.getSession"));
    LastFmApi::addParam(params, QStringLiteral("api_key"), m_pendingAuthApiKey);
    LastFmApi::addParam(params, QStringLiteral("token"), m_pendingAuthToken);
    postParams(params, RequestKind::AuthSession);
}

void LastFmScrobbler::uploadBacklog()
{
    if (!canUpload() || m_scrobbleSubmissionInFlight
        || (m_inFlightScrobble && m_inFlightScrobble->requestId != 0)) {
        return;
    }
    if (m_inFlightScrobble && m_inFlightScrobble->completed.has_value()) {
        if (currentRoute() == m_inFlightScrobble->route && scrobbleCurrent(m_inFlightScrobble->permit)) {
            settleCompletedScrobble();
        }
        return;
    }
    if (!m_history.ensureOpen() || !canUpload()) {
        return;
    }
    if (!settlePersistedAck()) {
        return;
    }

    QList<LastFmApi::Scrobble> batch;
    QStringList submittedIds;
    ScrobbleQueueEpoch submittedEpoch;
    int staleRetries = 0;
    while (batch.isEmpty()) {
        if (!canUpload()) {
            return;
        }
        const auto batchRead = m_history.readUnsentBatch(ListenHistoryStore::LastFm, maxScrobblesPerBatch);
        if (!batchRead || batchRead->rows.isEmpty() || !canUpload()) {
            return;
        }
        submittedEpoch = batchRead->epoch;
        const QList<ScrobbleDeliveryStore::Listen> &rows = batchRead->rows;
        // Rows the service can never accept (no artist/title, or tracks under
        // the 30s scrobble minimum) are marked sent up front; left unsent at
        // the head of the queue they would block every valid listen forever.
        QStringList skippedIds;
        for (const ScrobbleDeliveryStore::Listen &row : rows) {
            if (!LastFmApi::hasMinimumMetadata(row.track) || LastFmApi::isKnownTooShortToScrobble(row.track)) {
                skippedIds.push_back(row.id);
                continue;
            }
            batch.push_back(LastFmApi::scrobbleFromTrack(row.track, row.listenedAtSecs));
            submittedIds.push_back(row.id);
        }
        if (!skippedIds.isEmpty()) {
            int skippedSettled = 0;
            const auto skippedOutcome = m_history.settleDelivered(
                ListenHistoryStore::LastFm, skippedIds, &skippedSettled, nullptr, submittedEpoch);
            if (skippedSettled > 0) {
                backlogProcessed(0, skippedSettled, m_history.pendingCount(ListenHistoryStore::LastFm));
            }
            if (skippedOutcome == DeliverySettlement::StaleEpoch) {
                batch.clear();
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
        if (!batch.isEmpty()) {
            const auto latestEpoch = m_history.queueEpoch(ListenHistoryStore::LastFm);
            if (!latestEpoch) {
                return;
            }
            if (*latestEpoch != submittedEpoch) {
                batch.clear();
                submittedIds.clear();
                if (++staleRetries >= 6) return;
                continue;
            }
        }
        if (skippedIds.isEmpty() && batch.isEmpty()) {
            return;
        }
    }
    if (!canUpload()) {
        return;
    }

    LastFmApi::Params params;
    LastFmApi::addParam(params, QStringLiteral("method"), QStringLiteral("track.scrobble"));
    LastFmApi::addParam(params, QStringLiteral("api_key"), m_apiKey);
    LastFmApi::addParam(params, QStringLiteral("sk"), m_sessionKey);
    for (int index = 0; index < batch.size(); ++index) {
        LastFmApi::addScrobbleParams(params, batch.at(index), index);
    }
    postParams(params, RequestKind::Scrobble, submittedIds, submittedEpoch);
}

void LastFmScrobbler::submitNowPlaying(const Track &track)
{
    if (!canUpload()) {
        return;
    }
    if (!LastFmApi::hasMinimumMetadata(track)) {
        muzaiten::native::logWarn("muzaiten.lastfm",
            "cannot submit Last.fm now-playing without tagged title and artist " + track.path.toStdString());
        return;
    }
    if (LastFmApi::isKnownTooShortToScrobble(track)) {
        return;
    }

    LastFmApi::Params params;
    LastFmApi::addParam(params, QStringLiteral("method"), QStringLiteral("track.updateNowPlaying"));
    LastFmApi::addParam(params, QStringLiteral("api_key"), m_apiKey);
    LastFmApi::addParam(params, QStringLiteral("sk"), m_sessionKey);
    addCommonTrackParams(params, LastFmApi::scrobbleFromTrack(track, 0));
    if (postParams(params, RequestKind::NowPlaying)) {
        m_lastNowPlayingSecs = currentWallSecs();
        m_announcedNowPlayingPath = track.path;
    }
}

void LastFmScrobbler::submitNowPlayingForTrackStart(const Track &track)
{
    const qint64 now = currentWallSecs();
    if (m_lastNowPlayingSecs == 0 || now - m_lastNowPlayingSecs >= kTrackStartNowPlayingMinSecs) {
        m_hasPendingTrackStartNowPlaying = false;
        m_trackStartNowPlayingTimer.stop();
        submitNowPlaying(track);
        return;
    }

    m_pendingTrackStartNowPlaying = track;
    m_hasPendingTrackStartNowPlaying = true;
    const qint64 delayMs = std::max<qint64>(1, (kTrackStartNowPlayingMinSecs - (now - m_lastNowPlayingSecs)) * 1000);
    m_trackStartNowPlayingTimer.start(static_cast<int>(delayMs));
}

void LastFmScrobbler::submitPendingTrackStartNowPlaying()
{
    if (!m_hasPendingTrackStartNowPlaying) {
        return;
    }

    const Track track = m_pendingTrackStartNowPlaying;
    m_hasPendingTrackStartNowPlaying = false;
    if (!m_playing || !m_hasCurrentTrack || track.path != m_currentTrack.path) {
        return;
    }

    submitNowPlaying(track);
}

bool LastFmScrobbler::postParams(LastFmApi::Params params, RequestKind kind, const QStringList &submittedIds,
                                 ScrobbleQueueEpoch submittedEpoch)
{
    const bool auth = kind == RequestKind::AuthToken || kind == RequestKind::AuthSession;
    const QString secret = auth ? m_pendingAuthSecret : m_sharedSecret;
    LastFmApi::addParam(params, QStringLiteral("api_sig"), LastFmApi::signature(params, secret));

    const QByteArray requestBody = LastFmApi::formBody(params);
    muzaiten::native::HttpRequest request;
    request.method = "POST";
    request.url = m_apiEndpoint.toStdString();
    request.timeout = std::chrono::milliseconds(30000);
    request.redirectPolicy = muzaiten::native::RedirectPolicy::SameOrigin;
    request.headers.push_back({"Content-Type", "application/x-www-form-urlencoded; charset=UTF-8"});
    request.headers.push_back({"Accept", "application/xml"});
    if (!requestBody.isEmpty()) {
        const auto *bytes = reinterpret_cast<const uint8_t *>(requestBody.constData());
        request.body.assign(bytes, bytes + requestBody.size());
    }

    const ScrobblePermit permit = m_sessionPermit;
    const quint64 generation = m_authGeneration;
    std::shared_ptr<InFlightScrobble> inFlight;

    auto dispatch = [&](muzaiten::native::HttpRequest req) -> muzaiten::native::HttpClient::RequestId {
        return m_http.send(
            std::move(req),
            [this, loop = m_loop, alive = m_alive.token(), kind, submittedIds, generation, permit, inFlight](
                muzaiten::native::HttpResponse httpResp) {
                muzaiten::native::postGuarded(
                    *loop, alive,
                    [this, httpResp = std::move(httpResp), kind, submittedIds, generation, permit, inFlight]() {
                        if (kind == RequestKind::Scrobble) {
                            if (!inFlight || m_inFlightScrobble != inFlight || inFlight->requestId == 0) {
                                return;
                            }
                            inFlight->requestId = 0;
                            const int status = httpResp.statusCode;
                            const QByteArray body = httpResp.body.empty()
                                ? QByteArray()
                                : QByteArray(reinterpret_cast<const char *>(httpResp.body.data()),
                                             static_cast<qsizetype>(httpResp.body.size()));
                            const LastFmApi::Response response = LastFmApi::parseXml(body);
                            const QString errorString = httpResp.timedOut
                                ? QStringLiteral("timeout")
                                : QString::number(httpResp.curlErrorCode);
                            const QString statusText = status > 0 ? QString::number(status) : QStringLiteral("network");
                            const QString transportMessage = QStringLiteral("Last.fm request failed (%1): %2")
                                                                 .arg(statusText, errorString);
                            const bool networkError = (!httpResp.ok()) && !response.parsed;
                            m_scrobbleSubmissionInFlight = false;
                            CompletedScrobbleOutcome outcome;
                            outcome.submittedIds = inFlight->submittedIds;
                            outcome.response = response;
                            outcome.networkError = networkError;
                            outcome.transportMessage = transportMessage;
                            if (response.parsed && response.ok) {
                                classifyScrobbleDispositions(inFlight->submittedIds, response,
                                                             outcome.remainingAcceptedIds, outcome.remainingSkippedIds);
                            }
                            inFlight->completed = std::move(outcome);
                            if (canUpload() && scrobbleCurrent(inFlight->permit) && currentRoute() == inFlight->route) {
                                settleCompletedScrobble();
                            } else {
                                retainUnpersistedAck(inFlight);
                            }
                            return;
                        }
                        const bool authRequest = kind == RequestKind::AuthToken || kind == RequestKind::AuthSession;
                        if (authRequest ? generation != m_authGeneration : (!scrobbleCurrent(permit) || !canUpload())) {
                            return;
                        }
                        handleRequestFinished(httpResp, kind, submittedIds);
                    });
            });
    };

    if (auth) {
        return dispatch(std::move(request)) != 0;
    }

    request.beforeStart = [permit]() { return scrobbleCurrent(permit); };
    // Linearize permit revocation against HTTP dispatch so no POST can
    // begin after the issuing thread revokes the upload permit.
    bool dispatched = false;
    scrobbleDispatchIfCurrent(permit, [&] {
        if (!canUpload()) {
            return;
        }
        if (kind == RequestKind::Scrobble) {
            m_scrobbleSubmissionInFlight = true;
            inFlight = std::make_shared<InFlightScrobble>();
            inFlight->permit = permit;
            inFlight->route = currentRoute();
            inFlight->queueEpoch = submittedEpoch;
            inFlight->submittedIds = submittedIds;
            m_inFlightScrobble = inFlight;
        }
        const auto httpReqId = dispatch(std::move(request));
        if (httpReqId == 0) {
            if (inFlight) {
                m_scrobbleSubmissionInFlight = false;
                if (m_inFlightScrobble == inFlight) {
                    m_inFlightScrobble.reset();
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

void LastFmScrobbler::handleRequestFinished(const muzaiten::native::HttpResponse &httpResponse,
                                            RequestKind kind, const QStringList &submittedIds)
{
    const int status = httpResponse.statusCode;
    const QByteArray body = httpResponse.body.empty()
        ? QByteArray()
        : QByteArray(reinterpret_cast<const char *>(httpResponse.body.data()),
                     static_cast<qsizetype>(httpResponse.body.size()));
    const LastFmApi::Response response = LastFmApi::parseXml(body);
    const QString errorString = httpResponse.timedOut
        ? QStringLiteral("timeout")
        : QString::number(httpResponse.curlErrorCode);
    const QString statusText = status > 0 ? QString::number(status) : QStringLiteral("network");
    const QString transportMessage = QStringLiteral("Last.fm request failed (%1): %2").arg(statusText, errorString);
    const bool networkError = (!httpResponse.ok()) && !response.parsed;

    if (kind == RequestKind::Scrobble) {
        m_scrobbleSubmissionInFlight = false;
    }

    switch (kind) {
    case RequestKind::AuthToken:
        handleAuthTokenResponse(response);
        break;
    case RequestKind::AuthSession:
        handleAuthSessionResponse(response);
        break;
    case RequestKind::NowPlaying:
        handleNowPlayingResponse(response, transportMessage);
        break;
    case RequestKind::Scrobble:
        handleScrobbleResponse(response, networkError, transportMessage, submittedIds);
        break;
    }
}

void LastFmScrobbler::handleAuthTokenResponse(const LastFmApi::Response &response)
{
    if (!response.parsed || !response.ok || response.token.isEmpty()) {
        authenticationFailed(m_authAttempt, responseErrorText(response, QStringLiteral("Last.fm could not create an authentication token.")));
        return;
    }

    m_pendingAuthToken = response.token;
    const QByteArray apiKeyUtf8 = m_pendingAuthApiKey.toUtf8();
    const QByteArray tokenUtf8 = m_pendingAuthToken.toUtf8();
    const std::string authUrl = std::string(authRootUrl)
        + "?api_key=" + muzaiten::native::urlEncodeComponent(
            std::string_view(apiKeyUtf8.constData(), static_cast<size_t>(apiKeyUtf8.size())))
        + "&token=" + muzaiten::native::urlEncodeComponent(
            std::string_view(tokenUtf8.constData(), static_cast<size_t>(tokenUtf8.size())));
    authenticationUrlReady(m_authAttempt, QString::fromStdString(authUrl));

    // Poll auth.getSession until the user authorizes in the browser, so the
    // session is picked up automatically with no further interaction.
    m_authPollAttempts = 0;
    m_authPollTimer.start();
}

void LastFmScrobbler::handleAuthSessionResponse(const LastFmApi::Response &response)
{
    m_authRequestInFlight = false;

    if (response.parsed && response.ok && !response.sessionKey.isEmpty()) {
        const QString sessionName = response.sessionName.contains(response.sessionKey) ? QString() : response.sessionName;
        const QString sessionKey = response.sessionKey;
        cancelAuthentication();
        authenticationSucceeded(m_authAttempt, sessionName, sessionKey);
        return;
    }

    // The token is not authorized yet; keep polling until the user finishes
    // in the browser or the attempt budget runs out.
    if (response.parsed && !response.ok && response.errorCode == errorTokenNotAuthorized) {
        return;
    }

    // An expired token or any other hard failure ends the attempt.
    if (response.parsed && !response.ok && response.errorCode == errorTokenExpired) {
        cancelAuthentication();
        authenticationFailed(m_authAttempt, QStringLiteral("Last.fm authorization expired before it completed. Try logging in again."));
        return;
    }
    if (response.parsed && !response.ok) {
        cancelAuthentication();
        authenticationFailed(m_authAttempt, responseErrorText(response, QStringLiteral("Last.fm authentication did not complete.")));
        return;
    }

    // Unparsed/network errors are transient; let the poll timer try again.
}

void LastFmScrobbler::handleNowPlayingResponse(const LastFmApi::Response &response, const QString &transportMessage)
{
    if (response.parsed && response.ok) {
        return;
    }

    const LastFmApi::FailureAction action = LastFmApi::scrobbleFailureAction(response, !response.parsed);
    if (action == LastFmApi::FailureAction::Reauthenticate) {
        disableScrobbling(QStringLiteral("Last.fm session was rejected. Re-authenticate Last.fm scrobbling."));
        return;
    }
    if (action == LastFmApi::FailureAction::Disable) {
        disableScrobbling(responseErrorText(response, transportMessage));
        return;
    }

    const QString message = responseErrorText(response, transportMessage);
    muzaiten::native::logWarn("muzaiten.lastfm", message.toStdString());
    submissionFailed(message);
}

void LastFmScrobbler::settleCompletedScrobble()
{
    auto inFlight = m_inFlightScrobble;
    if (!inFlight || !inFlight->completed.has_value()) {
        return;
    }
    auto &outcome = *inFlight->completed;
    if (outcome.response.parsed && outcome.response.ok) {
        const bool hasWork = !outcome.remainingAcceptedIds.isEmpty()
            || !outcome.remainingSkippedIds.isEmpty()
            || outcome.settledAcceptedCount > 0
            || outcome.settledSkippedCount > 0;
        if (hasWork) {
            bool staleEpoch = false;
            auto settlePart = [&](QStringList &remaining, int &settledTotal) -> bool {
                if (remaining.isEmpty()) {
                    return true;
                }
                int settledNow = 0;
                QStringList unsettled = remaining;
                if (!m_history.ensureOpen()) {
                    const PendingAckWriteResult saved =
                        persistPendingAck(inFlight->route, inFlight->queueEpoch, outcome);
                    if (saved == PendingAckWriteResult::StaleEpoch) {
                        staleEpoch = true;
                        return false;
                    }
                    inFlight->ackPersisted = (saved == PendingAckWriteResult::Saved);
                    if (!inFlight->ackPersisted && !m_pendingAckRetryTimer.isActive()) {
                        m_pendingAckRetryTimer.start();
                    }
                    submissionFailed(QStringLiteral("Could not save scrobble delivery"));
                    return false;
                }
                const DeliverySettlement settled = m_history.settleDelivered(
                    ListenHistoryStore::LastFm, remaining, &settledNow, &unsettled, inFlight->queueEpoch);
                if (settled == DeliverySettlement::StaleEpoch) {
                    staleEpoch = true;
                    return false;
                }
                if (settled == DeliverySettlement::Failed) {
                    settledTotal += settledNow;
                    remaining = std::move(unsettled);
                    const PendingAckWriteResult saved =
                        persistPendingAck(inFlight->route, inFlight->queueEpoch, outcome);
                    if (saved == PendingAckWriteResult::StaleEpoch) {
                        staleEpoch = true;
                        return false;
                    }
                    inFlight->ackPersisted = (saved == PendingAckWriteResult::Saved);
                    if (!inFlight->ackPersisted && !m_pendingAckRetryTimer.isActive()) {
                        m_pendingAckRetryTimer.start();
                    }
                    submissionFailed(QStringLiteral("Could not save scrobble delivery"));
                    return false;
                }
                settledTotal += settledNow;
                remaining.clear();
                return true;
            };
            if (!settlePart(outcome.remainingAcceptedIds, outcome.settledAcceptedCount)
                || !settlePart(outcome.remainingSkippedIds, outcome.settledSkippedCount)) {
                if (staleEpoch) {
                    m_pendingAckRetryTimer.stop();
                    if (m_inFlightScrobble == inFlight) {
                        m_inFlightScrobble.reset();
                    }
                    uploadBacklog();
                }
                return;
            }
            const int totalAccepted = outcome.settledAcceptedCount;
            const int totalSkipped = outcome.settledSkippedCount;
            m_pendingAckRetryTimer.stop();
            if (!clearDurablePendingAck()) {
                submissionFailed(QStringLiteral("Could not save scrobble delivery"));
                return;
            }
            if (m_inFlightScrobble == inFlight) {
                m_inFlightScrobble.reset();
            }
            if (totalAccepted > 0 || totalSkipped > 0) {
                backlogProcessed(totalAccepted, totalSkipped,
                                      m_history.pendingCount(ListenHistoryStore::LastFm));
            }
        } else {
            m_pendingAckRetryTimer.stop();
            if (!clearDurablePendingAck()) {
                submissionFailed(QStringLiteral("Could not save scrobble delivery"));
                return;
            }
            if (m_inFlightScrobble == inFlight) {
                m_inFlightScrobble.reset();
            }
        }
        // Keep draining until the backlog is empty.
        uploadBacklog();
        return;
    }

    const LastFmApi::FailureAction action = LastFmApi::scrobbleFailureAction(outcome.response, outcome.networkError);
    const QString message = responseErrorText(outcome.response, outcome.transportMessage);
    muzaiten::native::logWarn("muzaiten.lastfm", message.toStdString());

    if (action == LastFmApi::FailureAction::DropSubmitted) {
        if (!outcome.submittedIds.isEmpty()) {
            QStringList remainingIds = outcome.submittedIds;
            const DeliverySettlement dropped = m_history.ensureOpen()
                ? m_history.settleDelivered(ListenHistoryStore::LastFm, outcome.submittedIds,
                                            nullptr, &remainingIds, inFlight->queueEpoch)
                : DeliverySettlement::Failed;
            if (dropped == DeliverySettlement::Failed) {
                outcome.submittedIds = std::move(remainingIds);
                submissionFailed(QStringLiteral("Could not save scrobble delivery"));
                return;
            }
            outcome.submittedIds.clear();
        }
        if (m_inFlightScrobble == inFlight) {
            m_inFlightScrobble.reset();
        }
        submissionFailed(message);
        return;
    }

    if (m_inFlightScrobble == inFlight) {
        m_inFlightScrobble.reset();
    }
    switch (action) {
    case LastFmApi::FailureAction::RetryLater:
        submissionFailed(message);
        return;
    case LastFmApi::FailureAction::DropSubmitted:
        return;
    case LastFmApi::FailureAction::Reauthenticate:
        disableScrobbling(QStringLiteral("Last.fm session was rejected. Re-authenticate Last.fm scrobbling."));
        return;
    case LastFmApi::FailureAction::Disable:
        disableScrobbling(message);
        return;
    case LastFmApi::FailureAction::Ignore:
        return;
    }
}

void LastFmScrobbler::handleScrobbleResponse(const LastFmApi::Response &response,
                                             bool networkError,
                                             const QString &transportMessage,
                                             const QStringList &submittedIds)
{
    if (response.parsed && response.ok) {
        if (m_history.ensureOpen()) {
            QStringList acceptedIds;
            QStringList skippedIds;
            classifyScrobbleDispositions(submittedIds, response, acceptedIds, skippedIds);
            int acceptedSettled = 0;
            int skippedSettled = 0;
            if ((!acceptedIds.isEmpty()
                 && m_history.settleDelivered(ListenHistoryStore::LastFm, acceptedIds, &acceptedSettled)
                     == DeliverySettlement::Failed)
                || (!skippedIds.isEmpty()
                    && m_history.settleDelivered(ListenHistoryStore::LastFm, skippedIds, &skippedSettled)
                        == DeliverySettlement::Failed)) {
                submissionFailed(QStringLiteral("Could not save scrobble delivery"));
                return;
            }
            if (acceptedSettled > 0 || skippedSettled > 0) {
                backlogProcessed(acceptedSettled, skippedSettled,
                                      m_history.pendingCount(ListenHistoryStore::LastFm));
            }
        }
        // Keep draining until the backlog is empty.
        uploadBacklog();
        return;
    }

    const LastFmApi::FailureAction action = LastFmApi::scrobbleFailureAction(response, networkError);
    const QString message = responseErrorText(response, transportMessage);
    muzaiten::native::logWarn("muzaiten.lastfm", message.toStdString());

    switch (action) {
    case LastFmApi::FailureAction::RetryLater:
        submissionFailed(message);
        // Transient server failures and rate limits delay delivery, not collection.
        return;
    case LastFmApi::FailureAction::DropSubmitted:
        if (m_history.ensureOpen()) {
            m_history.settleDelivered(ListenHistoryStore::LastFm, submittedIds);
        }
        submissionFailed(message);
        return;
    case LastFmApi::FailureAction::Reauthenticate:
        disableScrobbling(QStringLiteral("Last.fm session was rejected. Re-authenticate Last.fm scrobbling."));
        return;
    case LastFmApi::FailureAction::Disable:
        disableScrobbling(message);
        return;
    case LastFmApi::FailureAction::Ignore:
        return;
    }
}

void LastFmScrobbler::disableScrobbling(const QString &message)
{
    m_enabled = false;
    m_retryTimer.stop();
    disabledAfterFailures(message);
}

bool LastFmScrobbler::canUpload() const
{
    return scrobbleCurrent(m_sessionPermit) && m_enabled && m_uploadAllowed && hasCredentials();
}

bool LastFmScrobbler::hasCredentials() const
{
    return !m_apiKey.isEmpty() && !m_sharedSecret.isEmpty() && !m_sessionKey.isEmpty();
}
