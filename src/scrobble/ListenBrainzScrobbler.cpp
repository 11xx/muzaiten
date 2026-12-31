#include "scrobble/ListenBrainzScrobbler.h"

#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Log.h"
#include "native/Utf8.h"
#include "scrobble/ListenBrainzUrl.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <string>
#include <string_view>
#include <vector>

namespace {
constexpr int maxListensPerImport = 99;
// The longest wait between two tries to save an accepted delivery locally.
constexpr int maxAckRetryDelayMs = 60000;
constexpr int maxConsecutiveSubmissionFailures = 3;
constexpr int retryIntervalMs = 60 * 1000;
// Listens refused one after another before the drain waits for the next retry.
constexpr int maxRefusedInARow = 3;
// Every read passes over the refused listens, so their number is bounded. A
// refusal beyond it stays at the head of the queue until one of them is taken.
constexpr std::size_t maxRefusedIds = 200;
// The longest time in which every refused listen gets one more turn.
constexpr int maxRefusedRetryMs = 60 * 60 * 1000;
// Minimum milliseconds between "playing_now" resubmissions on play/resume, to
// prevent play-pause spam from flooding ListenBrainz with update requests.
constexpr std::int64_t kPlayingNowResubmitMinMs = 30 * 1000;
// Minimum milliseconds between eager "playing_now" updates for new track starts.
// Rapid skips are coalesced so only the latest selected track is submitted.
constexpr std::int64_t kTrackStartPlayingNowMinMs = 10 * 1000;

std::string trackTitle(const Track &track)
{
    std::string title = muzaiten::native::trimUnicode(
        track.persistedDisplayFields(Track::Destination::Private).title);
    return title.empty() ? track.filename : title;
}

std::string artistName(const Track &track)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    std::string artist = muzaiten::native::trimUnicode(display.artistName);
    return artist.empty() ? muzaiten::native::trimUnicode(display.albumArtistName) : artist;
}

void addStringIfPresent(muzaiten::native::Json &object, std::string_view key, std::string_view value)
{
    std::string trimmed = muzaiten::native::trimUnicode(value);
    if (!trimmed.empty()) {
        object[std::string(key)] = std::move(trimmed);
    }
}

bool isMusicBrainzId(std::string_view text) noexcept
{
    constexpr std::size_t length = 36;
    if (text.size() != length) return false;
    for (std::size_t i = 0; i < length; ++i) {
        const char ch = text[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (ch != '-') return false;
        } else if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F'))) {
            return false;
        }
    }
    return true;
}

// The MusicBrainz IDs in one tag value. Tag formats without lists join several
// IDs with a separator. The server refuses a whole submission for one malformed
// ID, and a listen is complete without them, so other text is left out.
std::vector<std::string> musicBrainzIds(std::string_view value)
{
    constexpr std::string_view separators("/;,|+& \t\r\n\0", 11);
    std::vector<std::string> ids;
    while (!value.empty()) {
        const std::size_t end = value.find_first_of(separators);
        const std::string_view candidate = value.substr(0, end);
        if (isMusicBrainzId(candidate) && std::ranges::find(ids, candidate) == ids.end()) {
            ids.emplace_back(candidate);
        }
        if (end == std::string_view::npos) break;
        value.remove_prefix(end + 1);
    }
    return ids;
}

void addMusicBrainzId(muzaiten::native::Json &object, std::string_view key, std::string_view value)
{
    if (auto ids = musicBrainzIds(value); !ids.empty()) {
        object[std::string(key)] = std::move(ids.front());
    }
}

void addMusicBrainzIds(muzaiten::native::Json &object, std::string_view key, std::string_view value)
{
    muzaiten::native::Json array = muzaiten::native::Json::array();
    for (std::string &id : musicBrainzIds(value)) {
        array.push_back(std::move(id));
    }
    if (!array.empty()) {
        object[std::string(key)] = std::move(array);
    }
}

