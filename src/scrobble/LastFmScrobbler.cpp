#include "scrobble/LastFmScrobbler.h"

#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Log.h"
#include "native/Utf8.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>

namespace {

constexpr int maxScrobblesPerBatch = 50;
constexpr int retryIntervalMs = 60 * 1000;
constexpr int dailyLimitRetryIntervalMs = 60 * 60 * 1000;
// Listens dropped one after another before the drain waits for the next retry.
constexpr int maxDroppedInARow = 3;
// The longest wait between two tries to save an accepted delivery locally.
constexpr int maxAckRetryDelayMs = 60000;
constexpr int authPollIntervalMs = 3000;
constexpr int maxAuthPollAttempts = 60;
// Minimum milliseconds between "now playing" resubmissions on play/resume, to
// prevent play-pause spam from flooding Last.fm with update requests.
constexpr std::int64_t kNowPlayingResubmitMinMs = 30 * 1000;
// Minimum milliseconds between eager "now playing" updates for new track starts.
// Rapid skips are coalesced so only the latest selected track is submitted.
constexpr std::int64_t kTrackStartNowPlayingMinMs = 10 * 1000;
constexpr int errorTokenNotAuthorized = 14;
constexpr int errorTokenExpired = 15;
constexpr std::string_view authRootUrl = "https://www.last.fm/api/auth/";

void addCommonTrackParams(LastFmApi::Params &params, const LastFmApi::Scrobble &scrobble)
{
    LastFmApi::addParam(params, "artist", scrobble.artist);
    LastFmApi::addParam(params, "track", scrobble.track);
    LastFmApi::addParamIfPresent(params, "album", scrobble.album);
    if (std::string aa = muzaiten::native::trimUnicode(scrobble.albumArtist); !aa.empty()) {
        LastFmApi::addParam(params, "albumArtist", std::move(aa));
    }
    if (scrobble.trackNumber > 0) {
        LastFmApi::addParam(params, "trackNumber", std::to_string(scrobble.trackNumber));
    }
    LastFmApi::addParamIfPresent(params, "mbid", scrobble.mbid);
    if (scrobble.durationSecs > 0) {
        LastFmApi::addParam(params, "duration", std::to_string(scrobble.durationSecs));
    }
}

std::string responseErrorText(const LastFmApi::Response &response, const std::string &transportMessage)
{
    if (response.parsed && !response.ok) {
        return "Last.fm error " + std::to_string(response.errorCode);
    }
    return transportMessage.empty() ? std::string("Last.fm request failed") : transportMessage;
}

// Partitions submitted IDs into service-accepted and service-ignored groups so
// partial local settlement retries preserve exact accepted vs. skipped counts.
// Listens refused only by the daily limit belong to neither group. Returns
// whether the limit was reached.
bool classifyScrobbleDispositions(const std::vector<std::string> &submittedIds, const LastFmApi::Response &response,
                                  std::vector<std::string> &acceptedIds, std::vector<std::string> &skippedIds)
{
    acceptedIds.clear();
    skippedIds.clear();
    const std::size_t count = submittedIds.size();
    if (count == 0) {
        return false;
    }
    const bool dailyLimitReached = std::ranges::contains(response.ignoredCodes, LastFmApi::ignoredDailyLimit);
    if (response.ignoredCodes.size() == count) {
        for (std::size_t i = 0; i < count; ++i) {
            if (response.ignoredCodes[i] == LastFmApi::ignoredDailyLimit) {
                continue;
            }
            if (response.ignoredCodes[i] != 0) {
                skippedIds.push_back(submittedIds[i]);
            } else {
                acceptedIds.push_back(submittedIds[i]);
            }
        }
        return dailyLimitReached;
    }
    if (response.accepted == 0 && dailyLimitReached) {
        return true;
    }
    if (response.ignored == 0) {
        acceptedIds = submittedIds;
        return dailyLimitReached;
    }
    if (response.accepted == 0 && response.ignored > 0) {
        skippedIds = submittedIds;
        return dailyLimitReached;
    }
    if (response.ignored > 0) {
        const std::size_t targetSkipped = static_cast<std::size_t>(
            std::clamp<std::ptrdiff_t>(response.ignored, 0, static_cast<std::ptrdiff_t>(count)));
        std::size_t skippedSoFar = 0;
        std::vector<std::string> unassigned;
        const std::size_t known = std::min(response.ignoredCodes.size(), count);
        for (std::size_t i = 0; i < known; ++i) {
            if (response.ignoredCodes[i] == LastFmApi::ignoredDailyLimit) {
                ++skippedSoFar;
                continue;
            }
            if (response.ignoredCodes[i] != 0) {
                skippedIds.push_back(submittedIds[i]);
                ++skippedSoFar;
            } else {
                acceptedIds.push_back(submittedIds[i]);
            }
        }
        for (std::size_t i = known; i < count; ++i) {
            unassigned.push_back(submittedIds[i]);
        }
        const std::size_t remainingToSkip = targetSkipped > skippedSoFar ? (targetSkipped - skippedSoFar) : 0;
        const std::size_t takeAccepted = unassigned.size() > remainingToSkip
            ? (unassigned.size() - remainingToSkip) : 0;
        for (std::size_t i = 0; i < unassigned.size(); ++i) {
            if (i < takeAccepted) {
                acceptedIds.push_back(unassigned[i]);
            } else {
                skippedIds.push_back(unassigned[i]);
            }
        }
        return dailyLimitReached;
    }
    for (std::size_t i = 0; i < count; ++i) {
        const int code = i < response.ignoredCodes.size() ? response.ignoredCodes[i] : 0;
        if (code == LastFmApi::ignoredDailyLimit) {
            continue;
        }
        if (code != 0) {
            skippedIds.push_back(submittedIds[i]);
        } else {
            acceptedIds.push_back(submittedIds[i]);
        }
    }
    return dailyLimitReached;
}

} // namespace