bool parsePositiveInt64(std::string_view text, std::int64_t &out) noexcept
{
    const std::string_view trimmed = muzaiten::native::trim(text);
    if (trimmed.empty()) return false;
    std::int64_t value = 0;
    const auto [ptr, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
    if (ec != std::errc{} || ptr != trimmed.data() + trimmed.size() || value <= 0) {
        return false;
    }
    out = value;
    return true;
}

// The server read the submission and objected to its content. Other client
// errors are about the address or the account and affect every listen alike.
bool refusesContent(int status) noexcept
{
    return status == 400 || status == 413 || status == 422;
}

} // namespace

ListenBrainzScrobbler::ListenBrainzScrobbler(muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent())
    , m_retryTimer(*m_loop)
    , m_pendingAckRetryTimer(*m_loop)
    , m_trackStartPlayingNowTimer(*m_loop)
    , m_batchLimit(maxListensPerImport)
{
    m_retryTimer.setInterval(retryIntervalMs);
    m_pendingAckRetryTimer.setSingleShot(true);
    m_trackStartPlayingNowTimer.setSingleShot(true);
    m_retryTimer.onTimeout([this]() {
        // A rate limit stretches the interval once, not for later retries.
        if (m_retryTimer.interval() != retryIntervalMs) {
            m_retryTimer.start(retryIntervalMs);
        }
        drainBacklog(/*retryRefused=*/false);
    });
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

std::string ListenBrainzScrobbler::RouteKey::digest() const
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
    feed("listenbrainz");
    feed(destinationId);
    feed(apiRoot);
    feed(token);
    feed(historyPath);
    feed(deliveryPath.file.path());
    feed(deliveryPath.generation);
    feed(deliveryPath.legacyBridge ? "1" : "0");
    return hash.finalizeHex();
}

ListenBrainzScrobbler::RouteKey ListenBrainzScrobbler::currentRoute() const
{
    return {m_destinationId, m_apiRoot, m_token, m_historyPath, m_deliveryPath};
}

bool ListenBrainzScrobbler::matchesPausedRoute(const std::string &destinationId, const std::string &apiRoot,
                                               const std::string &trimmedToken, const StoreFile &history,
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
        && (trimmedToken.empty() || route.token == trimmedToken);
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
    scheduleAckRetry(*inFlight);
    reportAckFailure(*inFlight);
}

void ListenBrainzScrobbler::scheduleAckRetry(InFlightListen &inFlight)
{
    if (m_pendingAckRetryTimer.isActive()) {
        return;
    }
    m_pendingAckRetryTimer.start(inFlight.ackRetryDelayMs);
    inFlight.ackRetryDelayMs = std::min(inFlight.ackRetryDelayMs * 2, maxAckRetryDelayMs);
}

void ListenBrainzScrobbler::reportAckFailure(InFlightListen &inFlight)
{
    if (inFlight.ackFailureReported) {
        return;
    }
    inFlight.ackFailureReported = true;
    submissionFailed(m_destinationId, "Could not save scrobble delivery");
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
    } else {
        scheduleAckRetry(*m_inFlightListen);
    }
}

bool ListenBrainzScrobbler::clearDurablePendingAck()
{
    if (!m_destinationId.empty()) {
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
        submissionFailed(m_destinationId, "Could not save scrobble delivery");
        return false;
    }
    if (!*loaded) {
        return true;
    }
    const auto currentEpoch = m_history.queueEpoch(m_destinationId);
    if (!currentEpoch) {
        submissionFailed(m_destinationId, "Could not save scrobble delivery");
        return false;
    }
    ScrobblePendingAck ack = **loaded;
    if (ack.isEmpty() || ack.routeDigest != currentRoute().digest() || ack.queueEpoch != *currentEpoch) {
        if (!m_history.clearPendingAck(m_destinationId)) {
            submissionFailed(m_destinationId, "Could not save scrobble delivery");
            return false;
        }
        return true;
    }
    if (!canUpload()) {
        return false;
    }
    if (!ack.acceptedIds.empty()) {
        int settledNow = 0;
        std::vector<std::string> remainingIds = ack.acceptedIds;
        if (!m_history.ensureOpen()) {
            submissionFailed(m_destinationId, "Could not save scrobble delivery");
            return false;
        }
        const DeliverySettlement settled = m_history.settleDelivered(
            m_destinationId, ack.acceptedIds, &settledNow, &remainingIds, ack.queueEpoch);
        if (settled == DeliverySettlement::StaleEpoch) {
            if (!m_history.clearPendingAck(m_destinationId)) {
                submissionFailed(m_destinationId, "Could not save scrobble delivery");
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
                    submissionFailed(m_destinationId, "Could not save scrobble delivery");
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
                scheduleAckRetry(*m_inFlightListen);
                m_inFlightListen->ackFailureReported = true;
            }
            submissionFailed(m_destinationId, "Could not save scrobble delivery");
            return false;
        }
        ack.settledAcceptedCount += settledNow;
        ack.acceptedIds.clear();
    }
    const int totalSettled = ack.settledAcceptedCount;
    if (!m_history.clearPendingAck(m_destinationId)) {
        submissionFailed(m_destinationId, "Could not save scrobble delivery");
        return false;
    }
    if (totalSettled > 0) {
        backlogProcessed(m_destinationId, totalSettled, 0,
                         m_history.pendingCount(m_destinationId));
    }
    return canUpload();
}

void ListenBrainzScrobbler::applyConfiguration(ScrobblePermit permit, const std::string &destinationId,
                                               const std::string &displayName, const std::string &apiRoot,
                                               bool enabled, bool uploadAllowed, const std::string &token,
                                               const StoreFile &history, const ScrobbleDeliveryPath &delivery,
                                               bool updatePermit, bool preserveSameRouteInFlight,
                                               bool credentialPending)
{
    const std::string trimmedToken = muzaiten::native::trimUnicode(token);
    const std::string &historyStr = history.path();
    const RouteKey newRoute{destinationId, apiRoot, trimmedToken, historyStr, delivery};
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

    if (currentRoute() != newRoute) {
        m_rateLimit = muzaiten::native::Deadline(0);
    }
    m_destinationId = destinationId;
    m_displayName = displayName;
    m_apiRoot = apiRoot;
    m_enabled = enabled;
    m_uploadAllowed = uploadAllowed;
    m_token = trimmedToken;
    m_historyPath = historyStr;
    m_deliveryPath = delivery;
    m_consecutiveFailures = 0;
    m_batchLimit = maxListensPerImport;
    m_refusedInARow = 0;
    m_refusedIds.clear();
    m_refusedRetryMs = retryIntervalMs;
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

    m_retryTimer.start(m_rateLimit.hasExpired()
        ? retryIntervalMs : static_cast<int>(m_rateLimit.remainingTimeMs()) + 10);
    if (m_inFlightListen && m_inFlightListen->completed.has_value()) {
        settleCompletedListen();
        return;
    }
    uploadBacklog();
}

void ListenBrainzScrobbler::configureWithPermit(ScrobblePermit permit, const std::string &destinationId,
                                                const std::string &displayName, const std::string &apiRoot,
                                                bool enabled, bool uploadAllowed, const std::string &token,
                                                const StoreFile &history, const ScrobbleDeliveryPath &delivery,
                                                bool preserveSameRouteInFlight, bool credentialPending)
{
    applyConfiguration(std::move(permit), destinationId, displayName, apiRoot, enabled, uploadAllowed, token,
                       history, delivery, /*updatePermit=*/true, preserveSameRouteInFlight, credentialPending);
}

void ListenBrainzScrobbler::configure(const std::string &destinationId, const std::string &displayName,
                                      const std::string &apiRoot, bool enabled, bool uploadAllowed,
                                      const std::string &token, const StoreFile &history,
                                      const ScrobbleDeliveryPath &delivery)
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

void ListenBrainzScrobbler::resumeTrack(const Track &track, std::int64_t elapsedMs, bool playing)
{
    (void)elapsedMs;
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
    if (!m_lastPlayingNow.isValid() || m_lastPlayingNow.elapsedMs() >= kPlayingNowResubmitMinMs) {
        submitPlayingNow(m_currentTrack);
    }
}

void ListenBrainzScrobbler::uploadBacklog()
{
    drainBacklog(/*retryRefused=*/true);
}