LastFmScrobbler::LastFmScrobbler(muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent())
    , m_retryTimer(*m_loop)
    , m_pendingAckRetryTimer(*m_loop)
    , m_authPollTimer(*m_loop)
    , m_trackStartNowPlayingTimer(*m_loop)
    , m_batchLimit(maxScrobblesPerBatch)
{
    m_retryTimer.setInterval(retryIntervalMs);
    m_pendingAckRetryTimer.setSingleShot(true);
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

std::string LastFmScrobbler::RouteKey::digest() const
{
    muzaiten::native::Sha256Hasher hash;
    const auto feed = [&hash](std::string_view bytes) {
        const std::string lenStr = std::to_string(bytes.size());
        hash.update(lenStr);
        hash.update(":");
        hash.update(bytes);
        hash.update(";");
    };
    feed("muzaiten.scrobble.route.v1");
    feed("lastfm");
    feed(apiEndpoint);
    feed(apiKey);
    feed(sharedSecret);
    feed(sessionKey);
    feed(historyPath);
    feed(deliveryPath.file.path());
    feed(deliveryPath.generation);
    feed(deliveryPath.legacyBridge ? "1" : "0");
    return hash.finalizeHex();
}

LastFmScrobbler::RouteKey LastFmScrobbler::currentRoute() const
{
    return {m_apiEndpoint, m_apiKey, m_sharedSecret, m_sessionKey, m_historyPath, m_deliveryPath};
}

bool LastFmScrobbler::matchesPausedRoute(const std::string &trimmedKey, const std::string &trimmedSecret,
                                         const std::string &trimmedSession, const StoreFile &history,
                                         const ScrobbleDeliveryPath &delivery) const
{
    if (!m_inFlightScrobble) {
        return false;
    }
    const RouteKey &route = m_inFlightScrobble->route;
    return route.apiEndpoint == m_apiEndpoint
        && route.historyPath == history.path()
        && route.deliveryPath == delivery
        && (trimmedKey.empty() || route.apiKey == trimmedKey)
        && (trimmedSecret.empty() || route.sharedSecret == trimmedSecret)
        && (trimmedSession.empty() || route.sessionKey == trimmedSession);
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
    scheduleAckRetry(*inFlight);
    reportAckFailure(*inFlight);
}

void LastFmScrobbler::scheduleAckRetry(InFlightScrobble &inFlight)
{
    if (m_pendingAckRetryTimer.isActive()) {
        return;
    }
    m_pendingAckRetryTimer.start(inFlight.ackRetryDelayMs);
    inFlight.ackRetryDelayMs = std::min(inFlight.ackRetryDelayMs * 2, maxAckRetryDelayMs);
}

void LastFmScrobbler::reportAckFailure(InFlightScrobble &inFlight)
{
    if (inFlight.ackFailureReported) {
        return;
    }
    inFlight.ackFailureReported = true;
    submissionFailed("Could not save scrobble delivery");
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
    } else {
        scheduleAckRetry(*m_inFlightScrobble);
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
        submissionFailed("Could not save scrobble delivery");
        return false;
    }
    if (!*loaded) {
        return true;
    }
    const auto currentEpoch = m_history.queueEpoch(ListenHistoryStore::LastFm);
    if (!currentEpoch) {
        submissionFailed("Could not save scrobble delivery");
        return false;
    }
    ScrobblePendingAck ack = **loaded;
    if (ack.isEmpty() || ack.routeDigest != currentRoute().digest() || ack.queueEpoch != *currentEpoch) {
        if (!m_history.clearPendingAck(ListenHistoryStore::LastFm)) {
            submissionFailed("Could not save scrobble delivery");
            return false;
        }
        return true;
    }
    if (!canUpload()) {
        return false;
    }
    bool staleEpoch = false;
    auto settlePart = [&](std::vector<std::string> &remaining, int &settledTotal) -> bool {
        if (remaining.empty()) {
            return true;
        }
        int settledNow = 0;
        std::vector<std::string> unsettled = remaining;
        if (!m_history.ensureOpen()) {
            submissionFailed("Could not save scrobble delivery");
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
                scheduleAckRetry(*m_inFlightScrobble);
                m_inFlightScrobble->ackFailureReported = true;
            }
            submissionFailed("Could not save scrobble delivery");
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
                submissionFailed("Could not save scrobble delivery");
                return false;
            }
            return canUpload();
        }
        return false;
    }
    const int totalAccepted = ack.settledAcceptedCount;
    const int totalSkipped = ack.settledSkippedCount;
    if (!m_history.clearPendingAck(ListenHistoryStore::LastFm)) {
        submissionFailed("Could not save scrobble delivery");
        return false;
    }
    if (totalAccepted > 0 || totalSkipped > 0) {
        backlogProcessed(totalAccepted, totalSkipped,
                         m_history.pendingCount(ListenHistoryStore::LastFm));
    }
    return canUpload();
}