void ListenBrainzScrobbler::drainBacklog(bool retryRefused)
{
    if (!canUpload()) {
        return;
    }
    // Runs until a read shows that nothing waits, so an idle player sleeps.
    if (!m_retryTimer.isActive()) {
        m_retryTimer.start();
    }
    if (m_listenSubmissionInFlight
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
    if (!settlePersistedAck() || !m_rateLimit.hasExpired()) {
        return;
    }
    // The wait for a refused listen does not stretch the retry of other ones.
    if (m_retryTimer.interval() != retryIntervalMs) {
        m_retryTimer.start(retryIntervalMs);
    }

    using muzaiten::native::Json;
    Json listens = Json::array();
    std::vector<std::string> submittedIds;
    ScrobbleQueueEpoch submittedEpoch;
    int staleRetries = 0;
    while (listens.empty()) {
        if (!canUpload()) {
            return;
        }
        // Refused listens stay in the queue, so read past them.
        const auto batchRead = m_history.readUnsentBatch(
            m_destinationId, m_batchLimit + static_cast<int>(m_refusedIds.size()));
        if (!batchRead || !canUpload()) {
            return;
        }
        if (batchRead->rows.empty()) {
            m_retryTimer.stop();
            return;
        }
        submittedEpoch = batchRead->epoch;
        if (m_refusedEpoch != submittedEpoch) {
            // A cleared or requeued backlog starts without old refusals.
            m_refusedIds.clear();
            m_refusedEpoch = submittedEpoch;
        }
        const auto &rows = batchRead->rows;
        // A refused listen whose turn has come goes alone and before the others,
        // so new arrivals cannot keep it waiting.
        if (!m_refusedIds.empty() && m_refusedRetryAt.hasExpired()) {
            const auto due = std::ranges::find_if(m_refusedIds, [&](const std::string &id) {
                return std::ranges::contains(rows, id, &ScrobbleDeliveryStore::Listen::id);
            });
            if (due != m_refusedIds.end()) {
                const auto &row = *std::ranges::find(rows, *due, &ScrobbleDeliveryStore::Listen::id);
                listens.push_back(listenObject(row.track, row.listenedAtSecs));
                submittedIds.push_back(row.id);
            }
        }
        const bool taken = !listens.empty();
        // Rows the service can never accept (no artist/title) are marked sent
        // up front; left unsent at the head of the queue they would block
        // every valid listen behind them forever.
        std::vector<std::string> skippedIds;
        for (const ScrobbleDeliveryStore::Listen &row : rows) {
            if (taken || static_cast<int>(submittedIds.size()) >= m_batchLimit) {
                break;
            }
            if (std::ranges::contains(m_refusedIds, row.id)) {
                continue;
            }
            if (!hasMinimumMetadata(row.track, /*warn=*/false)) {
                skippedIds.push_back(row.id);
                continue;
            }
            listens.push_back(listenObject(row.track, row.listenedAtSecs));
            submittedIds.push_back(row.id);
        }
        if (!skippedIds.empty()) {
            int skippedSettled = 0;
            const auto skippedOutcome = m_history.settleDelivered(
                m_destinationId, skippedIds, &skippedSettled, nullptr, submittedEpoch);
            if (skippedSettled > 0) {
                backlogProcessed(m_destinationId, 0, skippedSettled, m_history.pendingCount(m_destinationId));
            }
            if (skippedOutcome == DeliverySettlement::StaleEpoch) {
                listens = Json::array();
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
        if (!listens.empty()) {
            const auto latestEpoch = m_history.queueEpoch(m_destinationId);
            if (!latestEpoch) {
                return;
            }
            if (*latestEpoch != submittedEpoch) {
                listens = Json::array();
                submittedIds.clear();
                if (++staleRetries >= 6) return;
                continue;
            }
        }
        if (skippedIds.empty() && listens.empty()) {
            if (m_refusedIds.empty()) {
                m_retryTimer.stop();
                return;
            }
            if (!retryRefused) {
                // Only refused listens are left. They wait for their own retry.
                m_retryTimer.start(static_cast<int>(std::max<std::int64_t>(m_refusedRetryAt.remainingTimeMs(), 0)) + 10);
                return;
            }
            retryRefused = false;
            m_refusedIds.clear();
        }
    }
    if (!canUpload()) {
        return;
    }

    Json body{
        {"listen_type", "import"},
        {"payload", std::move(listens)},
    };
    submitPayload(body, SubmissionKind::Listen, submittedIds, submittedEpoch);
}

void ListenBrainzScrobbler::validateToken(const std::string &destinationId, std::uint64_t requestId,
                                          const std::string &apiRoot, const std::string &token,
                                          ScrobblePermit permit)
{
    if (!scrobbleCurrent(permit)) return;
    muzaiten::native::HttpRequest request;
    request.method = "GET";
    request.url = ListenBrainzUrl::validateTokenUrl(apiRoot);
    request.timeout = std::chrono::milliseconds(30000);
    request.redirectPolicy = muzaiten::native::RedirectPolicy::SameOrigin;
    request.headers.push_back({"Accept", "application/json"});
    request.headers.push_back({"Authorization", "Token " + muzaiten::native::trimUnicode(token)});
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
                        const auto parsed = resp.body.empty()
                            ? std::expected<muzaiten::native::Json, std::string>(muzaiten::native::Json::object())
                            : muzaiten::native::parseJson(std::string_view(
                                reinterpret_cast<const char *>(resp.body.data()), resp.body.size()));
                        const muzaiten::native::Json body = (parsed && parsed->is_object())
                            ? *parsed : muzaiten::native::Json::object();
                        const std::string errCode = resp.timedOut
                            ? std::string("timeout")
                            : std::to_string(resp.curlErrorCode);
                        auto result = testResult(status, errCode, body);
                        if (!token.empty() && result.userName.find(token) != std::string::npos) {
                            result.userName.clear();
                        }
                        tokenValidated(destinationId, requestId, result);
                    });
            });
    });
    if (httpReqId == 0) return;
}

ScrobbleTestResult ListenBrainzScrobbler::testResult(int status, const std::string &errorString,
                                                     const muzaiten::native::Json &body)
{
    ScrobbleTestResult result;
    // No HTTP status means no answer: the connection failed, timed out, or was
    // closed before the service said anything. The token was never judged.
    if (status <= 0) {
        result.error = "Could not reach the server: " + errorString;
        return result;
    }
    if (status == 200 && muzaiten::native::getBool(body, "valid", false)) {
        result.outcome = ScrobbleTestResult::Outcome::Accepted;
        result.userName = muzaiten::native::getString(body, "user_name");
        return result;
    }
    if (status == 200 || status == 401 || status == 403) {
        result.outcome = ScrobbleTestResult::Outcome::Rejected;
        return result;
    }
    // The service answered, but not about the token: a 500 or a proxy's error
    // page says nothing about the credentials either.
    result.error = "The server answered " + std::to_string(status) + ".";
    return result;
}

void ListenBrainzScrobbler::submitPlayingNow(const Track &track)
{
    if (!canUpload() || !m_rateLimit.hasExpired() || !hasMinimumMetadata(track)) {
        return;
    }

    using muzaiten::native::Json;
    Json payload = Json::array({Json{{"track_metadata", metadataObject(track)}}});
    Json body{
        {"listen_type", "playing_now"},
        {"payload", std::move(payload)},
    };
    if (submitPayload(body, SubmissionKind::PlayingNow)) {
        m_lastPlayingNow.start();
        m_announcedPlayingNowPath = track.path;
    }
}