void LastFmScrobbler::applyConfiguration(ScrobblePermit permit, bool enabled, bool uploadAllowed,
                                         const std::string &apiKey, const std::string &sharedSecret,
                                         const std::string &sessionKey, const StoreFile &history,
                                         const ScrobbleDeliveryPath &delivery, bool updatePermit,
                                         bool preserveSameRouteInFlight, bool credentialPending)
{
    const std::string trimmedKey = muzaiten::native::trimUnicode(apiKey);
    const std::string trimmedSecret = muzaiten::native::trimUnicode(sharedSecret);
    const std::string trimmedSession = muzaiten::native::trimUnicode(sessionKey);
    const std::string &historyStr = history.path();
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
                                          const std::string &apiKey, const std::string &sharedSecret,
                                          const std::string &sessionKey, const StoreFile &history,
                                          const ScrobbleDeliveryPath &delivery, bool preserveSameRouteInFlight,
                                          bool credentialPending)
{
    applyConfiguration(std::move(permit), enabled, uploadAllowed, apiKey, sharedSecret, sessionKey,
                       history, delivery, /*updatePermit=*/true, preserveSameRouteInFlight, credentialPending);
}

void LastFmScrobbler::setApiEndpoint(std::string endpoint)
{
    if (m_apiEndpoint != endpoint) {
        m_inFlightScrobble.reset();
        m_scrobbleSubmissionInFlight = false;
    }
    m_apiEndpoint = std::move(endpoint);
}

void LastFmScrobbler::configure(bool enabled, bool uploadAllowed, const std::string &apiKey,
                                const std::string &sharedSecret, const std::string &sessionKey,
                                const StoreFile &history, const ScrobbleDeliveryPath &delivery)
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

void LastFmScrobbler::resumeTrack(const Track &track, std::int64_t elapsedMs, bool playing)
{
    (void)elapsedMs;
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
    if (!m_lastNowPlaying.isValid() || m_lastNowPlaying.elapsedMs() >= kNowPlayingResubmitMinMs) {
        submitNowPlaying(m_currentTrack);
    }
}