void ListenBrainzScrobbler::submitPlayingNowForTrackStart(const Track &track)
{
    if (!m_lastPlayingNow.isValid() || m_lastPlayingNow.elapsedMs() >= kTrackStartPlayingNowMinMs) {
        m_hasPendingTrackStartPlayingNow = false;
        m_trackStartPlayingNowTimer.stop();
        submitPlayingNow(track);
        return;
    }

    m_pendingTrackStartPlayingNow = track;
    m_hasPendingTrackStartPlayingNow = true;
    const std::int64_t delayMs = std::max<std::int64_t>(
        1, kTrackStartPlayingNowMinMs - m_lastPlayingNow.elapsedMs());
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

bool ListenBrainzScrobbler::submitPayload(const muzaiten::native::Json &payload, SubmissionKind kind,
                                          const std::vector<std::string> &submittedIds,
                                          ScrobbleQueueEpoch submittedEpoch)
{
    const std::string body = muzaiten::native::dumpJson(payload);

    muzaiten::native::HttpRequest request;
    request.method = "POST";
    request.url = ListenBrainzUrl::submitListensUrl(m_apiRoot);
    request.timeout = std::chrono::milliseconds(30000);
    request.redirectPolicy = muzaiten::native::RedirectPolicy::SameOrigin;
    request.headers.push_back({"Content-Type", "application/json"});
    request.headers.push_back({"Accept", "application/json"});
    request.headers.push_back({"Authorization", "Token " + m_token});
    if (!body.empty()) {
        const auto *bytes = reinterpret_cast<const uint8_t *>(body.data());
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
                                std::int64_t resetInSecs = 0;
                                if (parsePositiveInt64(*resetHeader, resetInSecs)) {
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

muzaiten::native::Json ListenBrainzScrobbler::listenObject(const Track &track, std::int64_t listenedAt) const
{
    return muzaiten::native::Json{
        {"listened_at", listenedAt},
        {"track_metadata", metadataObject(track)},
    };
}

muzaiten::native::Json ListenBrainzScrobbler::metadataObject(const Track &track) const
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    muzaiten::native::Json metadata{
        {"artist_name", artistName(track)},
        {"track_name", trackTitle(track)},
    };
    addStringIfPresent(metadata, "release_name", display.albumTitle);
    metadata["additional_info"] = additionalInfoObject(track);
    return metadata;
}

muzaiten::native::Json ListenBrainzScrobbler::additionalInfoObject(const Track &track) const
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    muzaiten::native::Json additionalInfo = muzaiten::native::Json::object();
    if (std::string trimmedArtist = muzaiten::native::trimUnicode(display.artistName); !trimmedArtist.empty()) {
        additionalInfo["artist_names"] = muzaiten::native::Json::array({std::move(trimmedArtist)});
    }
    addMusicBrainzIds(additionalInfo, "artist_mbids", track.musicBrainz.artistId);
    addMusicBrainzId(additionalInfo, "release_mbid", track.musicBrainz.releaseId);
    addMusicBrainzId(additionalInfo, "recording_mbid", track.musicBrainz.recordingId);
    addMusicBrainzId(additionalInfo, "track_mbid", track.musicBrainz.trackId);
    addMusicBrainzIds(additionalInfo, "work_mbids", track.musicBrainz.workId);
    if (track.trackNumber > 0) {
        additionalInfo["tracknumber"] = std::to_string(track.trackNumber);
    }
    if (display.durationMs > 0) {
        additionalInfo["duration_ms"] = display.durationMs;
    }
    additionalInfo["media_player"] = "muzaiten";
    additionalInfo["submission_client"] = "muzaiten";
    additionalInfo["submission_client_version"] = std::to_string(kPayloadSchemaVersion);
    return additionalInfo;
}

bool ListenBrainzScrobbler::hasMinimumMetadata(const Track &track, bool warn) const
{
    const bool ok = !trackTitle(track).empty() && !artistName(track).empty();
    if (!ok && warn) {
        muzaiten::native::logWarn("muzaiten.listenbrainz",
            m_displayName + " cannot submit track without title and artist " + track.path);
    }
    return ok;
}

bool ListenBrainzScrobbler::canUpload() const
{
    // Without a resolved API root there is nowhere to send, so an unconfigured
    // destination is inert rather than falling back to some default server.
    return scrobbleCurrent(m_sessionPermit) && m_enabled && m_uploadAllowed && !m_token.empty() && !m_apiRoot.empty();
}

void ListenBrainzScrobbler::settleCompletedListen()
{
    auto inFlight = m_inFlightListen;
    if (!inFlight || !inFlight->completed.has_value()) {
        return;
    }
    auto &outcome = *inFlight->completed;
    const int status = outcome.status;
    const std::string errorString = outcome.transportOk
        ? std::string("0")
        : std::to_string(outcome.transportErrorCode);
    const bool ok = outcome.transportOk && status >= 200 && status < 300;
    if (!ok) {
        const bool hasRateLimitResetIn = outcome.hasRateLimitResetIn;
        const std::int64_t rateLimitResetInSecs = outcome.rateLimitResetInSecs;
        if (m_inFlightListen == inFlight) {
            m_inFlightListen.reset();
        }
        const std::string statusText = status > 0 ? std::to_string(status) : std::string("network");
        const std::string message = m_displayName + " submission failed (" + statusText + "): " + errorString;
        muzaiten::native::logWarn("muzaiten.listenbrainz", message);
        if (status == 401 || status == 403) {
            disableScrobbling(m_displayName + " rejected its token. Scrobbling to it has been disabled.");
            return;
        }
        if (status == 429) {
            waitForRateLimit(hasRateLimitResetIn ? std::optional(rateLimitResetInSecs) : std::nullopt);
            return;
        }
        if (refusesContent(status)) {
            handleRefusedListens(outcome.submittedIds, status, inFlight->queueEpoch);
            return;
        }
        submissionFailed(m_destinationId, message);
        if (status >= 400 && status < 500) {
            ++m_consecutiveFailures;
            if (m_consecutiveFailures >= maxConsecutiveSubmissionFailures) {
                disableScrobbling(m_displayName + " submissions failed "
                                  + std::to_string(maxConsecutiveSubmissionFailures)
                                  + " times. Scrobbling to it has been disabled.");
            }
        }
        return;
    }

    m_consecutiveFailures = 0;
    m_refusedInARow = 0;
    m_batchLimit = std::min(m_batchLimit * 2, maxListensPerImport);
    if (std::erase_if(m_refusedIds, [&](const std::string &id) { return std::ranges::contains(outcome.submittedIds, id); }) > 0) {
        // The service takes what it refused before, so the next one need not wait.
        m_refusedRetryAt = muzaiten::native::Deadline(0);
    }
    if (!outcome.submittedIds.empty() || outcome.settledCount > 0) {
        if (!outcome.submittedIds.empty()) {
            int settledNow = 0;
            std::vector<std::string> remainingIds = outcome.submittedIds;
            const DeliverySettlement settled = m_history.ensureOpen()
                ? m_history.settleDelivered(m_destinationId, outcome.submittedIds, &settledNow,
                                            &remainingIds, inFlight->queueEpoch)
                : DeliverySettlement::Failed;
            if (settled == DeliverySettlement::StaleEpoch) {
                m_pendingAckRetryTimer.stop();
                if (m_inFlightListen == inFlight) {
                    m_inFlightListen.reset();
                }
                drainBacklog(/*retryRefused=*/false);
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
                    drainBacklog(/*retryRefused=*/false);
                    return;
                }
                inFlight->ackPersisted = (saved == PendingAckWriteResult::Saved);
                if (!inFlight->ackPersisted) {
                    scheduleAckRetry(*inFlight);
                }
                reportAckFailure(*inFlight);
                return;
            }
            outcome.settledCount += settledNow;
            outcome.submittedIds.clear();
        }
        const int totalSettled = outcome.settledCount;
        m_pendingAckRetryTimer.stop();
        if (!clearDurablePendingAck()) {
            submissionFailed(m_destinationId, "Could not save scrobble delivery");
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
        drainBacklog(/*retryRefused=*/false);
        return;
    }
    m_pendingAckRetryTimer.stop();
    if (!clearDurablePendingAck()) {
        submissionFailed(m_destinationId, "Could not save scrobble delivery");
        return;
    }
    if (m_inFlightListen == inFlight) {
        m_inFlightListen.reset();
    }
}

void ListenBrainzScrobbler::handleRefusedListens(const std::vector<std::string> &submittedIds, int status,
                                                 const ScrobbleQueueEpoch &epoch)
{
    if (const auto current = m_history.queueEpoch(m_destinationId); current && *current != epoch) {
        drainBacklog(/*retryRefused=*/false);
        return;
    }
    if (submittedIds.size() > 1) {
        m_batchLimit = static_cast<int>(submittedIds.size() / 2);
        drainBacklog(/*retryRefused=*/false);
        return;
    }
    if (submittedIds.empty()) return;
    const auto waitForTurn = [this] {
        m_refusedRetryAt = muzaiten::native::Deadline(
            std::max(retryIntervalMs, m_refusedRetryMs / static_cast<int>(m_refusedIds.size())));
    };
    if (const auto again = std::ranges::find(m_refusedIds, submittedIds.front()); again != m_refusedIds.end()) {
        // Its turn is over. The others are sent as if it had not been tried.
        std::rotate(again, again + 1, m_refusedIds.end());
        m_refusedRetryMs = std::min(m_refusedRetryMs * 2, maxRefusedRetryMs);
        waitForTurn();
        drainBacklog(/*retryRefused=*/false);
        return;
    }
    const bool held = m_refusedIds.size() < maxRefusedIds;
    if (held) {
        m_refusedIds.push_back(submittedIds.front());
        m_refusedEpoch = epoch;
        if (m_refusedIds.size() == 1) {
            m_refusedRetryMs = retryIntervalMs;
            waitForTurn();
        }
    }
    submissionFailed(m_destinationId, m_displayName + " refused one listen (" + std::to_string(status)
                                          + "). It stays pending.");
    // A server that refuses everything is asked again at the retry interval,
    // not once for every listen in the backlog.
    if (++m_refusedInARow < maxRefusedInARow && held) {
        drainBacklog(/*retryRefused=*/false);
    }
}

void ListenBrainzScrobbler::handleSubmissionFinished(const muzaiten::native::HttpResponse &response,
                                                     SubmissionKind kind, std::vector<std::string> submittedIds)
{
    const int status = response.statusCode;
    const std::string errorString = response.timedOut
        ? std::string("timeout")
        : std::to_string(response.curlErrorCode);
    if (kind == SubmissionKind::Listen) {
        m_listenSubmissionInFlight = false;
    }
    const bool ok = response.transportOk() && status >= 200 && status < 300;
    if (!ok) {
        const std::string statusText = status > 0 ? std::to_string(status) : std::string("network");
        const std::string message = m_displayName + " submission failed (" + statusText + "): " + errorString;
        muzaiten::native::logWarn("muzaiten.listenbrainz", message);
        if (status == 401 || status == 403) {
            disableScrobbling(m_displayName + " rejected its token. Scrobbling to it has been disabled.");
            return;
        }
        if (status == 429) {
            // Rate limited: back off for the window the server reports
            // (X-RateLimit-Reset-In, seconds) and don't count it as a failure.
            std::int64_t resetInSecs = 0;
            bool parsedResetIn = false;
            if (const auto resetHeader = response.header("X-RateLimit-Reset-In")) {
                parsedResetIn = parsePositiveInt64(*resetHeader, resetInSecs);
            }
            waitForRateLimit(parsedResetIn ? std::optional(resetInSecs) : std::nullopt);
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
                disableScrobbling(m_displayName + " submissions failed "
                                  + std::to_string(maxConsecutiveSubmissionFailures)
                                  + " times. Scrobbling to it has been disabled.");
            }
        }
        return;
    }

    m_consecutiveFailures = 0;
    if (kind == SubmissionKind::Listen && !submittedIds.empty() && m_history.isOpen()) {
        int settledCount = 0;
        if (m_history.settleDelivered(m_destinationId, submittedIds, &settledCount) == DeliverySettlement::Failed) {
            submissionFailed(m_destinationId, "Could not save scrobble delivery");
            return;
        }
        if (settledCount > 0) {
            backlogProcessed(m_destinationId, settledCount, 0, m_history.pendingCount(m_destinationId));
        }
        // Keep draining until the backlog is empty.
        uploadBacklog();
    }
}

void ListenBrainzScrobbler::waitForRateLimit(std::optional<std::int64_t> resetInSecs)
{
    constexpr std::int64_t maxWaitSecs = 86400;
    const int waitMs = resetInSecs
        ? static_cast<int>((std::min(*resetInSecs, maxWaitSecs) + 1) * 1000) : retryIntervalMs;
    m_rateLimit = muzaiten::native::Deadline(waitMs);
    // The timer must not fire just before the deadline.
    m_retryTimer.start(waitMs + 10);
}

void ListenBrainzScrobbler::disableScrobbling(const std::string &message)
{
    m_enabled = false;
    m_retryTimer.stop();
    disabledAfterFailures(m_destinationId, message);
}