void LastFmScrobbler::startAuthentication(const std::string &apiKey, const std::string &sharedSecret,
                                          std::uint64_t attempt)
{
    cancelAuthentication();
    m_authAttempt = attempt;
    const std::string trimmedApiKey = muzaiten::native::trimUnicode(apiKey);
    const std::string trimmedSecret = muzaiten::native::trimUnicode(sharedSecret);
    if (trimmedApiKey.empty() || trimmedSecret.empty()) {
        authenticationFailed(m_authAttempt, "Last.fm API key and shared secret are required.");
        return;
    }

    m_authPollTimer.stop();
    m_authPollAttempts = 0;
    m_authRequestInFlight = false;
    m_pendingAuthToken.clear();
    m_pendingAuthApiKey = trimmedApiKey;
    m_pendingAuthSecret = trimmedSecret;

    LastFmApi::Params params;
    LastFmApi::addParam(params, "method", "auth.getToken");
    LastFmApi::addParam(params, "api_key", m_pendingAuthApiKey);
    postParams(std::move(params), RequestKind::AuthToken);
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
    if (m_authRequestInFlight || m_pendingAuthToken.empty()) {
        return;
    }
    if (m_authPollAttempts >= maxAuthPollAttempts) {
        cancelAuthentication();
        authenticationFailed(m_authAttempt, "Timed out waiting for Last.fm authorization. Try logging in again.");
        return;
    }

    ++m_authPollAttempts;
    m_authRequestInFlight = true;
    LastFmApi::Params params;
    LastFmApi::addParam(params, "method", "auth.getSession");
    LastFmApi::addParam(params, "api_key", m_pendingAuthApiKey);
    LastFmApi::addParam(params, "token", m_pendingAuthToken);
    postParams(std::move(params), RequestKind::AuthSession);
}

void LastFmScrobbler::uploadBacklog()
{
    if (!canUpload()) {
        return;
    }
    // Runs until a read shows that nothing waits, so an idle player sleeps.
    if (!m_retryTimer.isActive()) {
        m_retryTimer.start();
    }
    if (m_scrobbleSubmissionInFlight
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

    std::vector<LastFmApi::Scrobble> batch;
    std::vector<std::string> submittedIds;
    ScrobbleQueueEpoch submittedEpoch;
    int staleRetries = 0;
    while (batch.empty()) {
        if (!canUpload()) {
            return;
        }
        const auto batchRead = m_history.readUnsentBatch(ListenHistoryStore::LastFm, m_batchLimit);
        if (!batchRead || !canUpload()) {
            return;
        }
        if (batchRead->rows.empty()) {
            m_retryTimer.stop();
            return;
        }
        submittedEpoch = batchRead->epoch;
        const auto &rows = batchRead->rows;
        // Rows the service can never accept (no artist/title, or tracks under
        // the 30s scrobble minimum) are marked sent up front; left unsent at
        // the head of the queue they would block every valid listen forever.
        std::vector<std::string> skippedIds;
        for (const ScrobbleDeliveryStore::Listen &row : rows) {
            if (!LastFmApi::hasMinimumMetadata(row.track) || LastFmApi::isKnownTooShortToScrobble(row.track)) {
                skippedIds.push_back(row.id);
                continue;
            }
            batch.push_back(LastFmApi::scrobbleFromTrack(row.track, row.listenedAtSecs));
            submittedIds.push_back(row.id);
        }
        if (!skippedIds.empty()) {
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
        if (!batch.empty()) {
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
        if (skippedIds.empty() && batch.empty()) {
            return;
        }
    }
    if (!canUpload()) {
        return;
    }

    LastFmApi::Params params;
    LastFmApi::addParam(params, "method", "track.scrobble");
    LastFmApi::addParam(params, "api_key", m_apiKey);
    LastFmApi::addParam(params, "sk", m_sessionKey);
    for (std::size_t index = 0; index < batch.size(); ++index) {
        LastFmApi::addScrobbleParams(params, batch[index], static_cast<int>(index));
    }
    postParams(std::move(params), RequestKind::Scrobble, submittedIds, submittedEpoch);
}

void LastFmScrobbler::submitNowPlaying(const Track &track)
{
    if (!canUpload()) {
        return;
    }
    if (!LastFmApi::hasMinimumMetadata(track)) {
        muzaiten::native::logWarn("muzaiten.lastfm",
            "cannot submit Last.fm now-playing without tagged title and artist " + track.path);
        return;
    }
    if (LastFmApi::isKnownTooShortToScrobble(track)) {
        return;
    }

    LastFmApi::Params params;
    LastFmApi::addParam(params, "method", "track.updateNowPlaying");
    LastFmApi::addParam(params, "api_key", m_apiKey);
    LastFmApi::addParam(params, "sk", m_sessionKey);
    addCommonTrackParams(params, LastFmApi::scrobbleFromTrack(track, 0));
    if (postParams(std::move(params), RequestKind::NowPlaying)) {
        m_lastNowPlaying.start();
        m_announcedNowPlayingPath = track.path;
    }
}

void LastFmScrobbler::submitNowPlayingForTrackStart(const Track &track)
{
    if (!m_lastNowPlaying.isValid() || m_lastNowPlaying.elapsedMs() >= kTrackStartNowPlayingMinMs) {
        m_hasPendingTrackStartNowPlaying = false;
        m_trackStartNowPlayingTimer.stop();
        submitNowPlaying(track);
        return;
    }

    m_pendingTrackStartNowPlaying = track;
    m_hasPendingTrackStartNowPlaying = true;
    const std::int64_t delayMs = std::max<std::int64_t>(
        1, kTrackStartNowPlayingMinMs - m_lastNowPlaying.elapsedMs());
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

bool LastFmScrobbler::postParams(LastFmApi::Params params, RequestKind kind,
                                 const std::vector<std::string> &submittedIds,
                                 ScrobbleQueueEpoch submittedEpoch)
{
    const bool auth = kind == RequestKind::AuthToken || kind == RequestKind::AuthSession;
    const std::string &secret = auth ? m_pendingAuthSecret : m_sharedSecret;
    LastFmApi::addParam(params, "api_sig", LastFmApi::signature(params, secret));

    const std::string requestBody = LastFmApi::formBody(params);
    muzaiten::native::HttpRequest request;
    request.method = "POST";
    request.url = m_apiEndpoint;
    request.timeout = std::chrono::milliseconds(30000);
    request.redirectPolicy = muzaiten::native::RedirectPolicy::SameOrigin;
    request.headers.push_back({"Content-Type", "application/x-www-form-urlencoded; charset=UTF-8"});
    request.headers.push_back({"Accept", "application/xml"});
    if (!requestBody.empty()) {
        const auto *bytes = reinterpret_cast<const uint8_t *>(requestBody.data());
        request.body.assign(bytes, bytes + requestBody.size());
    }

    const ScrobblePermit permit = m_sessionPermit;
    const std::uint64_t generation = m_authGeneration;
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
                            const std::string_view body = httpResp.body.empty()
                                ? std::string_view{}
                                : std::string_view(reinterpret_cast<const char *>(httpResp.body.data()),
                                                   httpResp.body.size());
                            const LastFmApi::Response response = LastFmApi::parseXml(body);
                            const std::string errorString = httpResp.timedOut
                                ? std::string("timeout")
                                : std::to_string(httpResp.curlErrorCode);
                            const std::string statusText = status > 0 ? std::to_string(status) : std::string("network");
                            const std::string transportMessage = "Last.fm request failed (" + statusText + "): " + errorString;
                            const bool networkError = (!httpResp.ok()) && !response.parsed;
                            m_scrobbleSubmissionInFlight = false;
                            CompletedScrobbleOutcome outcome;
                            outcome.submittedIds = inFlight->submittedIds;
                            outcome.response = response;
                            outcome.networkError = networkError;
                            outcome.transportMessage = transportMessage;
                            if (response.parsed && response.ok) {
                                outcome.dailyLimitReached = classifyScrobbleDispositions(
                                    inFlight->submittedIds, response,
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
                                            RequestKind kind, const std::vector<std::string> &submittedIds)
{
    const int status = httpResponse.statusCode;
    const std::string_view body = httpResponse.body.empty()
        ? std::string_view{}
        : std::string_view(reinterpret_cast<const char *>(httpResponse.body.data()),
                           httpResponse.body.size());
    const LastFmApi::Response response = LastFmApi::parseXml(body);
    const std::string errorString = httpResponse.timedOut
        ? std::string("timeout")
        : std::to_string(httpResponse.curlErrorCode);
    const std::string statusText = status > 0 ? std::to_string(status) : std::string("network");
    const std::string transportMessage = "Last.fm request failed (" + statusText + "): " + errorString;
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
    if (!response.parsed || !response.ok || response.token.empty()) {
        authenticationFailed(m_authAttempt, responseErrorText(response, "Last.fm could not create an authentication token."));
        return;
    }

    m_pendingAuthToken = response.token;
    const std::string authUrl = std::string(authRootUrl)
        + "?api_key=" + muzaiten::native::urlEncodeComponent(m_pendingAuthApiKey)
        + "&token=" + muzaiten::native::urlEncodeComponent(m_pendingAuthToken);
    authenticationUrlReady(m_authAttempt, authUrl);

    // Poll auth.getSession until the user authorizes in the browser, so the
    // session is picked up automatically with no further interaction.
    m_authPollAttempts = 0;
    m_authPollTimer.start();
}

void LastFmScrobbler::handleAuthSessionResponse(const LastFmApi::Response &response)
{
    m_authRequestInFlight = false;

    if (response.parsed && response.ok && !response.sessionKey.empty()) {
        const std::string sessionName = (response.sessionName.find(response.sessionKey) != std::string::npos)
            ? std::string() : response.sessionName;
        const std::string sessionKey = response.sessionKey;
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
        authenticationFailed(m_authAttempt, "Last.fm authorization expired before it completed. Try logging in again.");
        return;
    }
    if (response.parsed && !response.ok) {
        cancelAuthentication();
        authenticationFailed(m_authAttempt, responseErrorText(response, "Last.fm authentication did not complete."));
        return;
    }

    // Unparsed/network errors are transient; let the poll timer try again.
}

void LastFmScrobbler::handleNowPlayingResponse(const LastFmApi::Response &response, const std::string &transportMessage)
{
    if (response.parsed && response.ok) {
        return;
    }

    const LastFmApi::FailureAction action = LastFmApi::scrobbleFailureAction(response, !response.parsed);
    if (action == LastFmApi::FailureAction::Reauthenticate) {
        disableScrobbling("Last.fm session was rejected. Re-authenticate Last.fm scrobbling.");
        return;
    }
    if (action == LastFmApi::FailureAction::Disable) {
        disableScrobbling(responseErrorText(response, transportMessage));
        return;
    }

    const std::string message = responseErrorText(response, transportMessage);
    muzaiten::native::logWarn("muzaiten.lastfm", message);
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
        const int submitted = static_cast<int>(outcome.submittedIds.size());
        m_batchLimit = std::min(std::max(m_batchLimit, submitted * 2), maxScrobblesPerBatch);
        m_droppedInARow = 0;
        const bool hasWork = !outcome.remainingAcceptedIds.empty()
            || !outcome.remainingSkippedIds.empty()
            || outcome.settledAcceptedCount > 0
            || outcome.settledSkippedCount > 0;
        if (hasWork) {
            bool staleEpoch = false;
            auto settlePart = [&](std::vector<std::string> &remaining, int &settledTotal) -> bool {
                if (remaining.empty()) {
                    return true;
                }
                int settledNow = 0;
                std::vector<std::string> unsettled = remaining;
                if (!m_history.ensureOpen()) {
                    const PendingAckWriteResult saved =
                        persistPendingAck(inFlight->route, inFlight->queueEpoch, outcome);
                    if (saved == PendingAckWriteResult::StaleEpoch) {
                        staleEpoch = true;
                        return false;
                    }
                    inFlight->ackPersisted = (saved == PendingAckWriteResult::Saved);
                    if (!inFlight->ackPersisted) {
                        scheduleAckRetry(*inFlight);
                    }
                    reportAckFailure(*inFlight);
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
                    if (!inFlight->ackPersisted) {
                        scheduleAckRetry(*inFlight);
                    }
                    reportAckFailure(*inFlight);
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
                submissionFailed("Could not save scrobble delivery");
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
                submissionFailed("Could not save scrobble delivery");
                return;
            }
            if (m_inFlightScrobble == inFlight) {
                m_inFlightScrobble.reset();
            }
        }
        if (outcome.dailyLimitReached) {
            waitForDailyLimit();
            return;
        }
        if (canUpload() && m_retryTimer.interval() != retryIntervalMs) {
            m_retryTimer.start(retryIntervalMs);
        }
        // Keep draining until the backlog is empty.
        uploadBacklog();
        return;
    }

    const LastFmApi::FailureAction action = LastFmApi::scrobbleFailureAction(outcome.response, outcome.networkError);
    const std::string message = responseErrorText(outcome.response, outcome.transportMessage);
    muzaiten::native::logWarn("muzaiten.lastfm", message);

    if (action == LastFmApi::FailureAction::DropSubmitted) {
        if (outcome.submittedIds.size() > 1) {
            m_batchLimit = static_cast<int>(outcome.submittedIds.size() / 2);
            if (m_inFlightScrobble == inFlight) {
                m_inFlightScrobble.reset();
            }
            uploadBacklog();
            return;
        }
        int droppedCount = 0;
        if (!outcome.submittedIds.empty()) {
            std::vector<std::string> remainingIds = outcome.submittedIds;
            const DeliverySettlement dropped = m_history.ensureOpen()
                ? m_history.settleDelivered(ListenHistoryStore::LastFm, outcome.submittedIds,
                                            &droppedCount, &remainingIds, inFlight->queueEpoch)
                : DeliverySettlement::Failed;
            if (dropped == DeliverySettlement::Failed) {
                outcome.submittedIds = std::move(remainingIds);
                submissionFailed("Could not save scrobble delivery");
                return;
            }
            outcome.submittedIds.clear();
        }
        if (m_inFlightScrobble == inFlight) {
            m_inFlightScrobble.reset();
        }
        if (droppedCount > 0) {
            backlogProcessed(0, droppedCount, m_history.pendingCount(ListenHistoryStore::LastFm));
        }
        submissionFailed(message);
        // If Last.fm refuses everything, the backlog must not vanish at the
        // speed of the connection.
        if (++m_droppedInARow < maxDroppedInARow) {
            uploadBacklog();
        }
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
        disableScrobbling("Last.fm session was rejected. Re-authenticate Last.fm scrobbling.");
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
                                             const std::string &transportMessage,
                                             const std::vector<std::string> &submittedIds)
{
    if (response.parsed && response.ok) {
        if (m_history.ensureOpen()) {
            std::vector<std::string> acceptedIds;
            std::vector<std::string> skippedIds;
            const bool dailyLimitReached =
                classifyScrobbleDispositions(submittedIds, response, acceptedIds, skippedIds);
            int acceptedSettled = 0;
            int skippedSettled = 0;
            if ((!acceptedIds.empty()
                 && m_history.settleDelivered(ListenHistoryStore::LastFm, acceptedIds, &acceptedSettled)
                     == DeliverySettlement::Failed)
                || (!skippedIds.empty()
                    && m_history.settleDelivered(ListenHistoryStore::LastFm, skippedIds, &skippedSettled)
                        == DeliverySettlement::Failed)) {
                submissionFailed("Could not save scrobble delivery");
                return;
            }
            if (acceptedSettled > 0 || skippedSettled > 0) {
                backlogProcessed(acceptedSettled, skippedSettled,
                                 m_history.pendingCount(ListenHistoryStore::LastFm));
            }
            if (dailyLimitReached) {
                waitForDailyLimit();
                return;
            }
        }
        // Keep draining until the backlog is empty.
        uploadBacklog();
        return;
    }

    const LastFmApi::FailureAction action = LastFmApi::scrobbleFailureAction(response, networkError);
    const std::string message = responseErrorText(response, transportMessage);
    muzaiten::native::logWarn("muzaiten.lastfm", message);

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
        disableScrobbling("Last.fm session was rejected. Re-authenticate Last.fm scrobbling.");
        return;
    case LastFmApi::FailureAction::Disable:
        disableScrobbling(message);
        return;
    case LastFmApi::FailureAction::Ignore:
        return;
    }
}

void LastFmScrobbler::waitForDailyLimit()
{
    if (canUpload()) {
        m_retryTimer.start(dailyLimitRetryIntervalMs);
    }
    submissionFailed("Last.fm's daily scrobble limit is reached. The remaining scrobbles stay pending.");
}

void LastFmScrobbler::disableScrobbling(const std::string &message)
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
    return !m_apiKey.empty() && !m_sharedSecret.empty() && !m_sessionKey.empty();
}
