#include "player/PlayerCore.h"
#include "core/MediaRef.h"
#include "core/PlaybackTiming.h"
#include "native/EventLoop.h"
#include "extensions/PublicListingRoute.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Log.h"
#include "native/ScopeGuard.h"
#include "playback/PlaybackBackend.h"
#include "player/PlaybackSessionTracker.h"

#include <cassert>
#include <unordered_map>
#include <unordered_set>

#include <algorithm>
#include <chrono>
#include <iterator>
#include <limits>
#include <list>
#include <memory>
#include <utility>

namespace {
std::string toStd(const std::string &s) { return s; }

struct PlayerCoreGuard {
    PlayerCore *ptr = nullptr;
    muzaiten::native::AliveToken alive;
    explicit operator bool() const noexcept { return ptr != nullptr && alive.alive(); }
    PlayerCore *operator->() const noexcept { return ptr; }
};
constexpr std::int64_t kSourceExpiryMarginMs = 30000;
constexpr std::int64_t kServiceHandoffArmWindowMs = 8000;
constexpr std::int64_t kPreparedRefreshWindowMs = 16000;
constexpr std::int64_t kArmedRefreshLeadMs = 5000;
constexpr int kMaxPreparedRefreshes = 3;
Track queueOccurrence(Track track, const std::vector<Track> &queue)
{
    if (track.queueOccurrenceId.empty() || std::ranges::any_of(queue, [&](const Track &row) {
            return row.queueOccurrenceId == track.queueOccurrenceId;
        })) {
        track.queueOccurrenceId = muzaiten::musicdata::TypeId::mint("occurrence").format();
    }
    return track;
}

// The tracks as new rows for the queue, each with an occurrence ID of its own.
std::vector<Track> queueOccurrences(const std::vector<Track> &tracks, const std::vector<Track> &queue)
{
    std::unordered_set<std::string> taken;
    taken.reserve(queue.size() + tracks.size());
    for (const Track &row : queue) taken.insert(row.queueOccurrenceId);
    std::vector<Track> rows = tracks;
    for (Track &row : rows) {
        if (row.queueOccurrenceId.empty() || taken.contains(row.queueOccurrenceId)) {
            row.queueOccurrenceId = muzaiten::musicdata::TypeId::mint("occurrence").format();
        }
        taken.insert(row.queueOccurrenceId);
    }
    return rows;
}

std::vector<std::string> occurrenceIds(const std::vector<Track> &rows)
{
    std::vector<std::string> ids;
    ids.reserve(rows.size());
    for (const Track &row : rows) ids.push_back(row.queueOccurrenceId);
    return ids;
}

// For every row, the occurrence IDs of the nearest rows before and after it
// that an edit leaves alone. Empty where there is none.
struct SurvivingNeighbours {
    std::vector<std::string> before;
    std::vector<std::string> after;
};

SurvivingNeighbours survivingNeighbours(const std::vector<Track> &queue,
                                        const std::function<bool(std::size_t)> &edited)
{
    SurvivingNeighbours result{std::vector<std::string>(queue.size()), std::vector<std::string>(queue.size())};
    std::string nearest;
    for (std::size_t row = 0; row < queue.size(); ++row) {
        if (edited(row)) result.before[row] = nearest;
        else nearest = queue[row].queueOccurrenceId;
    }
    nearest.clear();
    for (std::size_t row = queue.size(); row-- > 0;) {
        if (edited(row)) result.after[row] = nearest;
        else nearest = queue[row].queueOccurrenceId;
    }
    return result;
}

// Puts rows back next to the neighbours recorded for them, one after another,
// so that a row can stand next to one that was put back before it.
template <typename Item, typename TrackOf>
std::vector<Track> reinsertAtAnchors(std::vector<Track> queue, const std::vector<Item> &items, const TrackOf &trackOf)
{
    std::list<Track> rows(std::make_move_iterator(queue.begin()), std::make_move_iterator(queue.end()));
    std::unordered_map<std::string, std::list<Track>::iterator> rowOf;
    rowOf.reserve(rows.size() + items.size());
    for (auto it = rows.begin(); it != rows.end(); ++it) rowOf.emplace(it->queueOccurrenceId, it);
    const auto find = [&](const std::string &id) {
        const auto it = id.empty() ? rowOf.end() : rowOf.find(id);
        return it != rowOf.end() ? it->second : rows.end();
    };
    for (const Item &item : items) {
        auto position = rows.end();
        if (const auto before = find(item.prevOriginalOccId); before != rows.end()) {
            position = std::next(before);
        } else if (const auto survivor = find(item.prevSurvivingOccId); survivor != rows.end()) {
            position = std::next(survivor);
        } else if (const auto after = find(item.nextSurvivingOccId); after != rows.end()) {
            position = after;
        } else if (item.prevSurvivingOccId.empty()) {
            position = rows.begin();
        }
        const auto placed = rows.insert(position, trackOf(item));
        rowOf.emplace(placed->queueOccurrenceId, placed);
    }
    return {std::make_move_iterator(rows.begin()), std::make_move_iterator(rows.end())};
}

std::string localFileUrl(const std::string &path)
{
    return path.empty()
        ? std::string()
        : muzaiten::native::fileUrlFromLocalPath(path);
}

PlayableSource localSource(const std::string &url)
{
    PlayableSource source;
    source.url = url;
    source.local = true;
    return source;
}

void recordAcceptedHandle(const PlayableSource &source)
{
    if (!source.timingAttempt) return;
    if (source.lease.valid() && source.deliveryKind == std::string("loopback-gateway")) {
        const std::string hex = muzaiten::native::sha256Hex(source.lease.leaseId);
        PlaybackTiming::record(source.timingAttempt,
                               PlaybackTiming::attemptToken(source.timingAttempt) + "/lease-"
                                   + hex.substr(0, 16),
                               "lease-link", true);
    }
    PlaybackTiming::mark(source.timingAttempt, "handle-accepted");
}

bool hasExplicitAccountPin(const Track &track)
{
    if (!track.extensionConnectionId.empty()) return true;
    if (track.extensionListing && track.extensionListing->accountScoped) {
        const std::string &acct = track.extensionListing->ownerAccount;
        if (!acct.empty() && acct != "media"
            && acct != ExtensionCatalogue::extensionOwnerAccountToken) {
            return true;
        }
    }
    return false;
}

std::optional<ExtensionTrackOwnerKey> playerTrackOwnerKey(const Track &track, const MediaResolver *resolver)
{
    if (!track.hasServiceSource()) return std::nullopt;
    if (const auto routing = resolver ? resolver->serviceRouting() : nullptr) {
        return extensionTrackOwnerKey(track, routing.get());
    }
    const auto route = resolver
        ? resolver->trackRoute(track, ServiceRoutingTable::TrackUse::ExtensionAction)
        : std::nullopt;
    std::string fallbackActiveConn;
    if (resolver && route && route->status == ServiceRouteResult::Status::Routed) {
        fallbackActiveConn = resolver->routedConnection(*route);
    }
    return extensionTrackOwnerKey(track, nullptr, route ? &*route : nullptr,
                                  fallbackActiveConn.empty() ? nullptr : &fallbackActiveConn);
}

std::string canonicalTrackKey(const Track &track, const MediaResolver *resolver)
{
    if (track.localCatalogue && !track.localCatalogue->recording.empty()) {
        return std::string("rec:") + track.localCatalogue->recording;
    }
    if (track.hasServiceSource()) {
        if (const auto owner = playerTrackOwnerKey(track, resolver); owner && owner->valid()) {
            return std::string("svc:") + owner->cacheKey();
        }
        return std::string("svc:") + track.path;
    }
    return std::string("path:") + track.path;
}

// Effective owner of a media.resolve reply itself (never inherited from the requested row's scope).
std::optional<ExtensionTrackOwnerKey> sourceReplyOwnerKey(const PlayableSource &source,
                                                          const Track &originTrack)
{
    using ExtensionCatalogue::ObservationScope;
    using ExtensionCatalogue::extensionOwnerAccountToken;
    const std::string uri = !source.mediaPath.empty() ? source.mediaPath : originTrack.path;
    const auto ref = MediaRef::fromUri(uri);
    const std::string extId = !source.extensionId.empty()
        ? source.extensionId
        : (ref ? ref->extensionId : std::string{});
    if (uri.empty() || extId.empty()) return std::nullopt;
    const std::string account = !source.connectionId.empty()
        ? source.connectionId
        : std::string(extensionOwnerAccountToken);
    return ExtensionTrackOwnerKey{uri, ObservationScope::Account, extId, account};
}
}

bool PlayerCore::sourceMatchesOccurrence(const PlayableSource &source, const Track &track) const
{
    if (source.lease.valid() && source.lease.occurrenceId != track.queueOccurrenceId) return false;
    if (!m_mediaResolver || !track.hasServiceSource()) return true;
    const auto route = m_mediaResolver->trackRoute(track);
    if (!route) return track.extensionConnectionId.empty() || track.extensionConnectionId == source.connectionId;
    return route->status == ServiceRouteResult::Status::Routed && route->extensionId == source.extensionId
        && (source.mediaPath.empty() || route->uri == source.mediaPath)
        && (route->connectionId.empty() || route->connectionId == source.connectionId);
}

std::int64_t PlayerCore::nowMs() const
{
    if (m_clock) return m_clock();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::int64_t PlayerCore::monotonicNowMs() const
{
    if (m_clock) return m_clock();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void PlayerCore::setSessionClock(std::function<std::int64_t()> monotonicClock, std::function<std::int64_t()> wallClock)
{
    if (m_sessionTracker) {
        m_sessionTracker->setClock(std::move(monotonicClock), std::move(wallClock));
    }
}

bool PlayerCore::isPlayInstanceActive() const
{
    return !m_playInstanceId.empty()
        && m_playInstanceState != muzaiten::PlayInstanceState::None
        && m_playInstanceState != muzaiten::PlayInstanceState::Ended
        && m_playInstanceState != muzaiten::PlayInstanceState::Refused;
}

muzaiten::TimebaseSnapshot PlayerCore::timebaseSnapshot() const
{
    muzaiten::TimebaseSnapshot snapshot;
    snapshot.playInstanceId = m_playInstanceId;
    snapshot.occurrenceId = toStd(m_playInstanceOccurrenceId);
    snapshot.state = m_playInstanceState;
    snapshot.monotonicAtMs = m_playInstanceMonotonicAtMs;
    if (m_playInstanceState == muzaiten::PlayInstanceState::Pending) {
        snapshot.positionMs = m_playInstancePositionMs;
        snapshot.rate = 0.0;
        return snapshot;
    }
    const bool stalled = !playbackStallReason().empty()
        || m_pendingServiceResume.has_value()
        || m_withdrawnServicePosition.has_value()
        || m_backend->state() == PlaybackBackend::State::Buffering;
    snapshot.positionMs = m_playInstancePositionMs;
    snapshot.rate = (m_playInstanceState == muzaiten::PlayInstanceState::Audible && !stalled)
        ? m_playInstanceRate
        : 0.0;
    return snapshot;
}

muzaiten::PlayInstanceId PlayerCore::mintPlayInstance(
    const std::string &occurrenceId,
    muzaiten::PlayInstanceState initialState,
    std::int64_t initialPositionMs)
{
    const muzaiten::PlayInstanceId previousId = m_playInstanceId;
    const auto previousState = m_playInstanceState;
    const muzaiten::PlayInstanceId minted =
        muzaiten::musicdata::TypeId::mint("play_instance").format();
    ++m_playInstanceMintCount;
    m_activePlaybackDetachedByReset = false;
    m_playInstanceId = minted;
    m_playInstanceOccurrenceId = occurrenceId;
    m_playInstanceState = initialState;
    m_playInstanceHasRenderedAudio = (initialState == muzaiten::PlayInstanceState::Audible);
    m_playInstancePositionMs = std::max<std::int64_t>(0, initialPositionMs);
    m_playInstanceRate = (initialState == muzaiten::PlayInstanceState::Audible) ? 1.0 : 0.0;
    m_playInstanceMonotonicAtMs = monotonicNowMs();
    if (!previousId.empty() && previousState == muzaiten::PlayInstanceState::Pending) {
        playInstanceSuperseded(previousId, minted);
    }
    playInstanceChanged(m_playInstanceId, m_playInstanceState, m_playInstanceOccurrenceId);
    timebaseChanged(timebaseSnapshot());
    return minted;
}

void PlayerCore::transitionPlayInstanceState(
    muzaiten::PlayInstanceState newState,
    const std::string &errorCode,
    const std::string &errorMessage)
{
    if (m_playInstanceId.empty()) return;
    const auto previous = m_playInstanceState;
    if (previous == newState && newState != muzaiten::PlayInstanceState::Refused) return;
    m_playInstanceState = newState;
    if (newState == muzaiten::PlayInstanceState::Audible) {
        m_playInstanceHasRenderedAudio = true;
        const bool stalled = m_backend->state() == PlaybackBackend::State::Buffering
            || !playbackStallReason().empty()
            || m_pendingServiceResume.has_value()
            || m_withdrawnServicePosition.has_value();
        m_playInstanceRate = stalled ? 0.0 : 1.0;
    } else {
        m_playInstanceRate = 0.0;
    }
    m_playInstanceMonotonicAtMs = monotonicNowMs();
    playInstanceChanged(m_playInstanceId, m_playInstanceState, m_playInstanceOccurrenceId);
    timebaseChanged(timebaseSnapshot());
    if (newState == muzaiten::PlayInstanceState::Refused
        && previous == muzaiten::PlayInstanceState::Pending) {
        playInstanceFailed(m_playInstanceId,
                                errorCode.empty() ? std::string("playback_refused") : errorCode,
                                errorMessage);
    } else if (newState == muzaiten::PlayInstanceState::Ended
               && previous == muzaiten::PlayInstanceState::Pending) {
        playInstanceSuperseded(m_playInstanceId, {});
    }
}

void PlayerCore::publishTimebaseSnapshot(std::int64_t positionMs, double rate)
{
    if (m_playInstanceId.empty()) return;
    m_playInstancePositionMs = std::max<std::int64_t>(0, positionMs);
    m_playInstanceRate = rate;
    m_playInstanceMonotonicAtMs = monotonicNowMs();
    timebaseChanged(timebaseSnapshot());
}

bool PlayerCore::sourceUsable(const PlayableSource &source) const
{
    return !source.url.empty() && (source.expiresAtMs == 0 || source.expiresAtMs > nowMs() + 30000);
}

namespace {

PlaybackBackend::ServiceStreamInfo makeServiceStreamInfo(const Track &track, const PlayableSource &source,
                                                         bool restoringPosition)
{
    PlaybackBackend::ServiceStreamInfo info;
    info.representation = source.representation;
    info.deliveryKind = toStd(source.deliveryKind);
    info.codec = toStd(source.actualRendition.codec.empty() ? track.codec : source.actualRendition.codec);
    info.bitrateKbps = source.actualRendition.bitrateKbps > 0 ? source.actualRendition.bitrateKbps : track.bitrateKbps;
    info.sampleRateHz = source.actualRendition.sampleRateHz > 0 ? source.actualRendition.sampleRateHz : track.sampleRateHz;
    info.bitDepth = source.actualRendition.bitDepth > 0 ? source.actualRendition.bitDepth : track.bitDepth;
    info.channels = source.actualRendition.channels > 0 ? source.actualRendition.channels : track.channels;
    info.durationMs = source.metadata.durationMs > 0 ? source.metadata.durationMs : track.durationMs;
    info.expiresAtMs = source.expiresAtMs;
    info.restoringPosition = restoringPosition;
    info.extensionId = toStd(source.extensionId.empty() ? source.lease.extensionId : source.extensionId);
    info.connectionId = toStd(source.connectionId.empty() ? source.lease.connectionId : source.connectionId);
    info.leaseId = toStd(source.lease.leaseId);
    const muzaiten::native::Json key = muzaiten::native::Json::array({
        info.extensionId,
        info.connectionId,
        source.connectionGeneration,
        static_cast<std::int64_t>(source.processGeneration),
        (source.mediaPath.empty() ? track.path : source.mediaPath),
        source.representation.etag,
        source.representation.identity,
        source.representation.contentLength,
        source.representation.mode == StreamRepresentation::Mode::Ranged ? "ranged" : "sequential",
        muzaiten::native::dumpJson(source.requestedRendition.toJson()),
        muzaiten::native::dumpJson(source.actualRendition.toJson()),
    });
    info.openingKey = muzaiten::native::dumpJson(key);
    return info;
}

} // namespace

PlayerCore::PlayerCore(PlaybackBackend *backend, muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent())
    , m_backend(backend)
    , m_sessionTracker(std::make_unique<PlaybackSessionTracker>())
    , m_preparedRefreshTimer(*m_loop)
    , m_stopAfterTimer(*m_loop)
{
    assert(m_backend != nullptr);
    const auto alive = m_alive.token();
    m_backend->setServiceSourceCheck([this](const std::string &url) { return canOpenServiceSource(std::string(url)); });
    m_backend->setServiceReadHooks(
        [this](const std::string &url) -> std::optional<std::uint64_t> {
            if (!m_mediaResolver || std::string(url) != m_activeSource.url) return std::nullopt;
            const std::string extId = !m_activeSource.extensionId.empty()
                ? m_activeSource.extensionId : m_activeSource.lease.extensionId;
            if (extId.empty()) return std::nullopt;
            const auto token = m_mediaResolver->beginRead(m_activeSource, /*speculative=*/false);
            if (token.has_value()) m_activeReadReservations.insert_or_assign(*token, extId);
            if (!token.has_value()) return std::nullopt;
            return static_cast<std::uint64_t>(*token);
        },
        [this](std::uint64_t token) {
            endReadReservation(static_cast<std::uint64_t>(token));
        });
    m_backend->setServiceClock([this]() { return nowMs(); });
    m_internalConns.push_back(m_backend->serviceSourceOpenBlocked.connectScoped(
        alive, [this](std::int64_t pos, bool playing) { recoverServiceSource(pos, playing); }));
    m_internalConns.push_back(m_backend->serviceContinuationStalled.connectScoped(
        alive, [this](bool terminal) { handleServiceContinuationStalled(terminal); }));
    m_internalConns.push_back(m_sessionTracker->eventReady.connectScoped(
        alive, [this](const PlaybackSessionEvent &event) { playbackSessionEvent(event); }));
    m_internalConns.push_back(m_backend->stateChanged.connectScoped(
        alive, [this](PlaybackBackend::State state) { m_sessionTracker->stateChanged(state); }));
    m_internalConns.push_back(m_backend->positionChanged.connectScoped(
        alive, [this](std::int64_t pos) { m_sessionTracker->sample(pos); }));
    m_internalConns.push_back(m_backend->positionChanged.connectScoped(alive, [this](std::int64_t pos) {
        if (m_playInstanceId.empty() || m_inOutputSwitch || m_pendingServiceResume
            || !playbackStallReason().empty()) {
            return;
        }
        if (m_playInstanceState == muzaiten::PlayInstanceState::Pending) {
            return;
        }
        if (m_playInstanceState == muzaiten::PlayInstanceState::Audible
            || m_playInstanceState == muzaiten::PlayInstanceState::Paused) {
            m_playInstancePositionMs = std::max<std::int64_t>(0, pos);
            m_playInstanceMonotonicAtMs = monotonicNowMs();
        }
    }));
    m_internalConns.push_back(m_backend->errorOccurred.connectScoped(alive, [this](const std::string &errorStd, PlaybackBackend::OutputFailure output) {
        clearServiceArtworkSource();
        const std::string error = std::string(errorStd);
        const std::string lastCode = m_backend->lastErrorCode();
        const std::string code = lastCode.empty()
            ? std::string("playback_error")
            : std::string(lastCode);
        const std::string occId = !m_currentTrack.queueOccurrenceId.empty()
            ? m_currentTrack.queueOccurrenceId
            : currentOccurrenceId();
        const auto generation = m_startGeneration;
        m_sessionTracker->end(PlaybackSessionEvent::EndReason::Error, code);
        if (generation != m_startGeneration) return;
        m_playbackError = PlaybackError{occId, code, error};
        if (m_playInstanceState == muzaiten::PlayInstanceState::Pending) {
            transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused, code, error);
        } else if (isPlayInstanceActive()) {
            publishTimebaseSnapshot(m_playInstancePositionMs, 0.0);
        }
        playbackStallChanged();
        if (generation == m_startGeneration && output == PlaybackBackend::OutputFailure::None)
            skipBrokenSong(code, error);
    }));
    m_internalConns.push_back(m_backend->serviceDeliveryStalled.connectScoped(alive, [this](bool started) {
        cancelMediaResolution();
        const auto generation = m_startGeneration;
        const std::string code = started ? std::string("stream_stalled") : std::string("stream_start_timeout");
        m_sessionTracker->end(PlaybackSessionEvent::EndReason::Error, code);
        // Terminal observers can synchronously start another occurrence.
        if (generation != m_startGeneration) return;
        const auto &lease = m_activeSource.lease;
        const PlaybackStall stall{
            m_currentTrack.queueOccurrenceId,
            code,
            started ? std::string("Playback timed out after audio stopped")
                    : std::string("Playback timed out waiting for audio"),
            m_activeSource.extensionId.empty() ? lease.extensionId : m_activeSource.extensionId,
            m_activeSource.connectionId.empty() ? lease.connectionId : m_activeSource.connectionId,
            lease.leaseId,
        };
        releaseActiveLease();
        if (generation != m_startGeneration) return;
        releasePreparedLease();
        if (generation != m_startGeneration) return;
        m_activeSource = {};
        m_pendingStagedStartPath.clear();
        m_playbackError = {};
        m_playbackStall = stall;
        disarmStopAfter(/*restoreGaplessPreparation=*/false);
        publishTimebaseSnapshot(m_playInstancePositionMs, 0.0);
        if (generation == m_startGeneration) playbackStallChanged();
    }));
    m_preparedRefreshTimer.setSingleShot(true);
    m_preparedRefreshTimer.onTimeout([this, alive]() {
        if (alive) maybeArmServiceHandoff();
    });
    m_internalConns.push_back(m_backend->serviceHandoffInterrupted.connectScoped(
        alive, [this](const char *reason) { disarmServiceHandoff(reason); }));
    m_internalConns.push_back(m_backend->positionChanged.connectScoped(
        alive, [this](std::int64_t) { maybeArmServiceHandoff(); }));
    m_internalConns.push_back(m_backend->durationChanged.connectScoped(
        alive, [this](std::int64_t) { maybeArmServiceHandoff(); }));
    m_internalConns.push_back(m_backend->aboutToNeedNext.connectScoped(
        alive, [this]() { revalidatePreparedLease(); }));
    m_internalConns.push_back(m_backend->preparedTrackStarted.connectScoped(
        alive, [this]() { onPreparedTrackStarted(); }));
    m_internalConns.push_back(m_backend->finished.connectScoped(
        alive, [this]() { onFinished(); }));
    m_internalConns.push_back(m_backend->firstAudioRendered.connectScoped(alive, [this](std::uint64_t attempt) {
        if (attempt != m_firstAudioAttempt || m_currentFirstAudioRendered) return;
        m_currentFirstAudioRendered = true;
        if (!m_playInstanceId.empty() && m_playInstanceState == muzaiten::PlayInstanceState::Pending) {
            m_playInstanceHasRenderedAudio = true;
            m_playInstancePositionMs = std::max<std::int64_t>(0, m_backend->position());
            transitionPlayInstanceState(muzaiten::PlayInstanceState::Audible);
            playInstanceFirstAudible(m_playInstanceId);
        } else if (!m_playInstanceId.empty() && !m_playInstanceHasRenderedAudio) {
            m_playInstanceHasRenderedAudio = true;
            if (m_backend->state() == PlaybackBackend::State::Playing && playbackStallReason().empty()) {
                m_playInstancePositionMs = std::max<std::int64_t>(0, m_backend->position());
                transitionPlayInstanceState(muzaiten::PlayInstanceState::Audible);
                playInstanceFirstAudible(m_playInstanceId);
            }
        }
        if (!m_startInProgress) prepareNext();
    }));
    m_internalConns.push_back(m_backend->serviceOpeningReady.connectScoped(alive, [this](const std::string &key) {
        if (std::string(key) == m_preparedOpeningKey) {
            maybeArmServiceHandoff();
            if (!m_deeperBlocked) startDeeperPrefetch(2);
        }
    }));
    m_internalConns.push_back(m_backend->stateChanged.connectScoped(alive, [this](PlaybackBackend::State state) {
        // A successful start ends the one-prompt-per-DSD-block suppression. Do
        // not reset it merely because a track was selected or preroll began.
        if (state == PlaybackBackend::State::Playing) {
            m_skipDsdTakeoverBlock = false;
            m_pausedAtMs = 0;
            clearPlaybackError();
            if (!m_inOutputSwitch && !m_playInstanceId.empty()
                && !m_pendingServiceResume && playbackStallReason().empty()) {
                if (m_playInstanceHasRenderedAudio) {
                    const std::int64_t pos = std::max<std::int64_t>(0, m_backend->position());
                    if (m_playInstanceState != muzaiten::PlayInstanceState::Audible) {
                        m_playInstancePositionMs = pos;
                        transitionPlayInstanceState(muzaiten::PlayInstanceState::Audible);
                    } else if (m_playInstanceRate != 1.0) {
                        publishTimebaseSnapshot(pos, 1.0);
                    }
                } else if (m_playInstanceState == muzaiten::PlayInstanceState::Paused) {
                    m_playInstancePositionMs = std::max<std::int64_t>(0, m_backend->position());
                    transitionPlayInstanceState(muzaiten::PlayInstanceState::Audible);
                    playInstanceFirstAudible(m_playInstanceId);
                }
            }
            maybeArmServiceHandoff();
        } else if (state == PlaybackBackend::State::Paused) {
            if (m_pausedAtMs == 0) m_pausedAtMs = nowMs();
            if (!m_inOutputSwitch && !m_playInstanceId.empty()) {
                if (m_playInstanceState == muzaiten::PlayInstanceState::Audible) {
                    m_playInstancePositionMs = std::max<std::int64_t>(0, m_backend->position());
                    transitionPlayInstanceState(muzaiten::PlayInstanceState::Paused);
                } else if (m_playInstanceState == muzaiten::PlayInstanceState::Pending
                           && !m_pendingServiceStart && !m_resolveRequest
                           && !m_sessionTracker->isAdmitting() && m_backend->hasSource()) {
                    transitionPlayInstanceState(muzaiten::PlayInstanceState::Paused);
                }
            }
        } else if (state == PlaybackBackend::State::Buffering) {
            if (!m_playInstanceId.empty() && isPlayInstanceActive()) {
                const std::int64_t frozenPos = m_playInstanceHasRenderedAudio
                    ? std::max<std::int64_t>(0, m_backend->position())
                    : m_playInstancePositionMs;
                publishTimebaseSnapshot(frozenPos, 0.0);
            }
            if (m_activeLeaseInvalidated || m_pendingServiceResume) withdrawPendingServiceSource();
        } else if (state == PlaybackBackend::State::Stopped) {
            m_pausedAtMs = 0;
        }
        settleTakeoverResume(state);
    }));
    m_stopAfterTimer.setSingleShot(true);
    m_stopAfterTimer.onTimeout([this, alive]() {
        if (alive) handleStopAfterDeadlineWakeup();
    });
}

PlayerCore::~PlayerCore()
{
    m_preparedRefreshTimer.stop();
    m_stopAfterTimer.stop();
    m_backend->setServiceReadHooks({}, {});
    m_backend->setServiceClock({});
    cancelMediaResolution();
    releaseBootPrefetch();
    releaseReadReservations();
    releasePreparedLease();
    releaseActiveLease();
    if (m_mediaResolver) {
        m_mediaResolver->setLeaseInvalidatedCallback({});
        m_mediaResolver->setSourceReadinessChangedCallback({});
    }
    m_sessionTracker->end(PlaybackSessionEvent::EndReason::Shutdown);
    m_alive.invalidate();
    m_internalConns.clear();
    m_backend.reset();
    m_sessionTracker.reset();
}

void PlayerCore::setMediaResolver(MediaResolver *resolver)
{
    cancelMediaResolution();
    releaseBootPrefetch();
    releaseReadReservations();
    releasePreparedLease();
    releaseActiveLease();
    m_activeLeaseInvalidated = true;
    m_sourceBreaker.clearAll();
    m_failureStreakAnchorOccurrenceId.clear();
    if (m_mediaResolver) {
        m_mediaResolver->setLeaseInvalidatedCallback({});
        m_mediaResolver->setSourceReadinessChangedCallback({});
    }
    m_mediaResolver = resolver;
    if (m_mediaResolver) {
        const PlayerCoreGuard guard{this, m_alive.token()};
        m_mediaResolver->setLeaseInvalidatedCallback(
            [guard](const std::string &extensionId, const std::string &connectionId,
                    const std::string &leaseId, const std::string &reason) {
                if (guard) guard->onLeaseInvalidated(extensionId, connectionId, leaseId, reason);
            });
        m_mediaResolver->setSourceReadinessChangedCallback(
            [guard](const std::string &extensionId, const std::string &connectionId,
                    bool ready, const std::string &code, const std::string &reason) {
                if (guard) guard->onSourceReadinessChanged(extensionId, connectionId, ready, code, reason);
            });
    }
}

bool PlayerCore::isSourceBreakerOpen(const std::string &extensionId, const std::string &connectionId) const
{
    return m_sourceBreaker.isOpen(PlaybackSourceKey{extensionId, connectionId}, monotonicNowMs());
}

std::optional<PlaybackSourceKey> PlayerCore::serviceSourceKey(const Track &track) const
{
    if (!track.hasServiceSource()) return std::nullopt;
    std::string extensionId;
    std::string connectionId = track.extensionConnectionId;
    if (m_mediaResolver) {
        if (const auto route = m_mediaResolver->trackRoute(track)) {
            extensionId = route->extensionId;
            const std::string routedConn = m_mediaResolver->routedConnection(*route);
            if (!routedConn.empty()) connectionId = routedConn;
            else if (!route->connectionId.empty()) connectionId = route->connectionId;
        }
    }
    if (extensionId.empty()) {
        if (const auto ref = MediaRef::fromUri(track.path)) {
            extensionId = ref->extensionId;
        }
    }
    if (extensionId.empty()) return std::nullopt;
    return PlaybackSourceKey{extensionId, connectionId};
}

std::string PlayerCore::sourceDisplayName(const std::string &extensionId) const
{
    if (m_mediaResolver && !extensionId.empty()) {
        if (const auto routing = m_mediaResolver->serviceRouting()) {
            if (const auto ext = routing->extension(extensionId)) {
                if (!ext->name.empty()) return ext->name;
            }
        }
    }
    return extensionId;
}

int PlayerCore::continuationSeedIndex() const
{
    // A shuffled queue has a known final occurrence once the last draw plays.
    if (m_shuffleMode != ShuffleMode::Off && !m_radioActive
        && m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)
        && !shuffleHasPendingRows()) {
        const Track &current = m_queue.at(m_queueIndex);
        if (!current.missing && !current.path.empty() && current.extensionListingError.empty()) {
            return m_queueIndex;
        }
    }
    for (int i = static_cast<int>(m_queue.size()) - 1; i >= 0; --i) {
        const Track &track = m_queue.at(i);
        if (!track.missing && !track.path.empty() && track.extensionListingError.empty()) return i;
    }
    return -1;
}

bool PlayerCore::shuffleHasPendingRows() const
{
    return m_shuffleMode != ShuffleMode::Off && !m_radioActive
        && hasReachableHealthyTrackFrom(m_queueIndex);
}

bool PlayerCore::hasReachableHealthyTrackFrom(int fromIndex) const
{
    if (m_queue.empty()) return false;
    const std::int64_t now = monotonicNowMs();
    const auto isRowHealthy = [&](int idx) -> bool {
        if (idx < 0 || idx >= std::ssize(m_queue)) return false;
        const Track &row = m_queue.at(idx);
        if (!row.hasServiceSource()) return true;
        const auto key = serviceSourceKey(row);
        return !key || !m_sourceBreaker.isOpen(*key, now);
    };
    if (m_shuffleMode != ShuffleMode::Off) {
        for (int idx : m_shuffleForward) {
            const int clamped = std::clamp(idx, 0, static_cast<int>(m_queue.size()) - 1);
            if (clamped != fromIndex && isRowHealthy(clamped)) return true;
        }
        for (int i = 0; i < std::ssize(m_queue); ++i) {
            if (i == fromIndex) continue;
            if (!m_shuffleVisited.contains(i) && isRowHealthy(i)) return true;
        }
        if (m_repeatMode == RepeatMode::All) {
            for (int i = 0; i < std::ssize(m_queue); ++i) {
                if (i != fromIndex && isRowHealthy(i)) return true;
            }
        }
        return false;
    }
    for (int i = fromIndex + 1; i < std::ssize(m_queue); ++i) {
        if (isRowHealthy(i)) return true;
    }
    if (m_repeatMode == RepeatMode::All) {
        for (int i = 0; i < fromIndex && i < std::ssize(m_queue); ++i) {
            if (isRowHealthy(i)) return true;
        }
    }
    return false;
}

void PlayerCore::stopForTrippedSource(const PlaybackSourceKey &key, const Track &fallbackTrack,
                                      const std::string &code, const std::string &reason,
                                      const std::string &fallbackMessage, bool preserveExactTrack)
{
    const auto st = m_sourceBreaker.state(key);
    const std::string effectiveCode = !code.empty() ? code
        : (st && !st->lastCode.empty() ? st->lastCode : std::string("unavailable"));
    const std::string effectiveReason = !reason.empty() ? reason
        : (st ? st->lastReason : std::string{});
    const std::string effectiveFallback = !fallbackMessage.empty() ? fallbackMessage
        : (st ? st->lastMessage : std::string{});
    const std::string blockMessage = PlaybackSourceBreaker::formatBlockMessage(
        sourceDisplayName(key.extensionId), effectiveCode, effectiveReason, effectiveFallback);

    const std::string anchorOcc = std::exchange(m_failureStreakAnchorOccurrenceId, {});
    if (!preserveExactTrack && !anchorOcc.empty()) {
        const int anchorIdx = indexOfOccurrence(anchorOcc);
        if (anchorIdx >= 0 && anchorIdx < std::ssize(m_queue)) {
            if (m_queueIndex != anchorIdx) {
                m_queueIndex = anchorIdx;
                collapsePlayNextIfStale();
                currentIndexChanged(m_queueIndex, /*userInitiated=*/false);
                playNextRangeChanged();
            }
            presentTrack(m_queue.at(m_queueIndex));
        }
    }
    const std::string errorOcc = (m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue))
        ? m_queue.at(m_queueIndex).queueOccurrenceId
        : fallbackTrack.queueOccurrenceId;
    transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused, effectiveCode, blockMessage);
    stop();
    m_playbackError = {errorOcc, effectiveCode, blockMessage};
    playbackStallChanged();
    trackStartBlocked(blockMessage);
}

void PlayerCore::onSourceReadinessChanged(const std::string &extensionId, const std::string &connectionId,
                                          bool ready, const std::string &code, const std::string &reason)
{
    if (extensionId.empty()) return;
    if (ready) {
        m_sourceBreaker.clearForRecovery(extensionId, connectionId);
        if (m_backend->state() == PlaybackBackend::State::Playing && !m_startInProgress) {
            prepareNext();
        }
        return;
    }
    m_sourceBreaker.tripLatched(PlaybackSourceKey{extensionId, connectionId}, code, reason);
    const auto matchesTarget = [&](const std::string &targetExt, const std::string &targetConn) {
        if (targetExt != extensionId) return false;
        return connectionId.empty() || targetConn.empty() || targetConn == connectionId;
    };
    if ((m_prepareResolveRequest || m_preparedRefreshRequest)
        && matchesTarget(m_preparedResolveExtensionId, m_preparedResolveConnectionId)) {
        const auto pending = std::exchange(m_prepareResolveRequest, 0);
        const auto refresh = std::exchange(m_preparedRefreshRequest, 0);
        m_preparedResolveExtensionId.clear();
        m_preparedResolveConnectionId.clear();
        ++m_prepareNextGeneration;
        if (m_mediaResolver && pending) m_mediaResolver->cancel(pending);
        if (m_mediaResolver && refresh) m_mediaResolver->cancel(refresh);
        m_preparedRefreshTimer.stop();
        if (m_serviceHandoff && m_serviceHandoff->refreshing) disarmServiceHandoff("unavailable");
    }
    if (m_bootResolveRequest && m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)) {
        if (const auto key = serviceSourceKey(m_queue.at(m_queueIndex));
            key && matchesTarget(key->extensionId, key->connectionId)) {
            releaseBootPrefetch();
        }
    }
    if (m_deeperResolveRequest) {
        cancelDeeperPrefetch();
    }
}

void PlayerCore::setQualityPolicy(QualityPolicy policy)
{
    if (m_qualityPolicy == policy) return;
    disarmServiceHandoff("quality");
    m_qualityPolicy = std::move(policy);
    m_backend->purgeServiceOpenings();
    releaseBootPrefetch();
    if (m_routeWait || m_waitingInjectedStart) return;
    if (m_pendingInjectedServiceStart) {
        PendingInjectedServiceStart pending = *m_pendingInjectedServiceStart;
        const bool stillCurrent = isPendingInjectedServiceCurrent(pending.startGeneration,
                                                                  pending.occurrence.queueOccurrenceId);
        cancelPendingInjectedServiceStart();
        if (stillCurrent) {
            pending.startGeneration = m_startGeneration;
            m_pendingInjectedServiceStart = pending;
            resolvePendingInjectedServiceStart(std::move(pending));
            return;
        }
    }
    if (const auto pending = m_pendingServiceStart) {
        cancelMediaResolution();
        playCurrent(*pending);
        return;
    }
    releasePreparedLease();
    m_preparedLeaseInvalidated = true;
    m_backend->prepareNext({});
    prepareNext();
    if (const auto pending = m_pendingServiceResume) {
        revalidateAndResumeActive(pending->position, pending->playing);
        return;
    }
    if (!m_currentTrack.hasServiceSource() || m_activeSource.url.empty()) return;
    if (m_backend->state() == PlaybackBackend::State::Playing && !m_backend->sourceStartPending()) {
        revalidateAndResumeActive(std::max<std::int64_t>(0, m_backend->position()), true);
    } else {
        ++m_startGeneration;
        withdrawPendingServiceSource();
        releaseActiveLease();
        m_activeSource.url.clear();
        m_activeLeaseInvalidated = true;
    }
}

std::string PlayerCore::currentPlaybackSessionId() const
{
    return m_sessionTracker->currentSessionId();
}

std::optional<PlaybackReportScope> PlayerCore::admittedReportScope(const Track &track) const
{
    std::string routedPath;
    if (m_mediaResolver && track.hasServiceSource()) {
        if (const auto route = m_mediaResolver->trackRoute(track);
            route && route->status == ServiceRouteResult::Status::Routed) {
            routedPath = route->uri;
        }
    }
    return m_sessionTracker->admittedReportScope(track, routedPath);
}

void PlayerCore::attachListenId(const std::string &sessionId, const std::string &listenId)
{
    m_sessionTracker->attachListenId(sessionId, listenId);
}

bool PlayerCore::usesExtensionForPlayback(const std::string &id) const
{
    const auto state = m_backend->state();
    return (m_resolveRequest && m_activeResolveExtensionId == id)
        || (m_activeSource.extensionId == id && (m_sessionTracker->hasSession() || state == PlaybackBackend::State::Playing
            || state == PlaybackBackend::State::Paused || state == PlaybackBackend::State::Buffering));
}

const PlayableSource *PlayerCore::currentServiceArtworkSource() const
{
    const auto &source = m_activeSource;
    if (source.artwork.ref.empty() || source.queueOccurrenceId.empty()
        || source.queueOccurrenceId != currentOccurrenceId()
        || source.queueOccurrenceId != m_currentTrack.queueOccurrenceId
        || !sourceMatchesOccurrence(source, m_currentTrack)
        || !m_mediaResolver || !m_sessionTracker->hasSession()) return nullptr;
    const auto &selected = m_queue.at(m_queueIndex);
    if (selected.extensionListingId != source.listingId
        || !sourceMatchesOccurrence(source, selected) || !m_mediaResolver->sourceIsCurrent(source)) return nullptr;
    return &source;
}

void PlayerCore::clearServiceArtworkSource()
{
    if (m_activeSource.artwork.ref.empty()) return;
    m_activeSource.artwork = {};
    serviceArtworkSourceChanged();
}

void PlayerCore::releaseReadReservations()
{
    m_preparedReadReservation = 0;
    if (m_activeReadReservations.empty()) return;
    const auto reservations = std::exchange(m_activeReadReservations, {});
    if (!m_mediaResolver) return;
    for (auto it = reservations.begin(); it != reservations.end(); ++it) {
        m_mediaResolver->endRead(it->second, it->first);
    }
}

void PlayerCore::endReadReservation(std::uint64_t token)
{
    if (m_preparedReadReservation == token) m_preparedReadReservation = 0;
    const auto it = m_activeReadReservations.find(token);
    if (it == m_activeReadReservations.end()) return;
    const std::string extId = it->second;
    m_activeReadReservations.erase(it);
    if (m_mediaResolver) m_mediaResolver->endRead(extId, token);
}

void PlayerCore::releaseActiveLease()
{
    m_resumeAfterAdmission.reset();
    const auto check = std::exchange(m_leaseCheckRequest, 0);
    if (m_mediaResolver && check) m_mediaResolver->cancel(check);
    if (m_activeSource.lease.valid() && m_mediaResolver)
        m_mediaResolver->releaseLease(m_activeSource.lease);
    m_activeSource.lease = {};
    m_activeLeaseInvalidated = false;
    clearServiceArtworkSource();
}

void PlayerCore::releasePreparedLease(bool preserveOpening, bool keepCachedOpening)
{
    m_preparedRefreshTimer.stop();
    disarmServiceHandoff("preparation-changed");
    m_handoffRefused = false;
    cancelDeeperPrefetch();
    const auto refresh = std::exchange(m_preparedRefreshRequest, 0);
    if (m_mediaResolver && refresh) m_mediaResolver->cancel(refresh);
    if (!preserveOpening && !m_preparedOpeningKey.empty()) {
        if (keepCachedOpening) {
            m_backend->discardPreparedServiceOpening();
        } else if (m_preparedSource.lease.valid()) {
            m_backend->purgeServiceOpenings(toStd(m_preparedSource.lease.extensionId),
                                            toStd(m_preparedSource.lease.connectionId),
                                            toStd(m_preparedSource.lease.leaseId));
        } else {
            m_backend->discardPreparedServiceOpening();
        }
    }
    if (preserveOpening) {
        m_preparedReadReservation = 0;
    } else if (const auto reservation = std::exchange(m_preparedReadReservation, 0)) {
        endReadReservation(reservation);
    }
    m_preparedOpeningKey.clear();
    const auto check = std::exchange(m_preparedCheckRequest, 0);
    if (m_mediaResolver && check) m_mediaResolver->cancel(check);
    if (m_preparedSource.lease.valid() && m_mediaResolver)
        m_mediaResolver->releaseLease(m_preparedSource.lease);
    m_preparedSource = {};
    m_preparedLeaseInvalidated = false;
    m_preparedLeaseChecked = false;
    m_preparedRefreshFailed = false;
    m_preparedRefreshCount = 0;
}

void PlayerCore::cancelDeeperPrefetch()
{
    ++m_deeperGeneration;
    const auto request = std::exchange(m_deeperResolveRequest, 0);
    if (request && m_mediaResolver) m_mediaResolver->cancel(request);
    m_backend->cancelSpeculativeOpening();
    if (m_deeperSource.lease.valid() && m_mediaResolver)
        m_mediaResolver->releaseLease(m_deeperSource.lease);
    m_deeperSource = {};
}

void PlayerCore::startDeeperPrefetch(int depth)
{
    if (m_deeperBlocked || !m_mediaResolver || depth > 3 || m_preparedSource.url.empty()
        || m_preparedNext.index != m_queueIndex + 1 || m_shuffleMode != ShuffleMode::Off
        || repeatsSong() || m_queueIndex + depth >= std::ssize(m_queue)) return;
    const Track track = m_queue.at(m_queueIndex + depth);
    if (!track.hasServiceSource()) return;
    if (const auto key = serviceSourceKey(track); key && m_sourceBreaker.isOpen(*key, monotonicNowMs())) return;
    const auto limits = m_mediaResolver->prefetchLimits(track);
    if (depth > limits.maxDepth) return;
    const std::uint64_t generation = ++m_deeperGeneration;
    m_loop->scheduleAfter(std::chrono::milliseconds(std::max(0, limits.intervalMs)),
                          [this, alive = m_alive.token(), generation, depth, track] {
        if (!alive) return;
        if (generation != m_deeperGeneration || m_deeperBlocked || !m_mediaResolver
            || m_queueIndex + depth >= std::ssize(m_queue)
            || m_queue.at(m_queueIndex + depth).queueOccurrenceId != track.queueOccurrenceId) return;
        if (const auto key = serviceSourceKey(track); key && m_sourceBreaker.isOpen(*key, monotonicNowMs())) return;
        MediaResolver *resolver = m_mediaResolver;
        const PlayerCoreGuard guard{this, m_alive.token()};
        const auto completed = std::make_shared<bool>(false);
        const auto request = resolver->prefetch(track, depth, m_qualityPolicy,
            [guard, resolver, completed, generation, depth, track](Async::Result<PlayableSource> result) {
                *completed = true;
                if (!guard || generation != guard->m_deeperGeneration) {
                    if (result.ok() && result.value->lease.valid()) resolver->releaseLease(result.value->lease);
                    return;
                }
                guard->m_deeperResolveRequest = 0;
                if (!result.ok()) {
                    guard->m_deeperBlocked = true;
                    return;
                }
                if (!guard->sourceUsable(*result.value) || !resolver->sourceIsCurrent(*result.value)
                    || !guard->sourceMatchesOccurrence(*result.value, track)
                    || result.value->requestedRendition != guard->m_qualityPolicy.requested
                    || result.value->representation.mode != StreamRepresentation::Mode::Ranged) {
                    if (result.value->lease.valid()) resolver->releaseLease(result.value->lease);
                    guard->m_deeperBlocked = true;
                    return;
                }
                guard->m_deeperSource = *result.value;
                const auto reservation = resolver->beginRead(guard->m_deeperSource, true);
                if (!reservation) {
                    guard->m_deeperBlocked = true;
                    guard->cancelDeeperPrefetch();
                    return;
                }
                auto info = makeServiceStreamInfo(track, guard->m_deeperSource, false);
                guard->m_activeReadReservations.insert_or_assign(*reservation, std::string(info.extensionId));
                const PlayerCoreGuard owner = guard;
                auto *loop = owner->m_loop;
                info.readFinished = [owner, loop, token = *reservation] {
                    if (!owner || loop == nullptr) return;
                    muzaiten::native::postGuarded(*loop, owner.alive, [self = owner.ptr, token] {
                        self->endReadReservation(token);
                    });
                };
                guard->m_backend->fetchSpeculativeOpening(toStd(guard->m_deeperSource.url), info,
                    [owner, generation, depth](bool cached) {
                        if (!owner || generation != owner->m_deeperGeneration) return;
                        if (owner->m_deeperSource.lease.valid() && owner->m_mediaResolver)
                            owner->m_mediaResolver->releaseLease(owner->m_deeperSource.lease);
                        owner->m_deeperSource = {};
                        if (cached) owner->startDeeperPrefetch(depth + 1);
                        else owner->m_deeperBlocked = true;
                    });
            });
        if (!*completed) m_deeperResolveRequest = request;
    });
}

void PlayerCore::releaseBootPrefetch(bool preserveOpening, bool keepCachedOpening)
{
    const auto request = std::exchange(m_bootResolveRequest, 0);
    if (request && m_mediaResolver) m_mediaResolver->cancel(request);
    if (!preserveOpening && !m_bootSource.url.empty()) {
        if (keepCachedOpening) m_backend->discardPreparedServiceOpening();
        else m_backend->purgeServiceOpenings(toStd(m_bootSource.extensionId), toStd(m_bootSource.connectionId),
                                             toStd(m_bootSource.lease.leaseId));
    }
    if (m_bootSource.lease.valid() && m_mediaResolver) m_mediaResolver->releaseLease(m_bootSource.lease);
    m_bootSource = {};
    m_bootOccurrenceId.clear();
}

void PlayerCore::maybeBootPrefetch()
{
    if (!m_bootPrefetchEligible || !m_mediaResolver || m_bootResolveRequest || !m_bootOccurrenceId.empty()
        || m_queueIndex < 0 || m_queueIndex >= std::ssize(m_queue)
        || m_backend->state() != PlaybackBackend::State::Stopped || m_backend->hasSource()
        || m_routeWait || m_pendingServiceStart || m_resolveRequest) return;
    const Track track = m_queue.at(m_queueIndex);
    if (!track.hasServiceSource() || track.queueOccurrenceId.empty()) return;
    if (const auto key = serviceSourceKey(track); key && m_sourceBreaker.isOpen(*key, monotonicNowMs())) return;
    const auto route = m_mediaResolver->trackRoute(track);
    if (!route || route->status != ServiceRouteResult::Status::Routed
        || !m_mediaResolver->playbackWaitReason(track, *route).empty()) return;
    m_bootPrefetchEligible = false;
    m_bootOccurrenceId = track.queueOccurrenceId;
    const PlayerCoreGuard guard{this, m_alive.token()};
    MediaResolver *resolver = m_mediaResolver;
    const auto completed = std::make_shared<bool>(false);
    const auto request = resolver->prefetch(track, 0, m_qualityPolicy,
        [guard, resolver, completed, track](Async::Result<PlayableSource> result) {
            *completed = true;
            if (!guard || guard->m_bootOccurrenceId != track.queueOccurrenceId
                || guard->m_queueIndex < 0 || guard->m_queueIndex >= std::ssize(guard->m_queue)
                || guard->m_backend->state() != PlaybackBackend::State::Stopped
                || guard->m_queue.at(guard->m_queueIndex).queueOccurrenceId != track.queueOccurrenceId) {
                if (result.ok() && result.value->lease.valid()) resolver->releaseLease(result.value->lease);
                return;
            }
            guard->m_bootResolveRequest = 0;
            if (!result.ok() || !guard->sourceUsable(*result.value)
                || !guard->sourceMatchesOccurrence(*result.value, track)
                || !resolver->sourceIsCurrent(*result.value)
                || result.value->requestedRendition != guard->m_qualityPolicy.requested) {
                if (result.ok() && result.value->lease.valid()) resolver->releaseLease(result.value->lease);
                guard->m_bootOccurrenceId.clear();
                return;
            }
            guard->m_bootSource = *result.value;
            const auto reservation = resolver->beginRead(guard->m_bootSource, true);
            if (!reservation) {
                guard->releaseBootPrefetch();
                return;
            }
            auto info = makeServiceStreamInfo(track, guard->m_bootSource, false);
            guard->m_activeReadReservations.insert_or_assign(*reservation, std::string(info.extensionId));
            const PlayerCoreGuard owner = guard;
            auto *loop = owner->m_loop;
            info.readFinished = [owner, loop, token = *reservation] {
                if (!owner || loop == nullptr) return;
                muzaiten::native::postGuarded(*loop, owner.alive, [self = owner.ptr, token] {
                    self->endReadReservation(token);
                });
            };
            guard->m_backend->prepareServiceOpening(toStd(guard->m_bootSource.url), info, true);
        });
    if (!*completed) m_bootResolveRequest = request;
}

std::int64_t PlayerCore::preparedSourceExpiryMs() const
{
    std::int64_t expiry = m_preparedSource.expiresAtMs > 0 ? m_preparedSource.expiresAtMs : 0;
    if (m_preparedSource.lease.expiresAtMs > 0) {
        expiry = expiry > 0
            ? std::min(expiry, m_preparedSource.lease.expiresAtMs)
            : m_preparedSource.lease.expiresAtMs;
    }
    return expiry;
}

bool PlayerCore::preparedSourceNeedsRefresh(bool armed) const
{
    const int row = m_preparedNext.index;
    if (m_preparedRefreshFailed || m_preparedRefreshCount >= kMaxPreparedRefreshes
        || m_preparedRefreshRequest || m_prepareResolveRequest
        || !m_currentFirstAudioRendered || !m_mediaResolver
        || m_preparedOpeningKey.empty() || m_preparedSource.url.empty()
        || m_stopAfterMode != StopAfterMode::None || repeatsSong()
        || row < 0 || row >= std::ssize(m_queue) || m_preparedNext.radioPick || !m_preparedNext.injected.path.empty()
        || m_preparedSourceGeneration != m_prepareNextGeneration || m_preparedLeaseInvalidated
        || !m_preparedContext || *m_preparedContext != decisionContext()) {
        return false;
    }
    const std::int64_t expiry = preparedSourceExpiryMs();
    if (expiry <= 0) return false;
    const Track &candidate = m_queue.at(row);
    if (!candidate.hasServiceSource() || candidate.queueOccurrenceId != m_preparedOccurrenceId
        || isDsdTrack(candidate) || isDsdTrack(m_currentTrack)
        || isDsdCodec(m_preparedSource.actualRendition.codec) || isDsdCodec(m_activeSource.actualRendition.codec)
        || m_preparedSource.requestedRendition != m_qualityPolicy.requested
        || !m_mediaResolver->sourceIsCurrent(m_preparedSource)
        || !sourceMatchesOccurrence(m_preparedSource, candidate)
        || !m_backend->canArmServiceHandoff()) {
        return false;
    }
    if (const auto key = serviceSourceKey(candidate); key && m_sourceBreaker.isOpen(*key, monotonicNowMs())) {
        return false;
    }
    const std::int64_t duration = m_backend->duration() > 0 ? m_backend->duration() : m_currentTrack.durationMs;
    if (duration <= 0) return false;
    const std::int64_t remaining = std::max<std::int64_t>(0, duration - m_backend->position());
    if (!armed && remaining > kPreparedRefreshWindowMs) return false;
    const std::int64_t requiredUntil = nowMs() + remaining + kSourceExpiryMarginMs;
    return expiry <= requiredUntil + kArmedRefreshLeadMs;
}

void PlayerCore::schedulePreparedRefreshTimer()
{
    m_preparedRefreshTimer.stop();
    if (!m_serviceHandoff || m_serviceHandoff->admitting || m_serviceHandoff->refreshing
        || m_preparedRefreshFailed || m_preparedRefreshCount >= kMaxPreparedRefreshes) {
        return;
    }
    const std::int64_t expiry = preparedSourceExpiryMs();
    if (expiry <= 0) return;
    const std::int64_t duration = m_backend->duration() > 0 ? m_backend->duration() : m_currentTrack.durationMs;
    if (duration <= 0) return;
    const std::int64_t remaining = std::max<std::int64_t>(0, duration - m_backend->position());
    const std::int64_t refreshAt = expiry - remaining - kSourceExpiryMarginMs - kArmedRefreshLeadMs;
    const std::int64_t delayMs = std::clamp<std::int64_t>(refreshAt - nowMs(), 0, std::numeric_limits<int>::max());
    m_preparedRefreshTimer.start(static_cast<int>(delayMs));
}

void PlayerCore::refreshPreparedSource(bool keepAdmittedHandoff)
{
    const int row = m_preparedNext.index;
    if (!m_mediaResolver || m_preparedRefreshRequest || m_prepareResolveRequest
        || row < 0 || row >= std::ssize(m_queue)) {
        return;
    }
    const Track candidate = m_queue.at(row);
    if (!candidate.hasServiceSource() || candidate.queueOccurrenceId != m_preparedOccurrenceId) {
        return;
    }
    if (keepAdmittedHandoff) {
        if (!m_serviceHandoff) return;
        const auto handoffGen = m_serviceHandoff->generation;
        m_backend->withdrawServiceHandoff();
        if (!m_serviceHandoff || m_serviceHandoff->generation != handoffGen) {
            return;
        }
        m_serviceHandoff->refreshing = true;
    }
    m_preparedRefreshTimer.stop();
    cancelDeeperPrefetch();
    const auto check = std::exchange(m_preparedCheckRequest, 0);
    if (check) m_mediaResolver->cancel(check);

    const std::uint64_t generation = m_prepareNextGeneration;
    if (!m_preparedOpeningKey.empty()) {
        if (m_preparedSource.lease.valid()) {
            m_backend->purgeServiceOpenings(toStd(m_preparedSource.lease.extensionId),
                                            toStd(m_preparedSource.lease.connectionId),
                                            toStd(m_preparedSource.lease.leaseId));
        } else {
            m_backend->discardPreparedServiceOpening();
        }
    }
    m_preparedOpeningKey.clear();
    if (const auto reservation = std::exchange(m_preparedReadReservation, 0)) {
        endReadReservation(reservation);
    }
    const MediaLease previousLease = m_preparedSource.lease;
    m_preparedSource = {};
    m_preparedLeaseChecked = false;
    ++m_preparedRefreshCount;
    if (previousLease.valid()) {
        m_mediaResolver->releaseLease(previousLease);
    }
    if (generation != m_prepareNextGeneration || candidate.queueOccurrenceId != m_preparedOccurrenceId
        || m_preparedLeaseInvalidated) {
        if (m_serviceHandoff && m_serviceHandoff->refreshing) {
            disarmServiceHandoff("unavailable");
        }
        return;
    }

    m_preparedResolveExtensionId.clear();
    m_preparedResolveConnectionId.clear();
    if (const auto route = m_mediaResolver->trackRoute(candidate)) {
        if (route->status != ServiceRouteResult::Status::Routed
            || !m_mediaResolver->playbackWaitReason(candidate, *route).empty()) {
            m_preparedRefreshFailed = true;
            if (m_serviceHandoff && m_serviceHandoff->refreshing) {
                disarmServiceHandoff("unavailable");
            }
            return;
        }
        m_preparedResolveExtensionId = route->extensionId;
        m_preparedResolveConnectionId = m_mediaResolver->routedConnection(*route);
    } else if (const auto ref = MediaRef::fromUri(candidate.path)) {
        m_preparedResolveExtensionId = ref->extensionId;
        m_preparedResolveConnectionId = candidate.extensionConnectionId;
    }

    const PlayerCoreGuard guard{this, m_alive.token()};
    MediaResolver *resolver = m_mediaResolver;
    const auto completed = std::make_shared<bool>(false);
    const auto request = m_mediaResolver->resolve(candidate, ResolvePurpose::Revalidate, m_qualityPolicy,
        [guard, resolver, completed, generation, candidate](Async::Result<PlayableSource> result) {
            *completed = true;
            if (!guard || generation != guard->m_prepareNextGeneration
                || candidate.queueOccurrenceId != guard->m_preparedOccurrenceId
                || guard->m_preparedLeaseInvalidated) {
                if (result.ok() && result.value->lease.valid() && resolver)
                    resolver->releaseLease(result.value->lease);
                return;
            }
            guard->m_preparedRefreshRequest = 0;
            guard->m_preparedResolveExtensionId.clear();
            guard->m_preparedResolveConnectionId.clear();
            if (!result.ok() || !guard->sourceUsable(*result.value)
                || !resolver->sourceIsCurrent(*result.value)
                || !guard->sourceMatchesOccurrence(*result.value, candidate)
                || result.value->requestedRendition != guard->m_qualityPolicy.requested) {
                if (result.ok() && result.value->lease.valid() && resolver)
                    resolver->releaseLease(result.value->lease);
                guard->m_preparedRefreshFailed = true;
                if (guard->m_serviceHandoff && guard->m_serviceHandoff->refreshing) {
                    guard->disarmServiceHandoff("unavailable");
                }
                return;
            }
            guard->m_preparedSource = *result.value;
            guard->m_preparedLeaseInvalidated = false;
            guard->m_preparedLeaseChecked = true;
            const std::int64_t duration = guard->m_backend->duration() > 0
                ? guard->m_backend->duration() : guard->m_currentTrack.durationMs;
            const std::int64_t remaining = std::max<std::int64_t>(0, duration - guard->m_backend->position());
            const std::int64_t requiredUntil = guard->nowMs() + remaining + kSourceExpiryMarginMs;
            const std::int64_t newExpiry = guard->preparedSourceExpiryMs();
            if (newExpiry > 0 && newExpiry <= requiredUntil + kArmedRefreshLeadMs) {
                guard->m_preparedRefreshFailed = true;
            }
            if (newExpiry > 0 && newExpiry <= requiredUntil) {
                if (guard->m_serviceHandoff && guard->m_serviceHandoff->refreshing) {
                    guard->disarmServiceHandoff("unavailable");
                }
                return;
            }
            const auto reservation = resolver->beginRead(guard->m_preparedSource, true);
            if (!reservation) {
                guard->m_preparedRefreshFailed = true;
                if (guard->m_serviceHandoff && guard->m_serviceHandoff->refreshing) {
                    guard->disarmServiceHandoff("unavailable");
                }
                return;
            }
            auto info = makeServiceStreamInfo(candidate, guard->m_preparedSource, false);
            guard->m_preparedOpeningKey = std::string(info.openingKey);
            guard->m_preparedReadReservation = *reservation;
            guard->m_activeReadReservations.insert_or_assign(*reservation, std::string(info.extensionId));
            const PlayerCoreGuard owner = guard;
            auto *loop = owner->m_loop;
            info.readFinished = [owner, loop, token = *reservation] {
                if (!owner || loop == nullptr) return;
                muzaiten::native::postGuarded(*loop, owner.alive, [self = owner.ptr, token] {
                    self->endReadReservation(token);
                });
            };
            guard->m_backend->prepareServiceOpening(toStd(guard->m_preparedSource.url), info, false);
            guard->maybeArmServiceHandoff();
        });
    if (!*completed) m_preparedRefreshRequest = request;
}

bool PlayerCore::serviceHandoffEligible() const
{
    const int row = m_preparedNext.index;
    if (!m_currentFirstAudioRendered || !m_mediaResolver || m_preparedOpeningKey.empty()
        || m_stopAfterMode != StopAfterMode::None || repeatsSong()
        || row < 0 || row >= std::ssize(m_queue) || m_preparedNext.radioPick || !m_preparedNext.injected.path.empty()
        || m_preparedSourceGeneration != m_prepareNextGeneration || m_preparedLeaseInvalidated
        || !m_preparedContext || *m_preparedContext != decisionContext()) return false;
    const Track &candidate = m_queue.at(row);
    const std::int64_t duration = m_backend->duration() > 0 ? m_backend->duration() : m_currentTrack.durationMs;
    const std::int64_t remaining = std::max<std::int64_t>(0, duration - m_backend->position());
    const auto requiredUntil = nowMs() + remaining + kSourceExpiryMarginMs;
    const auto coversBoundary = [requiredUntil](std::int64_t expiry) { return !expiry || expiry > requiredUntil; };
    return duration > 0 && remaining <= kServiceHandoffArmWindowMs && coversBoundary(m_preparedSource.expiresAtMs)
        && coversBoundary(m_preparedSource.lease.expiresAtMs)
        && candidate.hasServiceSource() && candidate.queueOccurrenceId == m_preparedOccurrenceId
        && !isDsdTrack(candidate) && !isDsdTrack(m_currentTrack)
        && !isDsdCodec(m_preparedSource.actualRendition.codec) && !isDsdCodec(m_activeSource.actualRendition.codec)
        && m_preparedSource.requestedRendition == m_qualityPolicy.requested
        && m_mediaResolver->sourceIsCurrent(m_preparedSource)
        && sourceMatchesOccurrence(m_preparedSource, candidate)
        && m_backend->preparedServiceOpeningUsable(toStd(m_preparedSource.url), toStd(m_preparedOpeningKey))
        && m_backend->canArmServiceHandoff();
}

void PlayerCore::maybeArmServiceHandoff()
{
    if (m_serviceHandoff) {
        if (m_serviceHandoff->admitting) return;
        if (m_serviceHandoff->refreshing) {
            if (m_preparedRefreshRequest != 0) {
                if (!m_backend->canArmServiceHandoff()
                    || !m_preparedContext || *m_preparedContext != decisionContext()) {
                    disarmServiceHandoff("unavailable");
                }
                return;
            }
            if (serviceHandoffEligible()) {
                const auto generation = ++m_handoffGeneration;
                const auto attempt = m_serviceHandoff->attempt;
                m_serviceHandoff->generation = generation;
                m_preparedSource.timingAttempt = attempt;
                recordAcceptedHandle(m_preparedSource);
                if (!m_mediaResolver->promoteSource(m_preparedSource)
                    || !m_backend->armServiceHandoff(generation, attempt)) {
                    m_handoffRefused = true;
                    disarmServiceHandoff("unavailable");
                    return;
                }
                m_serviceHandoff->refreshing = false;
                schedulePreparedRefreshTimer();
                PlaybackTiming::record(attempt, PlaybackTiming::attemptToken(attempt),
                                       "gapless-armed", true, "refreshed");
                return;
            }
            if (!m_preparedOpeningKey.empty() && m_backend->canArmServiceHandoff()
                && m_stopAfterMode == StopAfterMode::None && !repeatsSong()
                && !m_preparedLeaseInvalidated && m_preparedSourceGeneration == m_prepareNextGeneration
                && m_preparedContext && *m_preparedContext == decisionContext()
                && !m_backend->preparedServiceOpeningUsable(toStd(m_preparedSource.url), toStd(m_preparedOpeningKey))) {
                return;
            }
            disarmServiceHandoff("unavailable");
            return;
        }
        if (m_backend->canArmServiceHandoff()) {
            if (preparedSourceNeedsRefresh(/*armed=*/true)) {
                refreshPreparedSource(/*keepAdmittedHandoff=*/true);
                return;
            }
            if (!serviceHandoffEligible())
                disarmServiceHandoff("unavailable");
        }
        return;
    }
    if (preparedSourceNeedsRefresh(/*armed=*/false)) {
        refreshPreparedSource(/*keepAdmittedHandoff=*/false);
        return;
    }
    if (m_handoffRefused || !serviceHandoffEligible()) return;
    const auto generation = ++m_handoffGeneration;
    const auto attempt = PlaybackTiming::request();
    m_serviceHandoff = ServiceHandoff{generation, attempt, {}, /*admitting=*/true, /*refreshing=*/false};
    m_preparedSource.timingAttempt = attempt;
    const Track track = m_queue.at(m_preparedNext.index);
    recordAcceptedHandle(m_preparedSource);
    const auto event = m_mediaResolver->requiresPlaybackAdmission(track)
        ? std::optional(m_sessionTracker->prepareGaplessStart(track, m_preparedSource, ++m_playbackSessionGeneration))
        : std::nullopt;
    const PlayerCoreGuard guard{this, m_alive.token()};
    const auto ready = [guard, generation, attempt, event](bool ok, const std::string &problem) {
        if (event) PlaybackTiming::mark(attempt, "durable-start-committed", ok);
        if (!guard) return;
        if (!guard->m_serviceHandoff || guard->m_serviceHandoff->generation != generation) {
            if (event && ok) guard->m_sessionTracker->settleAdmittedStart(*event, PlaybackSessionEvent::EndReason::Replaced);
            return;
        }
        guard->m_serviceHandoff->admitting = false;
        if (ok) guard->m_serviceHandoff->admitted = event;
        if (!ok || !problem.empty()) {
            guard->m_handoffRefused = true;
            guard->disarmServiceHandoff("admission-failed");
            return;
        }
        if (guard->preparedSourceNeedsRefresh(/*armed=*/true)) {
            guard->refreshPreparedSource(/*keepAdmittedHandoff=*/true);
            return;
        }
        if (!guard->serviceHandoffEligible()
            || !guard->m_mediaResolver->promoteSource(guard->m_preparedSource)
            || !guard->m_backend->armServiceHandoff(generation, attempt)) {
            guard->m_handoffRefused = true;
            guard->disarmServiceHandoff("unavailable");
            return;
        }
        guard->schedulePreparedRefreshTimer();
        PlaybackTiming::record(attempt, PlaybackTiming::attemptToken(attempt), "gapless-armed", true, "prepared");
    };
    if (event) {
        PlaybackTiming::mark(attempt, "durable-start-submitted");
        m_mediaResolver->admitPlayback(*event, ready);
    } else {
        ready(true, {});
    }
}

void PlayerCore::disarmServiceHandoff(const char *reason)
{
    m_preparedRefreshTimer.stop();
    if (!m_serviceHandoff) return;
    const auto generation = m_serviceHandoff->generation;
    m_backend->withdrawServiceHandoff();
    if (!m_serviceHandoff || m_serviceHandoff->generation != generation) return;
    const auto handoff = std::exchange(m_serviceHandoff, {});
    PlaybackTiming::record(handoff->attempt, PlaybackTiming::attemptToken(handoff->attempt),
                           "gapless-disarmed", true, reason);
    if (handoff->admitted)
        m_sessionTracker->settleAdmittedStart(*handoff->admitted, PlaybackSessionEvent::EndReason::Replaced);
}

void PlayerCore::revalidatePreparedLease()
{
    if ((!m_serviceHandoff || (!m_serviceHandoff->admitting && !m_serviceHandoff->refreshing))
        && preparedSourceNeedsRefresh(m_serviceHandoff.has_value())) {
        refreshPreparedSource(m_serviceHandoff.has_value());
        return;
    }
    if (!m_mediaResolver || m_preparedCheckRequest || m_preparedRefreshRequest || m_preparedLeaseInvalidated
        || !m_preparedSource.lease.valid() || !sourceUsable(m_preparedSource)) return;
    const auto remaining = std::max<std::int64_t>(0, m_backend->duration() - m_backend->position());
    if (m_preparedSource.expiresAtMs && m_preparedSource.expiresAtMs <= nowMs() + remaining + kSourceExpiryMarginMs) return;
    const std::uint64_t generation = m_prepareNextGeneration;
    const auto lease = m_preparedSource.lease;
    const PlayerCoreGuard guard{this, m_alive.token()};
    const auto completed = std::make_shared<bool>(false);
    const auto request = m_mediaResolver->checkLease(lease,
        [guard, completed, generation, lease](Async::Result<LeaseCheckResult> result) {
            *completed = true;
            if (!guard || generation != guard->m_prepareNextGeneration
                || lease != guard->m_preparedSource.lease) return;
            guard->m_preparedCheckRequest = 0;
            guard->m_preparedLeaseChecked = result.ok() && result.value->expiresAtMs > guard->nowMs() + kSourceExpiryMarginMs;
            if (guard->m_preparedLeaseChecked) {
                guard->m_preparedSource.expiresAtMs = result.value->expiresAtMs;
                guard->m_preparedSource.lease.expiresAtMs = result.value->expiresAtMs;
            } else if (guard->m_backend->canArmServiceHandoff()
                       && !guard->m_preparedRefreshFailed
                       && guard->m_preparedRefreshCount < kMaxPreparedRefreshes) {
                guard->refreshPreparedSource(guard->m_serviceHandoff.has_value());
            }
        });
    if (!*completed) m_preparedCheckRequest = request;
}

void PlayerCore::withdrawPendingServiceSource()
{
    if (!m_currentTrack.hasServiceSource()) return;
    if (m_pendingServiceStart || currentOccurrenceId() != m_currentTrack.queueOccurrenceId) return;
    if (!m_backend->sourceStartPending() && m_backend->hasSource()) return;
    if (m_withdrawnServicePosition || m_activeSource.url.empty()) return;
    if (!m_backend->hasSource()) ++m_startGeneration;
    m_withdrawnServicePosition = seekPosition();
    publishTimebaseSnapshot(*m_withdrawnServicePosition, 0.0);
    m_backend->stop();
}

bool PlayerCore::canOpenServiceSource(const std::string &url) const
{
    return m_mediaResolver && m_sessionTracker->hasSession()
        && !m_pendingServiceStart && !m_pendingServiceResume && !m_activeLeaseInvalidated
        && m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)
        && m_currentTrack.hasServiceSource() && currentOccurrenceId() == m_currentTrack.queueOccurrenceId
        && url == m_activeSource.url && sourceUsable(m_activeSource)
        && sourceMatchesOccurrence(m_activeSource, m_queue.at(m_queueIndex))
        && m_mediaResolver->sourceIsCurrent(m_activeSource);
}

void PlayerCore::recoverServiceSource(std::int64_t positionMs, bool playing)
{
    if (!m_currentTrack.hasServiceSource() || currentOccurrenceId() != m_currentTrack.queueOccurrenceId
        || !playbackStallReason().empty()) return;
    positionMs = m_withdrawnServicePosition.value_or(positionMs);
    m_withdrawnServicePosition = positionMs;
    if (m_pendingServiceResume) {
        m_pendingServiceResume = ServiceResume{positionMs, playing};
    } else {
        revalidateAndResumeActive(positionMs, playing);
    }
}

void PlayerCore::handleServiceContinuationStalled(bool terminal)
{
    if (!terminal) return;
    if (!m_currentTrack.hasServiceSource() || currentOccurrenceId() != m_currentTrack.queueOccurrenceId
        || !playbackStallReason().empty()) {
        return;
    }

    const std::string occId = m_currentTrack.queueOccurrenceId;
    const std::int64_t pos = std::max<std::int64_t>(0, m_backend->resumePosition());
    const bool playing = m_backend->state() == PlaybackBackend::State::Playing || m_backend->sourceStartPending();

    if (m_continuationRecoveryOccurrenceId != occId) {
        m_continuationRecoveryOccurrenceId = occId;
        m_continuationRecoveryCount = 0;
        m_continuationRecoveryPositionMs = -1;
    }

    const bool sameSpotRepeat = m_continuationRecoveryCount > 0
        && m_continuationRecoveryPositionMs >= 0
        && std::abs(pos - m_continuationRecoveryPositionMs) < 3000;
    const bool canRecover = m_mediaResolver != nullptr
        && m_continuationRecoveryCount < 2
        && !sameSpotRepeat;

    if (canRecover) {
        ++m_continuationRecoveryCount;
        m_continuationRecoveryPositionMs = pos;
        m_withdrawnServicePosition.reset();
        publishTimebaseSnapshot(pos, 0.0);
        m_backend->stop();
        recoverServiceSource(pos, playing);
        return;
    }

    cancelMediaResolution();
    const auto generation = m_startGeneration;
    const std::string reason = std::string("Stream connection closed unexpectedly");
    m_sessionTracker->end(PlaybackSessionEvent::EndReason::Error, std::string("stream_truncated"));
    if (generation != m_startGeneration) return;
    const auto &lease = m_activeSource.lease;
    const PlaybackStall stall{
        m_currentTrack.queueOccurrenceId,
        std::string("stream_truncated"),
        reason,
        m_activeSource.extensionId.empty() ? lease.extensionId : m_activeSource.extensionId,
        m_activeSource.connectionId.empty() ? lease.connectionId : m_activeSource.connectionId,
        lease.leaseId,
    };
    releaseActiveLease();
    if (generation != m_startGeneration) return;
    releasePreparedLease();
    if (generation != m_startGeneration) return;
    m_activeSource = {};
    m_pendingStagedStartPath.clear();
    m_playbackError = {};
    m_playbackStall = stall;
    disarmStopAfter(/*restoreGaplessPreparation=*/false);
    publishTimebaseSnapshot(pos, 0.0);
    m_backend->stop();
    if (generation == m_startGeneration) playbackStallChanged();
}

void PlayerCore::revalidateAndResumeActive(std::int64_t resumePositionMs, bool playing)
{
    if (!m_mediaResolver || m_queueIndex < 0 || m_queueIndex >= std::ssize(m_queue)) return;
    Track track = m_queue.at(m_queueIndex);
    if (!track.hasServiceSource()) return;
    if (!m_sessionTracker->hasSession()) {
        startAt(m_queueIndex, {true, !playing, false, 0, -1, /*preservePlayInstance=*/true},
                false, false, ResolvePurpose::Play);
        return;
    }
    const auto attempt = PlaybackTiming::request();
    const std::string connection = m_activeSource.connectionId;
    m_activeResolveExtensionId = !m_activeSource.extensionId.empty()
        ? m_activeSource.extensionId : m_activeSource.lease.extensionId;
    m_activeResolveConnectionId = connection;
    const std::uint64_t generation = ++m_startGeneration;
    m_pendingServiceResume = ServiceResume{resumePositionMs, playing};
    publishTimebaseSnapshot(resumePositionMs, 0.0);
    const auto prevResolve = std::exchange(m_resolveRequest, 0);
    if (prevResolve) m_mediaResolver->cancel(prevResolve);
    releaseActiveLease();
    const std::string occurrenceId = track.queueOccurrenceId;
    const PlayerCoreGuard guard{this, m_alive.token()};
    MediaResolver *resolver = m_mediaResolver;
    const auto completed = std::make_shared<bool>(false);
    const auto req = m_mediaResolver->resolve(track, ResolvePurpose::Revalidate, m_qualityPolicy,
        [guard, resolver, completed, generation, occurrenceId, track, connection, attempt]
        (Async::Result<PlayableSource> result) {
            *completed = true;
            if (!guard || generation != guard->m_startGeneration
                || guard->currentOccurrenceId() != occurrenceId) {
                if (result.ok() && result.value->lease.valid() && resolver)
                    resolver->releaseLease(result.value->lease);
                return;
            }
            guard->m_resolveRequest = 0;
            const auto pending = std::exchange(guard->m_pendingServiceResume, std::nullopt);
            const auto [position, shouldPlay] = *pending;
            if (!result.ok() || !guard->sourceUsable(*result.value) || result.value->connectionId != connection
                || !guard->sourceMatchesOccurrence(*result.value, guard->m_queue.at(guard->m_queueIndex))
                || !resolver->sourceIsCurrent(*result.value)) {
                PlaybackTiming::mark(attempt, "handle-accepted", false);
                if (result.ok() && result.value->lease.valid() && resolver)
                    resolver->releaseLease(result.value->lease);
                const std::string code = !result.ok() && !result.error.code.empty()
                    ? result.error.code : std::string("lease_unavailable");
                if (code == std::string("storage_unavailable")) {
                    guard->trackStartSkipped(track, result.error.message.empty()
                        ? std::string("Extension report storage is unavailable") : result.error.message, {});
                    guard->m_backend->stop();
                    return;
                }
                guard->m_withdrawnServicePosition.reset();
                guard->m_sessionTracker->end(PlaybackSessionEvent::EndReason::Error, code);
                guard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Ended);
                guard->m_backend->stop();
                const bool needsAccount = code == std::string("needs_sign_in")
                    || code == std::string("auth_expired") || code == std::string("choose_account");
                if (needsAccount) {
                    const std::string message = result.error.message.empty()
                        ? std::string("Sign-in required. Open Accounts and activity to connect or sign in.")
                        : result.error.message;
                    guard->m_playbackError = {track.queueOccurrenceId, code, message};
                    guard->playbackStallChanged();
                    guard->trackStartBlocked(message);
                } else {
                    guard->trackStartSkipped(track, result.error.message.empty()
                        ? std::string("Extension stream lease could not be revalidated")
                        : result.error.message, code);
                }
                return;
            }
            if (!guard->m_sessionTracker->hasSession()) {
                if (result.value->lease.valid()) resolver->releaseLease(result.value->lease);
                guard->startAt(guard->m_queueIndex, {true, !shouldPlay, false, 0, -1, /*preservePlayInstance=*/true},
                               false, false, ResolvePurpose::Play);
                return;
            }
            guard->m_withdrawnServicePosition.reset();
            if (!result.value->local && !result.value->extensionId.empty()) {
                guard->m_sourceBreaker.recordSuccess(PlaybackSourceKey{result.value->extensionId, result.value->connectionId});
            }
            result.value->timingAttempt = attempt;
            recordAcceptedHandle(*result.value);
            const auto previousQuality = guard->m_activeSource.unverifiedRenditionFor(guard->m_currentTrack);
            guard->m_activeSource = *result.value;
            guard->m_activeLeaseInvalidated = false;
            const auto updated = guard->applyResolvedSourceMetadata(guard->m_activeSource);
            if (guard->m_currentTrack.hasServiceSource()) {
                if (updated.rowChanged
                    || previousQuality != guard->m_activeSource.unverifiedRenditionFor(guard->m_currentTrack))
                    guard->currentTrackUpdated(guard->m_currentTrack);
                if (updated.metadataBackfilled) guard->extensionTrackMetadataBackfilled(guard->m_currentTrack);
            }
            guard->m_inOutputSwitch = true;
            const auto clearOutputSwitch = muzaiten::native::makeScopeGuard([guard] {
                if (guard) guard->m_inOutputSwitch = false;
            });
            guard->m_sessionTracker->beginOutputSwitch(position);
            guard->m_sessionTracker->updateSource(guard->m_activeSource);
            guard->serviceArtworkSourceChanged();
            if (shouldPlay) guard->consumePendingStagedStart();
            if (generation != guard->m_startGeneration) return;
            guard->m_firstAudioAttempt = attempt;
            guard->m_backend->setTimingAttempt(attempt);
            guard->m_backend->setSourceIdentity(toStd(track.path), toStd(guard->m_activeSource.url));
            guard->m_backend->setServiceStreamInfo(
                toStd(guard->m_activeSource.url),
                makeServiceStreamInfo(guard->m_currentTrack, guard->m_activeSource, position > 0));
            const bool admitResume = shouldPlay && guard->needsResumeAdmission();
            if (shouldPlay && !admitResume) guard->m_backend->play(toStd(guard->m_activeSource.url));
            else guard->m_backend->loadPaused(toStd(guard->m_activeSource.url));
            if (generation != guard->m_startGeneration) return;
            if (position > 0) guard->m_backend->seek(position);
            guard->m_sessionTracker->finishOutputSwitch(position);
            guard->m_inOutputSwitch = false;
            guard->m_playInstancePositionMs = std::max<std::int64_t>(0, position);
            if (shouldPlay && !admitResume) {
                if (guard->m_playInstanceHasRenderedAudio || guard->m_currentFirstAudioRendered) {
                    guard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Audible);
                    guard->publishTimebaseSnapshot(std::max<std::int64_t>(0, position), 1.0);
                }
            } else if (!shouldPlay) {
                guard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Paused);
            }
            guard->m_pausedAtMs = shouldPlay ? 0 : guard->nowMs();
            if (admitResume) guard->resumeActiveSource();
            guard->prepareNext();
            if (guard && generation == guard->m_startGeneration)
                guard->outputSwitchResumed(guard->m_currentTrack, position, shouldPlay);
        }, attempt);
    if (!*completed) m_resolveRequest = req;
}

void PlayerCore::onLeaseInvalidated(const std::string &extensionId, const std::string &connectionId,
                                    const std::string &leaseId, const std::string &reason)
{
    if (extensionId.empty()) return;
    cancelDeeperPrefetch();
    if (m_preparedSource.extensionId == extensionId
        && (connectionId.empty() || connectionId == m_preparedSource.connectionId)
        && (leaseId.empty() || leaseId == m_preparedSource.lease.leaseId))
        disarmServiceHandoff("lease");
    m_backend->purgeServiceOpenings(toStd(extensionId), toStd(connectionId), toStd(leaseId));
    const auto bootRef = m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)
        ? MediaRef::fromUri(m_queue.at(m_queueIndex).path) : std::nullopt;
    if ((!m_bootSource.extensionId.empty() && m_bootSource.extensionId == extensionId
         && (connectionId.empty() || m_bootSource.connectionId == connectionId)
         && (leaseId.empty() || m_bootSource.lease.leaseId == leaseId))
        || (m_bootResolveRequest && leaseId.empty() && bootRef && bootRef->extensionId == extensionId
            && (connectionId.empty() || m_queue.at(m_queueIndex).extensionConnectionId.empty()
                || m_queue.at(m_queueIndex).extensionConnectionId == connectionId))) releaseBootPrefetch();
    const auto matchesTarget = [&](const std::string &targetExt, const std::string &targetConn) {
        if (targetExt != extensionId) return false;
        return connectionId.empty() || targetConn.empty() || targetConn == connectionId;
    };
    const auto sourceExt = [](const PlayableSource &src) {
        return !src.extensionId.empty() ? src.extensionId : src.lease.extensionId;
    };
    const auto sourceConn = [](const PlayableSource &src) {
        return !src.connectionId.empty() ? src.connectionId : src.lease.connectionId;
    };

    const bool routeInvalidated = reason == std::string("extension_disabled")
        || reason == std::string("signed_out")
        || reason == std::string("connection_removed")
        || reason == std::string("connection_replaced");
    if ((routeInvalidated || !leaseId.empty())
        && matchesTarget(m_playbackStall.extensionId, m_playbackStall.connectionId)
        && (leaseId.empty() || leaseId == m_playbackStall.leaseId)) {
        clearPlaybackStall();
    }

    // Check prepared next source first.
    const std::string prepExt = sourceExt(m_preparedSource);
    const bool preparedMatchesExt = !prepExt.empty()
        ? matchesTarget(prepExt, sourceConn(m_preparedSource))
        : ((m_prepareResolveRequest != 0 || m_preparedRefreshRequest != 0)
           && matchesTarget(m_preparedResolveExtensionId, m_preparedResolveConnectionId));
    const bool preparedMatchesLease = leaseId.empty()
        || (m_preparedSource.lease.valid() && m_preparedSource.lease.leaseId == leaseId);
    if (preparedMatchesExt && preparedMatchesLease) {
        m_preparedRefreshTimer.stop();
        disarmServiceHandoff("lease");
        const auto pending = std::exchange(m_prepareResolveRequest, 0);
        const auto refresh = std::exchange(m_preparedRefreshRequest, 0);
        m_preparedResolveExtensionId.clear();
        m_preparedResolveConnectionId.clear();
        ++m_prepareNextGeneration;
        if (m_mediaResolver && pending) m_mediaResolver->cancel(pending);
        if (m_mediaResolver && refresh) m_mediaResolver->cancel(refresh);
        const auto check = std::exchange(m_preparedCheckRequest, 0);
        if (m_mediaResolver && check) m_mediaResolver->cancel(check);
        if (const auto reservation = std::exchange(m_preparedReadReservation, 0)) {
            endReadReservation(reservation);
        }
        m_preparedSource.lease = {};
        m_preparedSource.url.clear();
        m_preparedOpeningKey.clear();
        m_preparedLeaseInvalidated = true;
        m_preparedLeaseChecked = false;
        m_preparedRefreshFailed = false;
        m_preparedRefreshCount = 0;
        m_backend->prepareNext({});
    }

    // Cancel a pending unqueued injected extension start if its extension or
    // connection was disabled or disconnected before admission completed.
    if (m_pendingInjectedServiceStart && routeInvalidated) {
        if (matchesTarget(m_pendingInjectedServiceStart->routedExtensionId,
                          m_pendingInjectedServiceStart->routedConnectionId)) {
            cancelPendingInjectedServiceStart();
        }
    }

    // Check active source or in-flight active resolve. Unrelated local or
    // other-extension/other-connection playback continues untouched.
    const std::string activeExt = sourceExt(m_activeSource);
    const bool activeMatchesExt = !activeExt.empty()
        ? matchesTarget(activeExt, sourceConn(m_activeSource))
        : ((m_resolveRequest != 0 || m_pendingServiceStart || m_pendingServiceResume)
           && matchesTarget(m_activeResolveExtensionId, m_activeResolveConnectionId));
    const bool activeMatchesLease = leaseId.empty()
        || (m_activeSource.lease.valid() && m_activeSource.lease.leaseId == leaseId);
    if (!activeMatchesExt || !activeMatchesLease) return;
    clearServiceArtworkSource();

    if (reason == std::string("extension_exited")) {
        // Helper failure or upstream outage must never stop active playback.
        if (m_backend->state() != PlaybackBackend::State::Playing || m_backend->sourceStartPending()) {
            withdrawPendingServiceSource();
        }
        m_activeSource.lease = {};
        m_activeLeaseInvalidated = true;
        return;
    }

    if (routeInvalidated) {
        cancelMediaResolution();
        m_activeSource = {};
        m_activeLeaseInvalidated = true;
        m_sessionTracker->end(reason == std::string("extension_disabled")
            ? PlaybackSessionEvent::EndReason::Disabled
            : PlaybackSessionEvent::EndReason::Stopped);
        m_pendingStagedStartPath.clear();
        disarmStopAfter(/*restoreGaplessPreparation=*/false);
        transitionPlayInstanceState(muzaiten::PlayInstanceState::Ended);
        m_backend->prepareNext({});
        m_backend->stop();
        return;
    }

    // Extension-originated invalidation of an active lease (revoked/expired/etc.).
    m_activeSource.lease = {};
    m_activeLeaseInvalidated = true;
    if (m_backend->state() == PlaybackBackend::State::Playing && !m_backend->sourceStartPending()) {
        revalidateAndResumeActive(std::max<std::int64_t>(0, m_backend->position()), true);
    } else {
        withdrawPendingServiceSource();
    }
}

void PlayerCore::resumeCurrentAfterOutputSwitch(int index, std::int64_t positionMs, bool playing)
{
    if (index < 0 || index >= std::ssize(m_queue)) return;
    const Track track = m_queue.at(index);
    if (index != m_queueIndex || m_currentTrack.queueOccurrenceId.empty()
        || track.queueOccurrenceId != m_currentTrack.queueOccurrenceId) {
        playAt(index, false, !playing, false, false);
        return;
    }
    if (track.hasServiceSource()) {
        if (!canOpenServiceSource(m_activeSource.url)) {
            recoverServiceSource(std::max<std::int64_t>(0, positionMs), playing);
            return;
        }
        const std::uint64_t generation = m_startGeneration;
        m_inOutputSwitch = true;
        const auto clearOutputSwitch = muzaiten::native::makeScopeGuard([this] { m_inOutputSwitch = false; });
        m_sessionTracker->beginOutputSwitch(positionMs);
        m_backend->setSourceIdentity(toStd(track.path), toStd(m_activeSource.url));
        m_backend->setServiceStreamInfo(
            toStd(m_activeSource.url),
            makeServiceStreamInfo(m_currentTrack, m_activeSource, positionMs > 0));
        if (playing) m_backend->play(toStd(m_activeSource.url));
        else m_backend->loadPaused(toStd(m_activeSource.url));
        if (positionMs > 0) m_backend->seek(positionMs);
        m_sessionTracker->finishOutputSwitch(positionMs);
        m_inOutputSwitch = false;
        m_playInstancePositionMs = std::max<std::int64_t>(0, positionMs);
        if (playing) {
            if (m_playInstanceHasRenderedAudio) {
                transitionPlayInstanceState(muzaiten::PlayInstanceState::Audible);
                publishTimebaseSnapshot(std::max<std::int64_t>(0, positionMs), 1.0);
            }
        } else {
            transitionPlayInstanceState(muzaiten::PlayInstanceState::Paused);
        }
        prepareNext();
        if (generation == m_startGeneration && currentOccurrenceId() == track.queueOccurrenceId)
            outputSwitchResumed(m_currentTrack, std::max<std::int64_t>(0, positionMs), playing);
        return;
    }
    const std::string playbackPath = resolvePath(track);
    if (playbackPath.empty()) {
        playAt(index, false, !playing, false, false);
        return;
    }
    const PlaybackStartPlan plan = m_playbackStartPlanner
        ? m_playbackStartPlanner(track) : PlaybackStartPlan{};
    if (plan.action != PlaybackStartPlan::Action::Normal && plan.action != PlaybackStartPlan::Action::NativeDsd) {
        startAt(index, {false, !playing, false, 0, -1, /*preservePlayInstance=*/true},
                false, false, ResolvePurpose::Play);
        return;
    }
    const std::uint64_t generation = m_startGeneration;
    m_inOutputSwitch = true;
    const auto clearOutputSwitch = muzaiten::native::makeScopeGuard([this] { m_inOutputSwitch = false; });
    m_sessionTracker->beginOutputSwitch(positionMs);
    m_backend->setOutputMode(plan.action == PlaybackStartPlan::Action::NativeDsd
                                 ? PlaybackBackend::OutputMode::NativeDsd
                                 : PlaybackBackend::OutputMode::Normal,
                             toStd(plan.device));
    const std::string url = localFileUrl(playbackPath);
    m_activeSource = localSource(url);
    m_backend->setSourceIdentity(toStd(track.path), toStd(url));
    m_playRequested = playing;
    if (playing) m_backend->play(toStd(url));
    else m_backend->loadPaused(toStd(url));
    if (positionMs > 0) m_backend->seek(positionMs);
    m_sessionTracker->finishOutputSwitch(positionMs);
    m_inOutputSwitch = false;
    m_playInstancePositionMs = std::max<std::int64_t>(0, positionMs);
    if (playing) {
        if (m_playInstanceHasRenderedAudio) {
            transitionPlayInstanceState(muzaiten::PlayInstanceState::Audible);
            publishTimebaseSnapshot(std::max<std::int64_t>(0, positionMs), 1.0);
        }
    } else {
        transitionPlayInstanceState(muzaiten::PlayInstanceState::Paused);
    }
    prepareNext();
    if (generation == m_startGeneration && currentOccurrenceId() == track.queueOccurrenceId)
        outputSwitchResumed(m_currentTrack, std::max<std::int64_t>(0, positionMs), playing);
}

void PlayerCore::cancelMediaResolution()
{
    m_resumeAfterAdmission.reset();
    disarmServiceHandoff("replacement");
    ++m_startGeneration;
    ++m_prepareNextGeneration;
    m_pendingServiceStart.reset();
    m_routeWait.reset();
    m_waitingInjectedStart = false;
    m_pendingServiceResume.reset();
    m_withdrawnServicePosition.reset();
    m_activeResolveExtensionId.clear();
    m_activeResolveConnectionId.clear();
    m_preparedResolveExtensionId.clear();
    m_preparedResolveConnectionId.clear();
    if (m_pendingInjectedServiceStart) {
        m_pendingInjectedServiceStart.reset();
        if (m_sessionTracker->isAdmitting()) {
            m_sessionTracker->discardDurableStart();
        }
    }
    const auto start = std::exchange(m_resolveRequest, 0);
    const auto prepared = std::exchange(m_prepareResolveRequest, 0);
    const auto prepRefresh = std::exchange(m_preparedRefreshRequest, 0);
    const auto check = std::exchange(m_leaseCheckRequest, 0);
    const auto prepCheck = std::exchange(m_preparedCheckRequest, 0);
    m_preparedRefreshTimer.stop();
    if (m_mediaResolver) {
        if (start) m_mediaResolver->cancel(start);
        if (prepared) m_mediaResolver->cancel(prepared);
        if (prepRefresh) m_mediaResolver->cancel(prepRefresh);
        if (check) m_mediaResolver->cancel(check);
        if (prepCheck) m_mediaResolver->cancel(prepCheck);
    }
}

void PlayerCore::finishPlaybackSession(PlaybackSessionEvent::EndReason reason)
{
    disarmServiceHandoff("session-ended");
    clearServiceArtworkSource();
    m_sessionTracker->end(reason);
}

std::string PlayerCore::resolvePath(const Track &track) const
{
    return m_resolvePath ? m_resolvePath(track) : track.path;
}

bool PlayerCore::acceptTrack(const Track &track) const
{
    if (track.path.empty()) return false;
    if (!m_trackGuard || m_trackGuard(track)) return true;
    muzaiten::native::logWarnf("PlayerCore rejected unadmitted track in Core mode: %s", track.path.c_str());
    return false;
}

void PlayerCore::setRandomTrackProvider(RandomTrackProvider provider)
{
    disarmServiceHandoff("provider");
    m_randomTracks = std::move(provider);
    ++m_providerRevision;
    if (m_shuffleMode == ShuffleMode::Library && m_libraryShufflePercent > 0
        && !(m_radioActive && m_preparedNext.radioDecided)) {
        m_preparedContext.reset();
    }
}

void PlayerCore::setRadioProvider(RandomTrackProvider provider, RadioPickCommit commit,
                                  RadioPickCheck canCommit)
{
    const bool hadProvider = static_cast<bool>(m_radioTracks);
    const bool hasProvider = static_cast<bool>(provider);
    disarmServiceHandoff("provider");
    m_radioTracks = std::move(provider);
    m_commitRadioPick = std::move(commit);
    m_canCommitRadioPick = std::move(canCommit);
    ++m_providerRevision;
    if (m_pendingDsdTakeover.active && m_pendingDsdTakeover.radioPick) {
        m_pendingDsdTakeover.active = false;
    }
    if (m_pendingInjectedServiceStart && m_pendingInjectedServiceStart->radioPick) {
        cancelPendingInjectedServiceStart();
    }
    // Mid-queue active Radio advances linearly without consulting the provider,
    // so replacing one installed provider with another preserves the prepared row.
    const bool activeRadioMidQueueHandled = m_radioActive
        && hadProvider && hasProvider
        && m_queueIndex >= 0 && m_queueIndex + 1 < std::ssize(m_queue)
        && !m_preparedNext.radioPick
        && m_preparedNext.radioDecided;
    if (activeRadioMidQueueHandled) {
        return;
    }
    const bool radioGoverns = m_radioActive
        && (m_shuffleMode != ShuffleMode::Off || m_queueIndex < 0 || m_queueIndex + 1 >= std::ssize(m_queue));
    const bool ambientRadioGoverns = m_shuffleMode == ShuffleMode::Radio && m_radioShufflePercent > 0;
    if (m_preparedNext.radioPick || radioGoverns || ambientRadioGoverns) {
        m_preparedContext.reset();
    }
}

void PlayerCore::playAt(int index, bool notifyScrobbler, bool startPaused,
                        bool explicitJump, bool userInitiated, ResolvePurpose purpose, std::uint64_t timingAttempt)
{
    startAt(index, {notifyScrobbler, startPaused, false, timingAttempt}, explicitJump, userInitiated, purpose);
}

void PlayerCore::playAtPosition(int index, std::int64_t positionMs, bool startPaused)
{
    startAt(index, {false, startPaused, false, 0, std::max<std::int64_t>(0, positionMs)}, false, true, ResolvePurpose::Play);
}

void PlayerCore::restoreServicePaused(int index, std::int64_t positionMs)
{
    startAt(index, {false, true, false, 0, std::max<std::int64_t>(0, positionMs)}, false, false, ResolvePurpose::Play);
}

void PlayerCore::startAt(int index, ServiceStart start, bool explicitJump, bool userInitiated, ResolvePurpose purpose)
{
    if (!start.timingAttempt) start.timingAttempt = PlaybackTiming::request(index >= 0 && index < std::ssize(m_queue));
    m_bootPrefetchEligible = false;
    m_pendingStagedStartPath.clear();
    if (index < 0 || index >= std::ssize(m_queue)) {
        return;
    }
    ++m_playbackCommandGeneration;
    cancelDeeperPrefetch();
    m_deeperBlocked = false;
    if (userInitiated || explicitJump
        || m_queue.at(index).queueOccurrenceId != m_continuationRecoveryOccurrenceId) {
        m_continuationRecoveryOccurrenceId.clear();
        m_continuationRecoveryCount = 0;
        m_continuationRecoveryPositionMs = -1;
    }
    clearPlaybackStall();
    cancelMediaResolution();
    m_startUserInitiated = userInitiated;
    if (userInitiated) m_resolutionFailures = 0;
    if (userInitiated || explicitJump) m_brokenSongsInARow = 0;
    if (userInitiated || explicitJump) m_failureStreakAnchorOccurrenceId.clear();

    // A user may move on while the status-bar takeover question is visible. The
    // timer/button callback is intentionally allowed to arrive later, but it
    // must not start the abandoned track.
    m_pendingDsdTakeover.active = false;

    if (blockServiceStart(m_queue.at(index), start, purpose, explicitJump, userInitiated))
        return;
    const int previousIndex = m_queueIndex;
    if (explicitJump && previousIndex >= 0) {
        aboutToNavigateWithoutRejecting();
    }
    m_queueIndex = index;
    if (explicitJump) {
        // A manual jump to any row (forward or backward) clears the play-next
        // batch: the user picking a new current track supersedes whatever was
        // queued to play next. Collapsing the region to m_queueIndex+1 drops the
        // play-next marking while leaving every track in its natural queue order
        // (nothing is moved). A backward jump must NOT turn the skipped tracks
        // into a new play-next span — that was misleading and is intentionally
        // not done here.
        m_playNextInsertIndex = m_queueIndex + 1;
        refreshShuffleForManualPick(previousIndex, m_queueIndex);
    } else {
        collapsePlayNextIfStale();
    }
    const std::string targetOccurrence = m_queue.at(m_queueIndex).queueOccurrenceId;
    if (!start.preservePlayInstance || m_playInstanceId.empty()
        || m_playInstanceOccurrenceId != targetOccurrence) {
        mintPlayInstance(targetOccurrence, muzaiten::PlayInstanceState::Pending,
                         start.restoredPositionMs > 0 ? start.restoredPositionMs : 0);
    }
    start.preservePlayInstance = true;
    currentIndexChanged(m_queueIndex, userInitiated);
    playNextRangeChanged();
    playCurrent(start, purpose);
}

std::string PlayerCore::playbackStallReason() const
{
    if (m_playbackStall.reason.empty() || m_playbackStall.occurrenceId != m_currentTrack.queueOccurrenceId
        || m_playbackStall.occurrenceId != currentOccurrenceId()) return {};
    return m_playbackStall.reason;
}

std::string PlayerCore::playbackErrorCode() const
{
    if (!playbackStallReason().empty()) {
        return m_playbackStall.code;
    }
    if (m_playbackError.code.empty()) return {};
    if (!m_playbackError.occurrenceId.empty()
        && m_playbackError.occurrenceId != m_currentTrack.queueOccurrenceId
        && m_playbackError.occurrenceId != currentOccurrenceId()) {
        return {};
    }
    return m_playbackError.code;
}

std::string PlayerCore::playbackErrorMessage() const
{
    if (const std::string stall = playbackStallReason(); !stall.empty()) {
        return stall;
    }
    if (m_playbackError.code.empty()) return {};
    if (!m_playbackError.occurrenceId.empty()
        && m_playbackError.occurrenceId != m_currentTrack.queueOccurrenceId
        && m_playbackError.occurrenceId != currentOccurrenceId()) {
        return {};
    }
    return m_playbackError.message;
}

void PlayerCore::clearPlaybackStall()
{
    const bool hadStall = !m_playbackStall.reason.empty();
    const bool hadError = !m_playbackError.code.empty();
    if (!hadStall && !hadError) return;
    m_playbackStall = {};
    m_playbackError = {};
    playbackStallChanged();
}

void PlayerCore::clearPlaybackError()
{
    if (m_playbackError.code.empty()) return;
    m_playbackError = {};
    playbackStallChanged();
}

std::string PlayerCore::currentOccurrenceId() const
{
    return m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)
        ? m_queue.at(m_queueIndex).queueOccurrenceId : std::string{};
}

std::string PlayerCore::playNextBoundaryOccurrenceId() const
{
    if (m_queueIndex < 0 || m_queueIndex >= std::ssize(m_queue)) {
        return {};
    }
    if (m_playNextInsertIndex <= m_queueIndex + 1 || m_playNextInsertIndex > std::ssize(m_queue)) {
        return {};
    }
    return m_queue.at(m_playNextInsertIndex - 1).queueOccurrenceId;
}

int PlayerCore::indexOfOccurrence(const std::string &occurrenceId) const
{
    if (occurrenceId.empty()) {
        return -1;
    }
    for (int i = 0; i < std::ssize(m_queue); ++i) {
        if (m_queue.at(i).queueOccurrenceId == occurrenceId) {
            return i;
        }
    }
    return -1;
}

bool PlayerCore::blockServiceStart(const Track &track, ServiceStart start, ResolvePurpose purpose,
                                   bool explicitJump, bool userInitiated, RouteWait::Kind kind,
                                   bool endSessionAsSkipped)
{
    if (!m_mediaResolver || !track.hasServiceSource()) return false;
    const auto route = m_mediaResolver->trackRoute(track);
    if (!route) return false;
    const auto wait = m_mediaResolver->playbackWaitReason(track, *route);
    if (route->status == ServiceRouteResult::Status::Routed && wait.empty()) return false;

    const auto occurrenceId = track.queueOccurrenceId;
    const bool present = currentOccurrenceId() == occurrenceId && m_currentTrack.queueOccurrenceId != occurrenceId;
    stop();
    if (!wait.empty()) {
        m_routeWait = RouteWait{occurrenceId, start, purpose, explicitJump, userInitiated,
                                kind, endSessionAsSkipped};
    } else {
        trackStartBlocked(route->message);
    }
    if (present && currentOccurrenceId() == occurrenceId) presentTrack(m_queue.at(m_queueIndex));
    return true;
}

void PlayerCore::followRouteWaitRow()
{
    if (m_routeWait && indexOfOccurrence(m_routeWait->occurrenceId) < 0) m_routeWait.reset();
}

void PlayerCore::playCurrent(ServiceStart start, ResolvePurpose purpose)
{
    if (!start.timingAttempt) start.timingAttempt = PlaybackTiming::request();
    const auto timingAttempt = start.timingAttempt;
    m_firstAudioAttempt = timingAttempt;
    m_currentFirstAudioRendered = false;
    const Track track = m_queue.at(m_queueIndex);
    if (track.path.empty()) {
        return;
    }
    if (blockServiceStart(track, start, purpose,
                          false, m_startUserInitiated,
                          start.stagedStart ? RouteWait::Kind::StagedAutoNext : RouteWait::Kind::PlayCurrent)) return;
    if (!start.preservePlayInstance || m_playInstanceId.empty()
        || m_playInstanceOccurrenceId != track.queueOccurrenceId) {
        mintPlayInstance(track.queueOccurrenceId, muzaiten::PlayInstanceState::Pending,
                         start.restoredPositionMs > 0 ? start.restoredPositionMs : 0);
        start.preservePlayInstance = true;
    }
    ++m_playbackCommandGeneration;
    PlayableSource checked;
    if (((purpose == ResolvePurpose::Revalidate && m_preparedLeaseChecked)
         || purpose == ResolvePurpose::Play) && !m_preparedLeaseInvalidated
        && m_preparedOccurrenceId == track.queueOccurrenceId && sourceUsable(m_preparedSource)
        && sourceMatchesOccurrence(m_preparedSource, track)
        && m_preparedSource.requestedRendition == m_qualityPolicy.requested
        && m_mediaResolver && m_mediaResolver->sourceIsCurrent(m_preparedSource)
        && m_backend->preparedServiceOpeningUsable(toStd(m_preparedSource.url),
            makeServiceStreamInfo(track, m_preparedSource, false).openingKey)
        && m_mediaResolver->promoteSource(m_preparedSource)) {
        checked = std::exchange(m_preparedSource, {});
    }
    if (checked.url.empty() && purpose == ResolvePurpose::Play
        && m_bootOccurrenceId == track.queueOccurrenceId && sourceUsable(m_bootSource)
        && sourceMatchesOccurrence(m_bootSource, track)
        && m_bootSource.requestedRendition == m_qualityPolicy.requested
        && m_mediaResolver && m_mediaResolver->sourceIsCurrent(m_bootSource)
        && m_backend->preparedServiceOpeningUsable(toStd(m_bootSource.url),
            makeServiceStreamInfo(track, m_bootSource, false).openingKey)
        && m_mediaResolver->promoteSource(m_bootSource)) {
        checked = std::exchange(m_bootSource, {});
        releaseBootPrefetch(true);
    } else if (!m_bootOccurrenceId.empty()) {
        const bool sameRanged = m_bootOccurrenceId == track.queueOccurrenceId
            && m_bootSource.representation.mode == StreamRepresentation::Mode::Ranged
            && m_bootSource.requestedRendition == m_qualityPolicy.requested
            && m_mediaResolver && m_mediaResolver->sourceIsCurrent(m_bootSource)
            && sourceMatchesOccurrence(m_bootSource, track);
        releaseBootPrefetch(false, sameRanged);
    }
    const auto generation = m_startGeneration;
    auto *resolver = m_mediaResolver;
    const auto superseded = [&] {
        if (generation == m_startGeneration) return false;
        if (checked.lease.valid() && resolver) resolver->releaseLease(checked.lease);
        return true;
    };
    releaseActiveLease();
    if (superseded()) return;
    const bool keepPreparedCache = checked.url.empty()
        && m_preparedOccurrenceId == track.queueOccurrenceId
        && m_preparedSource.representation.mode == StreamRepresentation::Mode::Ranged
        && m_preparedSource.requestedRendition == m_qualityPolicy.requested
        && m_mediaResolver && m_mediaResolver->sourceIsCurrent(m_preparedSource)
        && sourceMatchesOccurrence(m_preparedSource, track);
    releasePreparedLease(!checked.url.empty(), keepPreparedCache);
    if (superseded()) return;
    const auto stopPausedFailure = [&] {
        stop();
        if (currentOccurrenceId() == track.queueOccurrenceId
            && m_currentTrack.queueOccurrenceId != track.queueOccurrenceId) {
            presentTrack(m_queue.at(m_queueIndex));
        }
    };
    const bool keepPausedOnFailure = (track.hasServiceSource() && start.restoredPositionMs >= 0)
        || start.startPaused || start.stagedStart;
    if (track.hasServiceSource()) {
        if (!m_mediaResolver) {
            transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused,
                                        std::string("unresolvable"),
                                        std::string("No media resolver available"));
            trackUnresolvable(track);
            if (keepPausedOnFailure) stopPausedFailure();
            else skipCurrentTrack();
            return;
        }
        const auto preResolveSourceKey = serviceSourceKey(track);
        const bool sourceOpenBeforeResolve = checked.url.empty() && preResolveSourceKey
            && m_sourceBreaker.isOpen(*preResolveSourceKey, monotonicNowMs());
        if (sourceOpenBeforeResolve && !m_startUserInitiated && start.restoredPositionMs < 0) {
            if (m_failureStreakAnchorOccurrenceId.empty()) {
                m_failureStreakAnchorOccurrenceId = track.queueOccurrenceId;
            }
            if (!keepPausedOnFailure && hasReachableHealthyTrackFrom(m_queueIndex)) {
                m_pendingTrippedSourceKey = preResolveSourceKey;
                m_pendingTrippedTrack = track;
                skipCurrentTrack();
                return;
            }
            stopForTrippedSource(*preResolveSourceKey, track, {}, {}, {}, /*preserveExactTrack=*/keepPausedOnFailure);
            if (keepPausedOnFailure && currentOccurrenceId() == track.queueOccurrenceId
                && m_currentTrack.queueOccurrenceId != track.queueOccurrenceId) {
                presentTrack(m_queue.at(m_queueIndex));
            }
            return;
        }
        const bool halfOpenProbe = sourceOpenBeforeResolve && m_startUserInitiated;
        m_sessionTracker->end(PlaybackSessionEvent::EndReason::Replaced);
        if (superseded()) return;
        const auto stopPrevious = [this] {
            m_backend->prepareNext({});
            m_backend->stop();
        };
        m_pendingServiceStart = start;
        if (!checked.url.empty()) {
            checked.timingAttempt = timingAttempt;
            stopPrevious();
            if (superseded()) return;
            admitResolvedTrack(track, std::move(checked), start, generation);
            return;
        }
        std::string routedExtensionId;
        std::string routedConnectionId = track.extensionConnectionId;
        std::string routedMediaPath = track.path;
        if (const auto route = m_mediaResolver->trackRoute(track)) {
            routedExtensionId = route->extensionId;
            routedConnectionId = m_mediaResolver->routedConnection(*route);
            if (!route->uri.empty()) routedMediaPath = route->uri;
        } else if (const auto ref = MediaRef::fromUri(track.path)) {
            routedExtensionId = ref->extensionId;
        }
        const PlaybackSourceKey resolvedSourceKey{routedExtensionId, routedConnectionId};
        m_activeResolveExtensionId = routedExtensionId;
        m_activeResolveConnectionId = routedConnectionId;
        const PlayerCoreGuard guard{this, m_alive.token()};
        struct ResolveAttempt final : std::enable_shared_from_this<ResolveAttempt> {
            PlayerCoreGuard guard;
            MediaResolver *resolver = nullptr;
            std::function<void()> stopPrevious;
            std::uint64_t generation = 0;
            std::uint64_t timingAttempt = 0;
            std::string occurrenceId;
            Track track;
            std::string routedConnectionId;
            std::string routedMediaPath;
            PlaybackSourceKey resolvedSourceKey;
            bool halfOpenProbe = false;
            ServiceStart start;
            ResolvePurpose purpose = ResolvePurpose::Play;
            bool previousStopped = false;

            void stopPreviousOnce()
            {
                if (!previousStopped) {
                    previousStopped = true;
                    if (stopPrevious) stopPrevious();
                }
            }

            bool stillCurrent() const
            {
                return guard && guard->m_mediaResolver == resolver
                    && generation == guard->m_startGeneration
                    && guard->currentOccurrenceId() == occurrenceId;
            }

            void run(bool isRetry)
            {
                // Dispatch the new resolve before entering synchronous GStreamer teardown.
                // A resolver may reply inline, in which case it owns that teardown.
                const auto dispatching = std::make_shared<bool>(true);
                const auto request = resolver->resolve(track, purpose, guard->m_qualityPolicy,
                    [self = shared_from_this(), dispatching, isRetry](Async::Result<PlayableSource> result) {
                        const bool inlineReply = std::exchange(*dispatching, false);
                        auto &playerGuard = self->guard;
                        auto *mediaResolver = self->resolver;
                        if (!playerGuard || self->generation != playerGuard->m_startGeneration
                            || playerGuard->currentOccurrenceId() != self->occurrenceId) {
                            if (result.ok() && result.value->lease.valid() && mediaResolver)
                                mediaResolver->releaseLease(result.value->lease);
                            return;
                        }
                        if (inlineReply) {
                            self->stopPreviousOnce();
                            if (self->generation != playerGuard->m_startGeneration) {
                                if (result.ok() && result.value->lease.valid()) mediaResolver->releaseLease(result.value->lease);
                                return;
                            }
                        }
                        playerGuard->m_resolveRequest = 0;
                        const bool retryableBusy = !isRetry
                            && !result.ok()
                            && result.status != Async::Status::Canceled
                            && result.status != Async::Status::Superseded
                            && (result.error.code == std::string("extension_busy")
                                || result.error.code == std::string("capacity_exhausted"))
                            && (!result.error.retryAfterMs || *result.error.retryAfterMs <= 2000);
                        if (retryableBusy && playerGuard->m_loop != nullptr) {
                            const std::int64_t retryDelayMs = std::clamp<std::int64_t>(
                                result.error.retryAfterMs.value_or(200), 150, 2000);
                            playerGuard->m_loop->scheduleAfter(std::chrono::milliseconds(retryDelayMs), [self]() {
                                if (!self->stillCurrent()) return;
                                self->run(true);
                            });
                            return;
                        }
                        playerGuard->m_activeResolveExtensionId.clear();
                        playerGuard->m_activeResolveConnectionId.clear();
                        if (!result.ok() || !playerGuard->sourceUsable(*result.value) || !mediaResolver->sourceIsCurrent(*result.value)
                            || !playerGuard->sourceMatchesOccurrence(*result.value, playerGuard->m_queue.at(playerGuard->m_queueIndex))) {
                            PlaybackTiming::mark(self->timingAttempt, "handle-accepted", false);
                            if (result.ok() && result.value->lease.valid() && mediaResolver)
                                mediaResolver->releaseLease(result.value->lease);
                            const bool effectiveStartPaused = playerGuard->m_pendingServiceStart
                                ? playerGuard->m_pendingServiceStart->startPaused
                                : self->start.startPaused;
                            const auto presentFailedIfNeeded = [&] {
                                if (playerGuard->currentOccurrenceId() == self->occurrenceId
                                    && playerGuard->m_currentTrack.queueOccurrenceId != self->occurrenceId) {
                                    playerGuard->presentTrack(playerGuard->m_queue.at(playerGuard->m_queueIndex));
                                }
                            };
                            playerGuard->m_pendingServiceStart.reset();
                            const auto &selected = playerGuard->m_queue.at(playerGuard->m_queueIndex);
                            ServiceStart retryStart = self->start;
                            retryStart.startPaused = effectiveStartPaused;
                            if (playerGuard->blockServiceStart(selected, retryStart, self->purpose,
                                                               false, playerGuard->m_startUserInitiated,
                                                               self->start.stagedStart ? RouteWait::Kind::StagedAutoNext
                                                                           : RouteWait::Kind::PlayCurrent))
                                return;
                            const std::string code = !result.ok() && !result.error.code.empty()
                                ? result.error.code : std::string("resolve_failed");
                            const std::string reason = !result.ok() ? result.error.reason : std::string{};
                            const std::string message = !result.ok() && !result.error.message.empty()
                                ? result.error.message
                                : std::string("Extension media is unavailable or its stream handle has expired");
                            if (!result.ok() && result.error.code == std::string("storage_unavailable")) {
                                if (self->resolvedSourceKey.valid()) {
                                    playerGuard->m_sourceBreaker.recordFailure(
                                        self->resolvedSourceKey, code, reason, message, result.error.retryAfterMs,
                                        playerGuard->monotonicNowMs(), self->halfOpenProbe);
                                }
                                playerGuard->m_failureStreakAnchorOccurrenceId.clear();
                                playerGuard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused, code, message);
                                playerGuard->stop();
                                if (effectiveStartPaused) presentFailedIfNeeded();
                                playerGuard->trackStartSkipped(self->track, result.error.message.empty()
                                    ? std::string("Extension report storage is unavailable") : result.error.message, {});
                                return;
                            }
                            if (!result.ok() && (result.error.code == std::string("needs_sign_in")
                                                 || result.error.code == std::string("auth_expired")
                                                 || result.error.code == std::string("choose_account")
                                                 || result.error.code == std::string("extension_disabled"))) {
                                if (self->resolvedSourceKey.valid()) {
                                    playerGuard->m_sourceBreaker.recordFailure(
                                        self->resolvedSourceKey, code, reason, message, result.error.retryAfterMs,
                                        playerGuard->monotonicNowMs(), self->halfOpenProbe);
                                }
                                playerGuard->m_failureStreakAnchorOccurrenceId.clear();
                                playerGuard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused, code, message);
                                playerGuard->stop();
                                if (effectiveStartPaused) presentFailedIfNeeded();
                                playerGuard->m_playbackError = {self->track.queueOccurrenceId, code, message};
                                playerGuard->playbackStallChanged();
                                playerGuard->trackStartBlocked(message);
                                return;
                            }
                            if (self->start.restoredPositionMs >= 0) {
                                playerGuard->m_failureStreakAnchorOccurrenceId.clear();
                                playerGuard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused, code, message);
                                playerGuard->stop();
                                presentFailedIfNeeded();
                                playerGuard->trackStartSkipped(self->track, result.error.message.empty()
                                    ? std::string("Could not restore the service track") : result.error.message,
                                    code == "extension_hello_timeout" ? code : std::string{});
                                return;
                            }
                            if (result.status != Async::Status::Canceled && result.status != Async::Status::Superseded) {
                                playerGuard->m_sessionTracker->recordResolveFailed(self->track, code, playerGuard->m_qualityPolicy.requested,
                                    self->routedConnectionId, 0, playerGuard->m_startUserInitiated, ++playerGuard->m_playbackSessionGeneration,
                                    self->routedMediaPath);
                                if (self->resolvedSourceKey.valid()) {
                                    if (!self->halfOpenProbe && playerGuard->m_failureStreakAnchorOccurrenceId.empty()) {
                                        playerGuard->m_failureStreakAnchorOccurrenceId = self->track.queueOccurrenceId;
                                    }
                                    const auto outcome = playerGuard->m_sourceBreaker.recordFailure(
                                        self->resolvedSourceKey, code, reason, message, result.error.retryAfterMs,
                                        playerGuard->monotonicNowMs(), self->halfOpenProbe);
                                    if (self->halfOpenProbe) {
                                        playerGuard->stopForTrippedSource(
                                            self->resolvedSourceKey, self->track, code, reason, message, /*preserveExactTrack=*/true);
                                        if (effectiveStartPaused) presentFailedIfNeeded();
                                        return;
                                    }
                                    if (outcome.trippedNow || outcome.open) {
                                        if (!effectiveStartPaused && playerGuard->hasReachableHealthyTrackFrom(playerGuard->m_queueIndex)) {
                                            playerGuard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused, code, message);
                                            playerGuard->trackStartSkipped(self->track, message, code);
                                            playerGuard->m_pendingTrippedSourceKey = self->resolvedSourceKey;
                                            playerGuard->m_pendingTrippedTrack = self->track;
                                            playerGuard->skipCurrentTrack();
                                            return;
                                        }
                                        playerGuard->stopForTrippedSource(
                                            self->resolvedSourceKey, self->track, code, reason, message,
                                            /*preserveExactTrack=*/effectiveStartPaused);
                                        if (effectiveStartPaused) presentFailedIfNeeded();
                                        return;
                                    }
                                }
                            }
                            playerGuard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused, code, message);
                            playerGuard->trackStartSkipped(self->track, message, result.error.code);
                            if (effectiveStartPaused) {
                                playerGuard->m_failureStreakAnchorOccurrenceId.clear();
                                playerGuard->stop();
                                presentFailedIfNeeded();
                                return;
                            }
                            if (++playerGuard->m_resolutionFailures >= std::ssize(playerGuard->m_queue)) {
                                playerGuard->m_failureStreakAnchorOccurrenceId.clear();
                                playerGuard->stop();
                                return;
                            }
                            playerGuard->skipCurrentTrack();
                            return;
                        }
                        result.value->timingAttempt = self->timingAttempt;
                        ServiceStart effectiveStart = self->start;
                        if (playerGuard->m_pendingServiceStart) {
                            effectiveStart.startPaused = playerGuard->m_pendingServiceStart->startPaused;
                            effectiveStart.restoredPositionMs = playerGuard->m_pendingServiceStart->restoredPositionMs;
                            if (!effectiveStart.startPaused && effectiveStart.stagedStart) {
                                effectiveStart.stagedStart = false;
                                effectiveStart.notifyScrobbler = true;
                            }
                        }
                        playerGuard->admitResolvedTrack(playerGuard->m_queue.at(playerGuard->m_queueIndex), std::move(*result.value),
                                                        effectiveStart, self->generation);
                    }, timingAttempt);
                if (std::exchange(*dispatching, false) && generation == guard->m_startGeneration) {
                    guard->m_resolveRequest = request;
                    stopPreviousOnce();
                }
            }
        };
        auto attempt = std::make_shared<ResolveAttempt>();
        attempt->guard = guard;
        attempt->resolver = resolver;
        attempt->stopPrevious = stopPrevious;
        attempt->generation = generation;
        attempt->timingAttempt = timingAttempt;
        attempt->occurrenceId = track.queueOccurrenceId;
        attempt->track = track;
        attempt->routedConnectionId = routedConnectionId;
        attempt->routedMediaPath = routedMediaPath;
        attempt->resolvedSourceKey = resolvedSourceKey;
        attempt->halfOpenProbe = halfOpenProbe;
        attempt->start = start;
        attempt->purpose = purpose;
        attempt->run(false);
        return;
    }
    const std::string playbackPath = resolvePath(track);
    if (playbackPath.empty()) {
        transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused,
                                    std::string("unresolvable"),
                                    std::string("Track path could not be resolved"));
        trackUnresolvable(track);
        if (keepPausedOnFailure) stopPausedFailure();
        else skipCurrentTrack();
        return;
    }

    if (isDsdTrack(track) && m_skipDsdTakeoverBlock) {
        transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused,
                                    std::string("dsd-takeover-declined"),
                                    std::string("DSD device takeover was declined for this queue block"));
        trackStartSkipped(track, std::string("DSD device takeover was declined for this queue block"), {});
        if (keepPausedOnFailure) stopPausedFailure();
        else skipCurrentTrack();
        return;
    }

    const PlaybackStartPlan plan = m_playbackStartPlanner
        ? m_playbackStartPlanner(track) : PlaybackStartPlan{};
    if (plan.action == PlaybackStartPlan::Action::Skip) {
        transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused,
                                    std::string("start-skipped"), plan.reason);
        trackStartSkipped(track, plan.reason, {});
        if (keepPausedOnFailure) stopPausedFailure();
        else skipCurrentTrack();
        return;
    }
    if (plan.action == PlaybackStartPlan::Action::DeferForDsdTakeover) {
        // Stop a manually selected previous source while waiting; for
        // auto-advance the old source is already at EOS. Do not present or
        // scrobble the new track until the user accepts the takeover.
        m_backend->prepareNext({});
        m_pendingStagedStartPath.clear();
        m_backend->stop();
        m_pendingDsdTakeover = {true, track, playbackPath, plan.device, start.notifyScrobbler, start.startPaused};
        m_pendingDsdTakeover.timingAttempt = timingAttempt;
        dsdTakeoverRequested(track, plan.device);
        return;
    }

    startTrack(track, playbackPath, start.notifyScrobbler, start.startPaused, plan, timingAttempt,
               start.restoredPositionMs);
}

void PlayerCore::startTrack(Track track, const std::string &playbackPath, bool notifyScrobbler,
                            bool startPaused, const PlaybackStartPlan &plan, std::uint64_t timingAttempt,
                            std::int64_t positionMs)
{
    auto source = localSource(localFileUrl(playbackPath));
    source.timingAttempt = timingAttempt;
    startResolvedTrack(std::move(track), std::move(source),
                       notifyScrobbler, startPaused, plan, false, nullptr, positionMs);
}

void PlayerCore::admitResolvedTrack(Track track, PlayableSource source, ServiceStart start, std::uint64_t generation,
                                    bool resume)
{
    if (!resume) recordAcceptedHandle(source);
    // Defer durable start until the first audible play for any paused or staged load.
    const bool deferAdmission = !resume && start.startPaused;
    if (deferAdmission || !m_mediaResolver->requiresPlaybackAdmission(track)) {
        m_pendingServiceStart.reset();
        startResolvedTrack(std::move(track), std::move(source), start.notifyScrobbler, start.startPaused, {},
                           start.stagedStart, nullptr, start.restoredPositionMs);
        return;
    }
    if (!resume) m_sessionTracker->stage(track, source, m_startUserInitiated, ++m_playbackSessionGeneration);
    const auto event = m_sessionTracker->prepareDurableStart(resume);
    const PlayerCoreGuard guard{this, m_alive.token()};
    auto *resolver = m_mediaResolver;
    PlaybackTiming::mark(source.timingAttempt, "durable-start-submitted");
    resolver->admitPlayback(event, [guard, resolver, event, generation, track, source = std::move(source),
                                    start, resume](bool ok, std::string problem) {
        PlaybackTiming::mark(source.timingAttempt, "durable-start-committed", ok);
        if (!guard) return;
        const bool sameResolver = guard->m_mediaResolver == resolver;
        const bool current = sameResolver
            && generation == guard->m_startGeneration
            && guard->currentOccurrenceId() == track.queueOccurrenceId;
        if (!current || !ok || !problem.empty() || !guard->sourceUsable(source)
            || !guard->sourceMatchesOccurrence(source, guard->m_queue.at(guard->m_queueIndex))
            || !resolver->sourceIsCurrent(source)) {
            if (!resume && sameResolver && source.lease.valid()) resolver->releaseLease(source.lease);
            if (!current) {
                if (ok) guard->m_sessionTracker->settleAdmittedStart(event, PlaybackSessionEvent::EndReason::Replaced);
                else guard->m_sessionTracker->discardDurableStart(event.sessionId);
                return;
            }
            guard->m_pendingServiceStart.reset();
            if (!ok) guard->m_sessionTracker->discardDurableStart(event.sessionId);
            else guard->m_sessionTracker->settleAdmittedStart(event, PlaybackSessionEvent::EndReason::Error,
                                                              std::string("lease_unavailable"));
            const std::string failCode = !ok ? std::string("storage_unavailable") : std::string("lease_unavailable");
            const std::string failMsg = !problem.empty() ? problem
                : !ok ? std::string("Extension report storage is unavailable")
                      : std::string("Extension stream source is unavailable");
            guard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused, failCode, failMsg);
            guard->trackStartSkipped(track, failMsg, {});
            guard->stop();
            return;
        }
        if (resume) {
            guard->m_sessionTracker->publishDurableStart(event);
            if (!guard->m_playInstanceId.empty()) {
                guard->playInstanceDurable(guard->m_playInstanceId, event.sessionId);
            }
            if (guard->m_startGeneration == generation && std::exchange(guard->m_resumeAfterAdmission, std::nullopt).value_or(false))
                guard->resumeActiveSource();
            return;
        }
        const bool effectiveStartPaused = guard->m_pendingServiceStart
            ? guard->m_pendingServiceStart->startPaused
            : start.startPaused;
        guard->m_pendingServiceStart.reset();
        guard->startResolvedTrack(guard->m_queue.at(guard->m_queueIndex), source,
                                  start.notifyScrobbler, effectiveStartPaused, {}, start.stagedStart, &event,
                                  start.restoredPositionMs);
    });
}

PlayerCore::ResolvedMetadataUpdate PlayerCore::applySourceMetadata(Track &track, const PlayableSource &source,
                                                                   bool isPlayingRow) const
{
    ResolvedMetadataUpdate result;
    const auto owner = playerTrackOwnerKey(track, m_mediaResolver);
    const bool trackPublic = owner
        ? owner->isPublic()
        : (track.extensionListing && !track.extensionListing->accountScoped);
    if (trackPublic) {
        // A media.resolve reply carries no public scope proof (and may be account-authenticated).
        // Likes, identifiers, keys, credits, dates, artwork, and pins never land on a public row
        // or its same-URI siblings. Display-only title and duration may show on the playing row
        // with explicit account provenance so public caches, enrichment, and admission ignore them.
        if (!isPlayingRow) return result;
        const auto &meta = source.metadata;
        if (meta.isEmpty()) return result;
        auto markDisplayFill = [&] {
            result.rowChanged = true;
            result.metadataBackfilled = true;
        };
        const std::string supplierExt = !source.extensionId.empty()
            ? source.extensionId
            : (owner ? owner->extension : std::string{});
        if (track.title.empty() && !meta.title.empty()) {
            track.title = meta.title;
            track.markAccountDisplayField(Track::AccountDisplayTitle, supplierExt, source.connectionId);
            markDisplayFill();
        }
        if (track.durationMs <= 0 && meta.durationMs > 0) {
            track.durationMs = meta.durationMs;
            track.markAccountDisplayField(Track::AccountDisplayDuration, supplierExt, source.connectionId);
            markDisplayFill();
        }
        return result;
    }

    if (track.extensionListingId.empty() && !source.listingId.empty()) {
        track.extensionListingId = source.listingId;
    }
    const bool pinEligibleListing = track.extensionListing && track.extensionListing->accountScoped
        && (track.extensionListing->ownerAccount == "media"
            || track.extensionListing->ownerAccount == ExtensionCatalogue::extensionOwnerAccountToken
            || track.extensionListing->instance.ends_with("/media/recording/recording"));
    if ((!track.extensionListing && track.extensionListingId.empty()
         && track.extensionConnectionId.empty() && !source.connectionId.empty())
        || (pinEligibleListing && track.extensionConnectionId.empty() && !source.connectionId.empty())) {
        track.extensionConnectionId = source.connectionId;
        result.rowChanged = true;
        if (!pinEligibleListing && source.metadata.likeStatus.empty()) track.extensionLikeStatus.clear();
    }
    if (!source.sourceAttribution.empty()) track.sourceAttribution = source.sourceAttribution;
    if (const auto replyOwner = sourceReplyOwnerKey(source, track);
        !source.artwork.ref.empty() && replyOwner && replyOwner == playerTrackOwnerKey(track, m_mediaResolver)
        && (source.metadata.albumKey.empty() || track.extensionAlbumKey.empty()
            || source.metadata.albumKey == track.extensionAlbumKey)
        && mergeExtensionArtwork(track, source.artwork.ref, source.artwork.sha256,
                                 source.artwork.width, source.artwork.height, source.artwork.provisional,
                                 false, false, /*fresherLive=*/false)) {
        result.rowChanged = true;
        result.metadataBackfilled = true;
    }
    const auto &meta = source.metadata;
    if (!meta.isEmpty()) {
        auto markBackfill = [&] {
            result.rowChanged = true;
            result.metadataBackfilled = true;
        };
        if (track.title.empty() && !meta.title.empty()) {
            track.title = meta.title;
            markBackfill();
        }
        if (track.artistName.empty() && !meta.artist.empty()) {
            track.artistName = meta.artist;
            markBackfill();
        }
        if (track.albumTitle.empty() && !meta.album.empty()) {
            track.albumTitle = meta.album;
            markBackfill();
        }
        if (track.albumArtistName.empty() && !meta.albumArtist.empty()) {
            track.albumArtistName = meta.albumArtist;
            markBackfill();
        }
        if (!meta.date.empty()
            && (track.date.empty()
                || (meta.date.size() > track.date.size() && meta.date.starts_with(track.date)))) {
            track.date = meta.date;
            markBackfill();
        }
        if (track.durationMs <= 0 && meta.durationMs > 0) {
            track.durationMs = meta.durationMs;
            markBackfill();
        }
        if (track.trackNumber <= 0 && meta.trackNumber > 0) {
            track.trackNumber = meta.trackNumber;
            markBackfill();
        }
        if (track.discNumber <= 0 && meta.discNumber > 0) {
            track.discNumber = meta.discNumber;
            markBackfill();
        }
        if (!meta.likeStatus.empty() && track.extensionLikeStatus != meta.likeStatus) {
            track.extensionLikeStatus = meta.likeStatus;
            markBackfill();
        }
        if (!meta.albumKey.empty() && track.extensionAlbumKey.empty()) {
            track.extensionAlbumKey = meta.albumKey;
            markBackfill();
        }
        if (!meta.artistKey.empty() && track.extensionArtistKey.empty()) {
            track.extensionArtistKey = meta.artistKey;
            markBackfill();
        }
        if (!meta.isrc.empty() && track.isrc != meta.isrc) {
            track.isrc = meta.isrc;
            markBackfill();
        }
    }
    return result;
}

PlayerCore::ResolvedMetadataUpdate PlayerCore::applyResolvedSourceMetadata(const PlayableSource &source)
{
    const auto currentOwner = playerTrackOwnerKey(m_currentTrack, m_mediaResolver);
    const auto replyOwner = sourceReplyOwnerKey(source, m_currentTrack);
    const auto currentUpdate = applySourceMetadata(m_currentTrack, source, /*isPlayingRow=*/true);
    if (!m_currentTrack.hasServiceSource()) {
        return currentUpdate;
    }
    const bool allowAccountSiblings = currentOwner && !currentOwner->isPublic()
        && replyOwner && *replyOwner == *currentOwner;
    std::vector<int> updatedRows;
    for (int i = 0; i < std::ssize(m_queue); ++i) {
        Track &row = m_queue[i];
        if (!row.hasServiceSource()) continue;
        const bool sameOccurrence = row.queueOccurrenceId == m_currentTrack.queueOccurrenceId;
        if (sameOccurrence) {
            if (!sourceMatchesOccurrence(source, row)) continue;
        } else {
            if (!allowAccountSiblings) continue;
            const auto rowOwner = playerTrackOwnerKey(row, m_mediaResolver);
            if (!rowOwner || *rowOwner != *currentOwner) continue;
            if (hasExplicitAccountPin(row) != hasExplicitAccountPin(m_currentTrack)) continue;
            if (!row.extensionListingId.empty() && !source.listingId.empty()
                && row.extensionListingId != source.listingId) {
                continue;
            }
        }
        if (applySourceMetadata(row, source, /*isPlayingRow=*/sameOccurrence).rowChanged) {
            updatedRows.push_back(i);
        }
    }
    if (!updatedRows.empty()) {
        queueTracksChanged(updatedRows);
    }
    return currentUpdate;
}

void PlayerCore::startResolvedTrack(Track track, PlayableSource source, bool notifyScrobbler,
                                   bool startPaused, const PlaybackStartPlan &plan, bool stagedStart,
                                   const PlaybackSessionEvent *durableStart, std::int64_t restoredPositionMs)
{
    clearPlaybackStall();
    m_backend->setOutputMode(plan.action == PlaybackStartPlan::Action::NativeDsd
                                 ? PlaybackBackend::OutputMode::NativeDsd
                                 : PlaybackBackend::OutputMode::Normal,
                             toStd(plan.device));

    m_pendingStagedStartPath.clear();
    m_activePlaybackDetachedByReset = false;
    m_currentTrack = std::move(track);
    const auto resolvedUpdate = applyResolvedSourceMetadata(source);
    // A staged silent start defers its session notification to Play.
    if (stagedStart) m_pendingStagedStartPath = m_currentTrack.path;
    m_activeSource = std::move(source);
    m_activeLeaseInvalidated = false;
    m_pausedAtMs = 0;
    m_resolutionFailures = 0;
    m_failureStreakAnchorOccurrenceId.clear();
    m_pendingTrippedSourceKey.reset();
    if (!m_activeSource.local) {
        if (!m_activeSource.extensionId.empty()) {
            m_sourceBreaker.recordSuccess(PlaybackSourceKey{m_activeSource.extensionId, m_activeSource.connectionId});
        }
        if (const auto key = serviceSourceKey(m_currentTrack)) {
            m_sourceBreaker.recordSuccess(*key);
        }
    }
    const auto startGeneration = m_startGeneration;
    if (durableStart) {
        m_sessionTracker->publishDurableStart(*durableStart);
        if (!m_playInstanceId.empty()) {
            playInstanceDurable(m_playInstanceId, durableStart->sessionId);
        }
    } else {
        m_sessionTracker->stage(m_currentTrack, m_activeSource, m_startUserInitiated, ++m_playbackSessionGeneration);
    }
    if (startGeneration != m_startGeneration) return;
    markVisited(m_queueIndex);
    currentTrackChanged(m_currentTrack, notifyScrobbler);
    if (resolvedUpdate.metadataBackfilled && m_currentTrack.hasServiceSource()) {
        extensionTrackMetadataBackfilled(m_currentTrack);
    }
    if (startGeneration != m_startGeneration) return;
    if (m_activeSource.timingAttempt != 0) {
        PlaybackTiming::mark(m_activeSource.timingAttempt, "track-presented");
    }
    m_backend->setTimingAttempt(m_activeSource.timingAttempt);
    m_backend->setSourceIdentity(toStd(m_currentTrack.path), toStd(m_activeSource.url));
    if (m_currentTrack.hasServiceSource()) {
        m_backend->setServiceStreamInfo(
            toStd(m_activeSource.url),
            makeServiceStreamInfo(m_currentTrack, m_activeSource, restoredPositionMs > 0));
    }
    m_startInProgress = true;
    m_playRequested = !startPaused;
    if (m_activeSource.local && restoredPositionMs > 0
        && (m_currentTrack.durationMs <= 0 || restoredPositionMs < m_currentTrack.durationMs))
        m_backend->setStartPosition(restoredPositionMs);
    if (startPaused) {
        m_backend->loadPaused(toStd(m_activeSource.url));
    } else {
        m_backend->play(toStd(m_activeSource.url));
    }
    if (restoredPositionMs > 0 && startGeneration == m_startGeneration) seekTo(restoredPositionMs);
    m_startInProgress = false;
    if (startGeneration == m_startGeneration && !m_withdrawnServicePosition) prepareNext();
}

void PlayerCore::resolveDsdTakeover(bool accepted)
{
    if (!m_pendingDsdTakeover.active) {
        return;
    }
    const PendingDsdTakeover pending = m_pendingDsdTakeover;
    m_pendingDsdTakeover.active = false;
    if (!accepted) {
        m_skipDsdTakeoverBlock = true;
        transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused,
                                    std::string("dsd-takeover-declined"),
                                    std::string("DSD device takeover was declined"));
        trackStartSkipped(pending.track, std::string("DSD device takeover was declined"), {});
        skipCurrentTrack(pending.injectTrack ? pending.track.path : std::string());
        return;
    }

    PlaybackStartPlan plan;
    plan.action = PlaybackStartPlan::Action::NativeDsd;
    plan.device = pending.device;
    if (pending.injectTrack) {
        if (pending.radioPick) {
            if (pending.providerRevision != m_providerRevision) {
                return;
            }
            if (m_canCommitRadioPick && !m_canCommitRadioPick(pending.track)) {
                skipCurrentTrack(pending.track.path);
                return;
            }
        }
        const std::string livePath = resolvePath(pending.track);
        if (livePath.empty()) {
            trackUnresolvable(pending.track);
            skipCurrentTrack(pending.track.path);
            return;
        }
        if (m_playbackStartPlanner) {
            const PlaybackStartPlan livePlan = m_playbackStartPlanner(pending.track);
            if (livePlan.action == PlaybackStartPlan::Action::Skip) {
                trackStartSkipped(pending.track, livePlan.reason, {});
                skipCurrentTrack(pending.track.path);
                return;
            }
        }
        if (pending.radioPick && m_commitRadioPick && !m_commitRadioPick(pending.track)) {
            skipCurrentTrack(pending.track.path);
            return;
        }
        commitInjectedLocalTrack(pending.track, livePath, pending.notifyScrobbler,
                                 pending.startPaused, pending.userInitiated, pending.recordHistory, plan, pending.timingAttempt);
    } else {
        if (m_queueIndex < 0 || m_queueIndex >= std::ssize(m_queue)
            || m_queue.at(m_queueIndex).queueOccurrenceId != pending.track.queueOccurrenceId) {
            return;
        }
        const Track liveTrack = m_queue.at(m_queueIndex);
        const std::string livePath = resolvePath(liveTrack);
        if (livePath.empty()) {
            trackUnresolvable(liveTrack);
            skipCurrentTrack();
            return;
        }
        if (m_playbackStartPlanner) {
            const PlaybackStartPlan livePlan = m_playbackStartPlanner(liveTrack);
            if (livePlan.action == PlaybackStartPlan::Action::Skip) {
                trackStartSkipped(liveTrack, livePlan.reason, {});
                skipCurrentTrack();
                return;
            }
        }
        startTrack(liveTrack, livePath, pending.notifyScrobbler, pending.startPaused, plan, pending.timingAttempt);
    }
    if (pending.seekOnResolve && pending.resumePositionMs > 0 && m_currentTrack.path == pending.track.path) {
        m_takeoverResume = TakeoverResume{m_currentTrack.queueOccurrenceId, pending.resumePositionMs,
                                          m_backend->transportRequests()};
        settleTakeoverResume(m_backend->state());
    }
}

void PlayerCore::settleTakeoverResume(PlaybackBackend::State state)
{
    if (!m_takeoverResume) return;
    if (state == PlaybackBackend::State::Error) m_takeoverResume.reset();
    if (state != PlaybackBackend::State::Playing && state != PlaybackBackend::State::Paused) return;
    // The backend can publish this state from inside its own message handling.
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this, ready = *m_takeoverResume] {
        // Another takeover since then waits for its own device.
        if (!m_takeoverResume || m_takeoverResume->occurrenceId != ready.occurrenceId
            || m_takeoverResume->transportRequests != ready.transportRequests) return;
        const auto resume = std::exchange(m_takeoverResume, std::nullopt);
        // A seek, stop or start made since the takeover replaces the saved position.
        if (resume && m_currentTrack.queueOccurrenceId == resume->occurrenceId
            && m_backend->transportRequests() == resume->transportRequests) {
            seekTo(resume->positionMs);
        }
    });
}

std::optional<PlayerCore::DsdTakeoverRequest> PlayerCore::pendingDsdTakeoverRequest() const
{
    if (!m_pendingDsdTakeover.active) return std::nullopt;
    return DsdTakeoverRequest{m_pendingDsdTakeover.track, m_pendingDsdTakeover.device,
                              m_pendingDsdTakeover.resumePositionMs};
}

bool PlayerCore::setPendingDsdResumePosition(std::int64_t positionMs, bool seekOnResolve)
{
    if (!m_pendingDsdTakeover.active) return false;
    m_pendingDsdTakeover.resumePositionMs = std::max<std::int64_t>(0, positionMs);
    m_pendingDsdTakeover.seekOnResolve = seekOnResolve;
    return true;
}

void PlayerCore::skipBrokenSong(const std::string &code, const std::string &reason)
{
    // Only a local file that is damaged or gone is passed over. An output that
    // failed would fail for the next song too, and services have their own
    // recovery.
    if (!m_playRequested || m_currentTrack.path.empty() || m_currentTrack.hasServiceSource()
        || (code != "decode_error" && code != "source_open_failed")) {
        return;
    }
    // A run of failures without a sound points at the folder or the decoder, not
    // at one song. Stay on the error then, rather than run through the whole
    // queue, or round and round through a short one.
    if (m_playInstanceHasRenderedAudio) m_brokenSongsInARow = 0;
    ++m_brokenSongsInARow;
    if (m_brokenSongsInARow > kMaxBrokenSongsInARow
        || (m_repeatMode == RepeatMode::All && m_brokenSongsInARow >= std::ssize(m_queue))) return;
    // The backend is still reporting this failure. Move on once every observer
    // has seen it, unless something else was started in the meantime.
    muzaiten::native::postGuarded(*m_loop, m_alive.token(),
        [this, generation = m_startGeneration, command = m_playbackCommandGeneration, broken = m_currentTrack, code, reason] {
        if (generation != m_startGeneration || command != m_playbackCommandGeneration || !m_playRequested
            || currentOccurrenceId() != broken.queueOccurrenceId) return;
        trackStartSkipped(broken, reason, code);
        if (generation != m_startGeneration || command != m_playbackCommandGeneration) return;
        skipCurrentTrack(broken.path);
    });
}

void PlayerCore::skipCurrentTrack(const std::string &excludePath)
{
    // This is deliberately not onFinished(): a declined DSD must not be replayed
    // by Repeat One, and an unplayable row should not become shuffle history.
    //
    // The advance below routes through playAt()->playCurrent() or
    // applyInjectedAutoNext(), which may decide the new track is *also*
    // skippable (a contiguous DSD block past a declined takeover, a run of
    // unresolvable files) and call back in here. Flatten the cascade into a
    // single loop: a re-entrant call flags "go again", and separate guards stop
    // an all-skippable queue or provider instead of spinning.
    if (!excludePath.empty()) {
        m_transientExcludePaths.insert(excludePath);
    }
    if (m_skipInProgress) {
        m_skipPending = true;
        return;
    }
    m_skipInProgress = true;
    const auto cleanup = muzaiten::native::makeScopeGuard([this] {
        m_skipInProgress = false;
        m_skipPending = false;
        m_transientExcludePaths.clear();
        m_pendingTrippedSourceKey.reset();
    });
    int queueGuard = static_cast<int>(m_queue.size()) + 1;
    int injectedGuard = 64;
    int trippedInjectedGuard = PlaybackBreakerPolicy::kMaxTrippedInjectedSkips;
    std::optional<PlaybackSourceKey> trippedKey = m_pendingTrippedSourceKey;
    Track trippedTrack = m_pendingTrippedTrack;
    do {
        m_skipPending = false;
        m_backend->prepareNext({});
        // A song that is passed over can be the last one before a stop.
        recountStopAfter();
        const bool endsHere = m_stopAfterScope != StopAfterScope::Count && m_stopAfterRemainingCompletions == 1;
        const AutoNext target = endsHere ? AutoNext{} : validatedRadioAutoNext(decideAutoNext());
        if (!target.injected.path.empty()) {
            if (const auto key = serviceSourceKey(target.injected);
                key && m_sourceBreaker.isOpen(*key, monotonicNowMs())) {
                trippedKey = key;
                trippedTrack = target.injected;
                m_transientExcludePaths.insert(target.injected.path);
                if (--trippedInjectedGuard <= 0) {
                    stopForTrippedSource(*key, target.injected, {}, {}, {}, /*preserveExactTrack=*/true);
                    break;
                }
                m_skipPending = true;
                continue;
            }
            const InjectedAdmission admission = applyInjectedAutoNext(
                target, /*userInitiated=*/false, /*recordHistory=*/false,
                /*endSessionAsSkipped=*/false, /*enterSkipCascade=*/false);
            if (m_pendingTrippedSourceKey) {
                trippedKey = m_pendingTrippedSourceKey;
                trippedTrack = m_pendingTrippedTrack;
            }
            if (admission == InjectedAdmission::Skipped) {
                m_skipPending = true;
            } else if (admission == InjectedAdmission::Declined) {
                disarmStopAfter(/*restoreGaplessPreparation=*/false);
                m_pendingStagedStartPath.clear();
                m_backend->stop();
                break;
            }
            if (m_skipPending && --injectedGuard <= 0) {
                break;
            }
        } else if (target.index >= 0 && target.index < std::ssize(m_queue)) {
            const Track &candidate = m_queue.at(target.index);
            if (const auto key = serviceSourceKey(candidate);
                key && m_sourceBreaker.isOpen(*key, monotonicNowMs())) {
                trippedKey = key;
                trippedTrack = candidate;
                if (!hasReachableHealthyTrackFrom(target.index)) {
                    stopForTrippedSource(*key, candidate);
                    break;
                }
                m_queueIndex = target.index;
                markVisited(m_queueIndex);
                if (!m_shuffleForward.empty()
                    && std::clamp(m_shuffleForward.back(), 0, static_cast<int>(m_queue.size()) - 1) == target.index) {
                    m_shuffleForward.pop_back();
                }
                m_skipPending = true;
                if (--queueGuard <= 0) {
                    stopForTrippedSource(*key, candidate);
                    break;
                }
                continue;
            }
            playAt(target.index, true, false, false, /*userInitiated=*/false);
            if (m_pendingTrippedSourceKey) {
                trippedKey = m_pendingTrippedSourceKey;
                trippedTrack = m_pendingTrippedTrack;
            }
            if (m_skipPending && --queueGuard <= 0) {
                break;
            }
        } else {
            if (trippedKey) {
                stopForTrippedSource(*trippedKey, trippedTrack, {}, {}, {},
                                     /*preserveExactTrack=*/m_failureStreakAnchorOccurrenceId.empty());
                break;
            }
            disarmStopAfter(/*restoreGaplessPreparation=*/false);
            m_pendingStagedStartPath.clear();
            m_backend->stop();
            if (endsHere) stopAfterTriggered();
            break;
        }
    } while (m_skipPending);
    // Everything reachable was skippable (e.g. an all-DSD queue under Repeat All
    // with the takeover declined). Stop rather than loop forever.
    if (m_skipPending && (queueGuard <= 0 || injectedGuard <= 0)) {
        disarmStopAfter(/*restoreGaplessPreparation=*/false);
        m_pendingStagedStartPath.clear();
        m_backend->stop();
    }
}

void PlayerCore::next()
{
    ++m_previousSearch;
    disarmServiceHandoff("skip");
    const auto attempt = PlaybackTiming::request(!m_queue.empty());
    m_routeWait.reset();
    if (m_queue.empty()) {
        return;
    }
    // Shuffle, repeat-all and radio change what "next" means; a manual skip
    // honours the same policy as auto-advance (library shuffle can still
    // pull the track prepared for this boundary, shuffle re-picks the row, and
    // radio extends past the queue end). Repeat-one is intentionally excluded:
    // an explicit Next moves on rather than re-looping the current track.
    if (m_shuffleMode != ShuffleMode::Off || m_repeatMode == RepeatMode::All || m_radioActive) {
        const AutoNext target = boundaryAutoNext();
        if (target.index >= 0 || !target.injected.path.empty()) {
            applyAutoNext(target, /*userInitiated=*/true, ResolvePurpose::Play,
                          /*endSessionAsSkipped=*/true, attempt);
            return;
        }
        // Shuffle cycle exhausted with no repeat: nothing left to advance to.
        // Without a current row the queue has not started yet.
        if (m_queueIndex >= 0) return;
        if (m_shuffleMode != ShuffleMode::Off) {
            playAt(std::max(0, pickShuffleIndex()), true, false, false, true, ResolvePurpose::Play, attempt);
            return;
        }
    }
    if (m_queueIndex + 1 < std::ssize(m_queue)) {
        const int nextIndex = m_queueIndex + 1;
        if (blockServiceStart(m_queue.at(nextIndex), {true, false, false, attempt}, ResolvePurpose::Play,
                              false, true, RouteWait::Kind::NextLinear))
            return;
        m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
        playAt(nextIndex, true, false, false, true, ResolvePurpose::Play, attempt);
    }
}

bool PlayerCore::rowCanStart(int index) const
{
    if (index < 0 || index >= std::ssize(m_queue)) return false;
    const Track &row = m_queue.at(index);
    // A request by the listener gives a service that failed another try.
    return row.hasServiceSource() || !resolvePath(row).empty();
}

void PlayerCore::previous()
{
    disarmServiceHandoff("skip");
    const auto attempt = PlaybackTiming::request(!m_queue.empty());
    m_routeWait.reset();
    if (m_queue.empty()) {
        return;
    }
    const bool shuffled = m_shuffleMode != ShuffleMode::Off && !m_shuffleHistory.empty();
    stepBack(shuffled ? static_cast<int>(m_shuffleHistory.size()) - 1 : std::max(0, m_queueIndex - 1),
             attempt, ++m_previousSearch);
}

void PlayerCore::stepBack(int position, std::uint64_t attempt, std::uint64_t search)
{
    // A row that cannot start would hand over to the row after it, which is the
    // song the listener wants to leave. Asking a missing library is slow, so a
    // long search gives way to other work in between.
    const bool shuffled = m_shuffleMode != ShuffleMode::Off && !m_shuffleHistory.empty();
    for (int probes = 16; position >= 0; --position, --probes) {
        if (probes == 0) {
            muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this, position, attempt, search, shuffled,
                revision = queueRevision(), command = m_playbackCommandGeneration] {
                if (search == m_previousSearch && revision == queueRevision() && command == m_playbackCommandGeneration
                    && shuffled == (m_shuffleMode != ShuffleMode::Off && !m_shuffleHistory.empty()))
                    stepBack(position, attempt, search);
            });
            return;
        }
        if (rowCanStart(shuffled ? m_shuffleHistory.at(static_cast<std::size_t>(position)) : position)) break;
    }
    if (position < 0) return;
    if (shuffled) {
        m_shuffleHistory.resize(static_cast<std::size_t>(position) + 1);
        const int previousIndex = std::clamp(m_shuffleHistory.back(), 0, static_cast<int>(m_queue.size()) - 1);
        if (blockServiceStart(m_queue.at(previousIndex), {true, false, false, attempt}, ResolvePurpose::Play,
                              false, true, RouteWait::Kind::PreviousShuffle))
            return;
        m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
        aboutToNavigateWithoutRejecting();
        m_shuffleHistory.pop_back();
        // Remember the row we're leaving so a subsequent Next/auto-advance replays
        // it forward (linear retrace) instead of re-rolling a fresh shuffle pick.
        if (m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)) {
            m_shuffleForward.push_back(m_queueIndex);
        }
        playShuffleJump(previousIndex, {true, false, false, attempt});
        return;
    }
    // Stepping back must not leave the old boundary behind: the play-next
    // region is [queueIndex+1, insertIndex), so a stale insertIndex from the
    // row we're leaving would spuriously badge that row as "play next".
    // Collapse it exactly like playShuffleJump does for the retrace path.
    const int index = position;
    if (blockServiceStart(m_queue.at(index), {true, false, false, attempt}, ResolvePurpose::Play,
                          false, true, RouteWait::Kind::PreviousLinear))
        return;
    m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
    aboutToNavigateWithoutRejecting();
    m_playNextInsertIndex = -1;
    playAt(index, true, false, false, true, ResolvePurpose::Play, attempt);
}

void PlayerCore::togglePlayPause()
{
    // The pipeline can settle between two reads of the same toggle.
    const auto state = m_backend->state();
    if (state == PlaybackBackend::State::Error) {
        if (m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)) {
            playAt(m_queueIndex);
        }
        return;
    }
    if (!m_backend->hasSource()) {
        // A song that is still being fetched holds an intent to play as well.
        if (startIsPending() && !pendingStartIsPaused()) pause();
        else play();
        return;
    }

    if (m_resumeAfterAdmission.value_or(false)) {
        pause();
        return;
    }

    // Buffering holds an intent to play (the output may be waiting to come
    // back), so it toggles to a pause like audible playback does.
    if (state == PlaybackBackend::State::Playing || state == PlaybackBackend::State::Buffering) {
        pause();
    } else {
        play();
    }
}

void PlayerCore::consumePendingStagedStart()
{
    if (m_pendingStagedStartPath.empty() || m_pendingStagedStartPath != m_currentTrack.path) {
        return;
    }
    m_pendingStagedStartPath.clear();
    currentTrackChanged(m_currentTrack, /*notifyScrobbler=*/true);
}

bool PlayerCore::needsResumeAdmission() const
{
    return m_mediaResolver && m_currentTrack.hasServiceSource() && m_sessionTracker->hasSession()
        && m_sessionTracker->currentSessionId().empty() && m_mediaResolver->requiresPlaybackAdmission(m_currentTrack);
}

bool PlayerCore::startIsPending() const
{
    return m_pendingInjectedServiceStart || m_pendingServiceStart || m_pendingServiceResume || m_routeWait;
}

bool PlayerCore::pendingStartIsPaused() const
{
    if (m_pendingInjectedServiceStart) return m_pendingInjectedServiceStart->startPaused;
    if (m_pendingServiceStart) return m_pendingServiceStart->startPaused;
    if (m_pendingServiceResume) return !m_pendingServiceResume->playing;
    return m_routeWait && m_routeWait->start.startPaused;
}

void PlayerCore::pause()
{
    ++m_previousSearch;
    if (m_resumeAfterAdmission) m_resumeAfterAdmission = false;
    if (m_pendingServiceResume) m_pendingServiceResume->playing = false;
    if (m_pendingServiceStart) m_pendingServiceStart->startPaused = true;
    if (m_pendingInjectedServiceStart) m_pendingInjectedServiceStart->startPaused = true;
    if (m_routeWait) m_routeWait->start.startPaused = true;
    m_playRequested = false;
    m_backend->pause();
}

void PlayerCore::resumeActiveSource()
{
    if (needsResumeAdmission()) {
        m_resumeAfterAdmission = true;
        admitResolvedTrack(m_currentTrack, m_activeSource, {true, false, false}, m_startGeneration, true);
        return;
    }
    m_pausedAtMs = 0;
    consumePendingStagedStart();
    m_playRequested = true;
    m_backend->resume();
}

void PlayerCore::play()
{
    ++m_previousSearch;
    if (m_resumeAfterAdmission && m_sessionTracker->isAdmitting()) {
        m_resumeAfterAdmission = true;
        return;
    }
    if (m_routeWait) {
        // The song that waits is the one to play, not the one before it.
        m_routeWait->start.startPaused = false;
        serviceRoutingChanged();
        return;
    }
    if (m_pendingInjectedServiceStart
        && isPendingInjectedServiceCurrent(m_startGeneration, m_pendingInjectedServiceStart->occurrence.queueOccurrenceId)) {
        m_pendingInjectedServiceStart->startPaused = false;
        if (std::exchange(m_pendingInjectedServiceStart->startsOnPlay, false))
            resolvePendingInjectedServiceStart(*m_pendingInjectedServiceStart);
        return;
    }
    if (m_pendingServiceStart) {
        m_pendingServiceStart->startPaused = false;
        return;
    }
    if (m_pendingServiceResume) {
        m_pendingServiceResume->playing = true;
        return;
    }
    if (m_withdrawnServicePosition && currentOccurrenceId() == m_currentTrack.queueOccurrenceId) {
        revalidateAndResumeActive(*m_withdrawnServicePosition, true);
        return;
    }
    if (m_backend->state() == PlaybackBackend::State::Error) {
        if (m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)) {
            playAt(m_queueIndex);
        }
        return;
    }
    if (m_backend->hasSource()) {
        if (m_currentTrack.hasServiceSource() && m_mediaResolver) {
            const bool longPause = m_pausedAtMs > 0 && (nowMs() - m_pausedAtMs) >= m_longPauseThresholdMs;
            const bool sourceCurrent = canOpenServiceSource(m_activeSource.url);
            const bool needsRevalidate = !sourceCurrent || longPause;
            if (needsRevalidate) {
                if (sourceCurrent && m_activeSource.lease.valid()) {
                    if (m_leaseCheckRequest) return;
                    const std::uint64_t generation = m_startGeneration;
                    const std::string occurrenceId = m_currentTrack.queueOccurrenceId;
                    const PlayerCoreGuard guard{this, m_alive.token()};
                    const auto completed = std::make_shared<bool>(false);
                    const auto req = m_mediaResolver->checkLease(m_activeSource.lease,
                        [guard, completed, generation, occurrenceId](Async::Result<LeaseCheckResult> result) {
                            *completed = true;
                            if (!guard || generation != guard->m_startGeneration
                                || guard->currentOccurrenceId() != occurrenceId) return;
                            guard->m_leaseCheckRequest = 0;
                            if (result.ok() && result.value->expiresAtMs > guard->nowMs() + 30000) {
                                guard->m_activeSource.expiresAtMs = result.value->expiresAtMs;
                                if (guard->m_activeSource.lease.valid())
                                    guard->m_activeSource.lease.expiresAtMs = result.value->expiresAtMs;
                                guard->resumeActiveSource();
                                return;
                            }
                            guard->revalidateAndResumeActive(guard->seekPosition(), true);
                        });
                    if (!*completed) m_leaseCheckRequest = req;
                    return;
                }
                revalidateAndResumeActive(seekPosition(), true);
                return;
            }
        }
        resumeActiveSource();
        return;
    }
    if (!m_queue.empty()) {
        playAt(m_queueIndex >= 0 ? m_queueIndex : 0);
    }
}

void PlayerCore::stop()
{
    ++m_previousSearch;
    disarmServiceHandoff("stop");
    m_bootPrefetchEligible = false;
    clearPlaybackStall();
    m_continuationRecoveryOccurrenceId.clear();
    m_continuationRecoveryCount = 0;
    m_continuationRecoveryPositionMs = -1;
    ++m_playbackCommandGeneration;
    m_pendingDsdTakeover.active = false;
    cancelMediaResolution();
    releasePreparedLease();
    releaseActiveLease();
    m_activeSource = {};
    m_sessionTracker->end(PlaybackSessionEvent::EndReason::Stopped);
    m_pendingStagedStartPath.clear();
    m_activePlaybackDetachedByReset = false;
    disarmStopAfter(/*restoreGaplessPreparation=*/false);
    if (m_playInstanceState != muzaiten::PlayInstanceState::None
        && m_playInstanceState != muzaiten::PlayInstanceState::Refused) {
        transitionPlayInstanceState(muzaiten::PlayInstanceState::Ended);
    }
    m_backend->stop();
    playbackStoppedExplicitly();
}

PlayerCore::StopAfterStatus PlayerCore::stopAfterStatus() const
{
    StopAfterStatus status;
    status.mode = m_stopAfterMode;
    if (m_stopAfterMode == StopAfterMode::Deadline) {
        status.remainingMs = std::max<std::int64_t>(0, m_stopAfterDeadline.remainingTimeMs());
    } else if (m_stopAfterMode == StopAfterMode::NaturalCompletions) {
        status.remainingCompletions = m_stopAfterRemainingCompletions;
    }
    return status;
}

void PlayerCore::armStopAfterMinutes(int minutes)
{
    armStopAfterDuration(std::chrono::minutes(std::clamp(minutes, 1, 1440)));
}

void PlayerCore::armStopAfterDuration(std::chrono::milliseconds duration)
{
    disarmStopAfter(/*restoreGaplessPreparation=*/false);
    m_backend->stabilizeGaplessHandoff();
    m_stopAfterMode = StopAfterMode::Deadline;
    m_stopAfterDeadline = muzaiten::native::Deadline(duration);
    m_stopAfterRemainingCompletions = 0;
    prepareNext();
    stopAfterChanged();
    scheduleStopAfterDeadlineWakeup();
}

void PlayerCore::armStopAfterCompletions(int count)
{
    disarmStopAfter(/*restoreGaplessPreparation=*/false);
    m_backend->stabilizeGaplessHandoff();
    m_stopAfterMode = StopAfterMode::NaturalCompletions;
    m_stopAfterDeadline = muzaiten::native::Deadline();
    m_stopAfterRemainingCompletions = std::max(1, count);
    m_preservePreparedNextForStopAfter = m_stopAfterRemainingCompletions == 1;
    prepareNext();
    m_preservePreparedNextForStopAfter = false;
    stopAfterChanged();
}

void PlayerCore::armStopAfterAlbum()
{
    std::vector<std::string> album;
    if (m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)) {
        const Track &current = m_queue.at(m_queueIndex);
        album.push_back(current.queueOccurrenceId);
        // Songs without an album title do not form an album.
        for (int row = m_queueIndex + 1; row < std::ssize(m_queue) && !current.albumTitle.empty(); ++row) {
            const Track &track = m_queue.at(row);
            if (track.albumTitle != current.albumTitle || track.albumArtistName != current.albumArtistName) break;
            album.push_back(track.queueOccurrenceId);
        }
    }
    if (album.empty()) armStopAfterCompletions(1);
    else armStopAfterScope(StopAfterScope::Album, std::move(album));
}

void PlayerCore::armStopAfterQueueEnd()
{
    armStopAfterScope(StopAfterScope::QueueEnd, {});
}

void PlayerCore::armStopAfterScope(StopAfterScope scope, std::vector<std::string> album)
{
    disarmStopAfter(/*restoreGaplessPreparation=*/false);
    m_backend->stabilizeGaplessHandoff();
    m_stopAfterMode = StopAfterMode::NaturalCompletions;
    m_stopAfterScope = scope;
    m_stopAfterAlbum = std::move(album);
    m_stopAfterRemainingCompletions = std::max(1, stopAfterScopeRemaining());
    m_preservePreparedNextForStopAfter = m_stopAfterRemainingCompletions == 1;
    prepareNext();
    m_preservePreparedNextForStopAfter = false;
    stopAfterChanged();
}

// A stop after the album or the queue needs its other songs to be heard, so
// Repeat One waits until that stop is reached or given up.
bool PlayerCore::repeatsSong() const
{
    return m_repeatMode == RepeatMode::One && m_stopAfterScope == StopAfterScope::Count;
}

int PlayerCore::stopAfterScopeRemaining() const
{
    // Songs that the player adds itself do not move the end of the queue.
    const std::unordered_set<std::string> album(m_stopAfterAlbum.begin(), m_stopAfterAlbum.end());
    const auto inScope = [&](int row) {
        const std::string &id = m_queue.at(row).queueOccurrenceId;
        return m_stopAfterScope == StopAfterScope::Album ? album.contains(id)
                                                         : !m_runtimeInjectedOccurrences.contains(id);
    };
    const bool shuffled = m_shuffleMode != ShuffleMode::Off;
    int last = -1;
    int unheard = 0;
    for (int row = 0; row < std::ssize(m_queue); ++row) {
        if (!inScope(row)) continue;
        last = row;
        if (row != m_queueIndex && !m_shuffleVisited.contains(row)) ++unheard;
    }
    if (m_queueIndex < 0) return std::max(1, last + 1);
    const int remaining = shuffled
        ? unheard + (unheard > 0 || inScope(m_queueIndex) ? 1 : 0)
        : std::max(0, last - m_queueIndex + 1);
    return m_stopAfterScope == StopAfterScope::QueueEnd ? std::max(1, remaining) : remaining;
}

void PlayerCore::recountStopAfter()
{
    if (m_stopAfterMode != StopAfterMode::NaturalCompletions || m_stopAfterScope == StopAfterScope::Count) return;
    const int remaining = stopAfterScopeRemaining();
    if (remaining == 0) {
        disarmStopAfter(/*restoreGaplessPreparation=*/false);
    } else if (remaining != m_stopAfterRemainingCompletions) {
        m_stopAfterRemainingCompletions = remaining;
        stopAfterChanged();
    }
}

void PlayerCore::cancelStopAfter()
{
    disarmStopAfter(/*restoreGaplessPreparation=*/false);
    m_backend->stabilizeGaplessHandoff();
    prepareNext();
}

std::optional<std::int64_t> PlayerCore::pendingRestorePosition() const
{
    const auto *pending = pendingRestore();
    return pending ? std::optional(pending->restoredPositionMs) : std::nullopt;
}

const PlayerCore::ServiceStart *PlayerCore::pendingRestore() const
{
    const ServiceStart *start = m_pendingServiceStart ? &*m_pendingServiceStart : m_routeWait ? &m_routeWait->start : nullptr;
    return start && start->restoredPositionMs >= 0 ? start : nullptr;
}

std::int64_t PlayerCore::seekPosition() const
{
    if (const auto pending = pendingRestorePosition()) return *pending;
    return m_withdrawnServicePosition.value_or(std::max<std::int64_t>(0, m_backend->resumePosition()));
}

void PlayerCore::seekRelative(std::int64_t offsetMs)
{
    const std::int64_t duration = std::max<std::int64_t>(0, m_backend->duration());
    const std::int64_t requested = seekPosition() + offsetMs;
    seekTo(duration > 0 ? std::clamp<std::int64_t>(requested, 0, duration) : std::max<std::int64_t>(0, requested));
}

void PlayerCore::seekTo(std::int64_t positionMs)
{
    ++m_previousSearch;
    disarmServiceHandoff("seek");
    positionMs = std::max<std::int64_t>(0, positionMs);
    if (pendingRestore()) {
        auto &pending = m_pendingServiceStart ? *m_pendingServiceStart : m_routeWait->start;
        const int row = m_pendingServiceStart ? m_queueIndex : indexOfOccurrence(m_routeWait->occurrenceId);
        const std::int64_t length = row >= 0 && row < std::ssize(m_queue) ? m_queue.at(row).durationMs : 0;
        if (length > 0) positionMs = std::min(positionMs, std::max<std::int64_t>(0, length - 250));
        pending.restoredPositionMs = positionMs;
        return;
    }
    const std::int64_t serviceDuration = m_currentTrack.hasServiceSource()
        ? std::max(m_currentTrack.durationMs, m_activeSource.metadata.durationMs)
        : 0;
    const std::int64_t duration = m_currentTrack.hasServiceSource()
        ? (serviceDuration > 0 ? std::max<std::int64_t>(m_backend->duration(), serviceDuration) : 0)
        : std::max<std::int64_t>(m_backend->duration(), m_currentTrack.durationMs);
    const auto from = seekPosition();
    const bool withdrawn = !m_backend->hasSource() && m_sessionTracker->hasSession()
        && m_currentTrack.hasServiceSource() && currentOccurrenceId() == m_currentTrack.queueOccurrenceId;
    if (duration > 0 && positionMs >= duration) {
        const auto backendState = m_backend->state();
        const bool activePlaying = !withdrawn
            && !m_pendingServiceResume
            && (backendState == PlaybackBackend::State::Playing
                || (backendState == PlaybackBackend::State::Buffering && m_backend->sourceStartPending()));
        if (activePlaying) {
            m_sessionTracker->seek(from, duration);
            finishCurrentTrack(std::nullopt, /*emitFinishedSignal=*/false,
                               PlaybackSessionEvent::EndReason::Skipped);
            return;
        }
        positionMs = std::max<std::int64_t>(0, duration - 250);
    }
    if (withdrawn) m_withdrawnServicePosition = positionMs;
    if (m_pendingServiceResume) m_pendingServiceResume->position = positionMs;
    m_sessionTracker->seek(from, positionMs);
    if (!withdrawn) m_backend->seek(positionMs);
    if (!m_playInstanceId.empty()
        && (m_playInstanceState == muzaiten::PlayInstanceState::Audible
            || m_playInstanceState == muzaiten::PlayInstanceState::Paused)) {
        publishTimebaseSnapshot(positionMs, m_playInstanceRate);
    }
    if (duration > 0 && positionMs >= std::max<std::int64_t>(0, duration - 10000)) prepareNext();
}

void PlayerCore::setVolume(double volume0To1)
{
    m_volume = std::clamp(volume0To1, 0.0, 1.0);
    m_backend->setVolume(m_volume);
    volumeChanged(m_volume);
}

void PlayerCore::appendAndPlay(const Track &track, const std::string &actorId, int insertRow, std::uint64_t timingAttempt)
{
    if (!acceptTrack(track)) {
        if (timingAttempt) PlaybackTiming::mark(timingAttempt, "play-rejected", false);
        return;
    }
    m_routeWait.reset();

    for (int index = 0; index < std::ssize(m_queue); ++index) {
        auto &queued = m_queue[index];
        if (queued.path != track.path) continue;
        if (track.localFile) {
            if (!queued.localFile || queued.localFile->id != track.localFile->id) continue;
            if (queued.localCatalogue && track.localCatalogue
                && queued.selectionKey() != track.selectionKey()) continue;
            if (!track.localCatalogue && !queued.queueOccurrenceBody.empty()
                && (queued.localFile != track.localFile || resolvePath(queued) != track.path)) continue;
            if (queued.queueOccurrenceBody.empty() && queued.localFile != track.localFile) {
                auto refreshed = track;
                refreshed.queueOccurrenceId = queued.queueOccurrenceId;
                if (!refreshed.localCatalogue) refreshed.localCatalogue = queued.localCatalogue;
                queued = std::move(refreshed);
                queueTracksChanged({index});
            }
        }
        playAt(index, true, false, /*explicitJump=*/true, true, ResolvePurpose::Play, timingAttempt);
        return;
    }

    if (insertRow >= 0 && insertRow < std::ssize(m_queue)) {
        insertTracksAt(insertRow, {track}, actorId);
        playAt(insertRow, true, false, /*explicitJump=*/true, true, ResolvePurpose::Play, timingAttempt);
        return;
    }

    const std::string prevAnchor = m_queue.empty() ? std::string{} : m_queue.back().queueOccurrenceId;
    const std::string playNextBefore = playNextBoundaryOccurrenceId();
    cancelPendingInjectedServiceStart();
    aboutToAddTracks(std::vector<Track>{track});
    const Track added = queueOccurrence(track, m_queue);
    m_queue.push_back(added);
    const std::uint64_t seq = nextQueueOpSeq();
    const std::vector<std::string> touchedIds{added.queueOccurrenceId};
    pushOccurrenceTouch(touchedIds, seq);
    if (!m_suppressQueueUndo) {
        QueueUndoOp op;
        op.kind = QueueUndoOp::Kind::Insert;
        op.opSeq = seq;
        op.actorId = normalizeActorId(actorId);
        op.touchedOccurrenceIds = touchedIds;
        op.playNextBoundaryBefore = playNextBefore;
        op.playNextBoundaryAfter = playNextBoundaryOccurrenceId();
        op.insertedTracks = {added};
        op.insertPrevAnchorOccId = prevAnchor;
        pushActorUndoOp(actorId, std::move(op));
        recordQueueHistory(actorId, std::string("append"), touchedIds);
    }
    m_queueRevision->advance();
    queueChanged();
    playAt(static_cast<int>(m_queue.size() - 1), true, false, /*explicitJump=*/true, true, ResolvePurpose::Play, timingAttempt);
}

void PlayerCore::playTracksNext(const std::vector<Track> &tracks, const std::string &actorId)
{
    std::vector<Track> accepted;
    accepted.reserve(tracks.size());
    for (const Track &track : tracks) {
        if (acceptTrack(track)) accepted.push_back(track);
    }
    if (accepted.empty()) {
        return;
    }
    cancelPendingInjectedServiceStart();
    m_backend->stabilizeGaplessHandoff();
    aboutToAddTracks(accepted);

    std::vector<std::string> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);
    const std::string playNextBefore = playNextBoundaryOccurrenceId();

    if (m_queueIndex < 0 || m_queue.empty()) {
        const std::string prevAnchor = m_queue.empty() ? std::string{} : m_queue.back().queueOccurrenceId;
        const int start = static_cast<int>(m_queue.size());
        std::vector<Track> insertedTracks = queueOccurrences(accepted, m_queue);
        const std::vector<std::string> ids = occurrenceIds(insertedTracks);
        m_queue.insert(m_queue.end(), insertedTracks.begin(), insertedTracks.end());
        const std::uint64_t seq = nextQueueOpSeq();
        pushOccurrenceTouch(ids, seq);
        if (!m_suppressQueueUndo) {
            QueueUndoOp op;
            op.kind = QueueUndoOp::Kind::Insert;
            op.opSeq = seq;
            op.actorId = normalizeActorId(actorId);
            op.touchedOccurrenceIds = ids;
            op.playNextBoundaryBefore = playNextBefore;
            op.playNextBoundaryAfter = playNextBoundaryOccurrenceId();
            op.insertedTracks = std::move(insertedTracks);
            op.insertPrevAnchorOccId = prevAnchor;
            op.insertWasPlayNext = true;
            pushActorUndoOp(actorId, std::move(op));
            recordQueueHistory(actorId, std::string("play-next"), ids);
        }
        playNextAdded(ids);
        m_queueRevision->advance();
        if (m_queueIndex < 0 && start < std::ssize(m_queue)) {
            // Show the new rows, then start playback (playAt prepares next).
            queueChanged();
            playAt(start);
        } else {
            prepareNext();
            queueChanged();
        }
        return;
    }

    int insertAt = m_playNextInsertIndex;
    if (insertAt <= m_queueIndex || insertAt > std::ssize(m_queue)) {
        insertAt = m_queueIndex + 1;
    }
    const std::string prevAnchor = insertAt > 0 ? m_queue.at(insertAt - 1).queueOccurrenceId : std::string{};
    const std::string nextAnchor = insertAt < std::ssize(m_queue) ? m_queue.at(insertAt).queueOccurrenceId : std::string{};

    std::vector<Track> insertedTracks = queueOccurrences(accepted, m_queue);
    const std::vector<std::string> ids = occurrenceIds(insertedTracks);
    const int inserted = static_cast<int>(insertedTracks.size());
    m_queue.insert(m_queue.begin() + insertAt, insertedTracks.begin(), insertedTracks.end());

    m_playNextInsertIndex = insertAt + inserted;
    const std::uint64_t seq = nextQueueOpSeq();
    pushOccurrenceTouch(ids, seq);
    if (!m_suppressQueueUndo) {
        QueueUndoOp op;
        op.kind = QueueUndoOp::Kind::Insert;
        op.opSeq = seq;
        op.actorId = normalizeActorId(actorId);
        op.touchedOccurrenceIds = ids;
        op.playNextBoundaryBefore = playNextBefore;
        op.playNextBoundaryAfter = playNextBoundaryOccurrenceId();
        op.insertedTracks = std::move(insertedTracks);
        op.insertPrevAnchorOccId = prevAnchor;
        op.insertNextAnchorOccId = nextAnchor;
        op.insertWasPlayNext = true;
        pushActorUndoOp(actorId, std::move(op));
        recordQueueHistory(actorId, std::string("play-next"), ids);
    }
    playNextAdded(ids);
    followRouteWaitRow();
    remapShuffleStateByOccurrence(oldOrder);
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
}

bool PlayerCore::appendChangesSuccessor() const
{
    if (m_preparedOccurrenceId.empty() || m_queueIndex < 0) return true;
    // In queue order an added song follows the last row, where Repeat All had
    // prepared the first row again.
    return m_queueIndex + 1 >= std::ssize(m_queue) && (m_shuffleMode == ShuffleMode::Off || m_radioActive);
}

void PlayerCore::appendTracks(const std::vector<Track> &tracks, const std::string &actorId)
{
    std::vector<Track> accepted;
    accepted.reserve(tracks.size());
    for (const Track &track : tracks) {
        if (acceptTrack(track)) accepted.push_back(track);
    }
    if (accepted.empty()) {
        return;
    }
    cancelPendingInjectedServiceStart();
    // Keep an armed in-queue successor across a tail append, and publish
    // a successor already claimed by the pipeline before editing the queue.
    if (appendChangesSuccessor()) {
        m_backend->stabilizeGaplessHandoff();
    } else {
        m_backend->commitClaimedServiceHandoff();
    }
    aboutToAddTracks(accepted);
    const std::string prevAnchor = m_queue.empty() ? std::string{} : m_queue.back().queueOccurrenceId;
    const std::string playNextBefore = playNextBoundaryOccurrenceId();
    std::vector<Track> insertedTracks = queueOccurrences(accepted, m_queue);
    const std::vector<std::string> ids = occurrenceIds(insertedTracks);
    m_queue.insert(m_queue.end(), insertedTracks.begin(), insertedTracks.end());
    collapsePlayNextIfStale();
    const std::uint64_t seq = nextQueueOpSeq();
    pushOccurrenceTouch(ids, seq);
    if (!m_suppressQueueUndo) {
        QueueUndoOp op;
        op.kind = QueueUndoOp::Kind::Insert;
        op.opSeq = seq;
        op.actorId = normalizeActorId(actorId);
        op.touchedOccurrenceIds = ids;
        op.playNextBoundaryBefore = playNextBefore;
        op.playNextBoundaryAfter = playNextBoundaryOccurrenceId();
        op.insertedTracks = std::move(insertedTracks);
        op.insertPrevAnchorOccId = prevAnchor;
        pushActorUndoOp(actorId, std::move(op));
        recordQueueHistory(actorId, std::string("append"), ids);
    }
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
}

void PlayerCore::restoreEnqueuedTracks(const std::vector<std::pair<std::ptrdiff_t, Track>> &placements)
{
    cancelPendingInjectedServiceStart();
    m_backend->stabilizeGaplessHandoff();
    std::vector<std::string> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);
    for (const auto &[place, track] : placements) {
        if (!acceptTrack(track)) continue;
        const auto index = std::clamp(place, std::ptrdiff_t{0}, std::ssize(m_queue));
        m_queue.insert(m_queue.begin() + index, track);
        if (index <= m_queueIndex) ++m_queueIndex;
        if (index < m_playNextInsertIndex) ++m_playNextInsertIndex;
    }
    followRouteWaitRow();
    remapShuffleStateByOccurrence(oldOrder);
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
}

void PlayerCore::injectTracks(const std::vector<Track> &tracks)
{
    // Runtime-internal injections append at the tail and never push undo entries.
    if (appendChangesSuccessor()) {
        m_backend->stabilizeGaplessHandoff();
    }
    std::vector<std::string> ids;
    for (const Track &track : tracks) {
        if (!acceptTrack(track)) {
            continue;
        }
        const Track occ = queueOccurrence(track, m_queue);
        aboutToInjectLibraryTrack(occ);
        m_queue.push_back(occ);
        m_runtimeInjectedOccurrences.insert(occ.queueOccurrenceId);
        ids.push_back(occ.queueOccurrenceId);
    }
    if (ids.empty()) {
        return;
    }
    cancelPendingInjectedServiceStart();
    collapsePlayNextIfStale();
    m_queueRevision->advance();
    prepareNext();
    recommendationsAdded(ids);
    queueChanged();
}

std::vector<std::string> PlayerCore::insertContinuationTracksAt(int destinationRow, const std::vector<Track> &tracks)
{
    std::vector<Track> accepted;
    accepted.reserve(tracks.size());
    for (const Track &track : tracks) {
        if (acceptTrack(track)) accepted.push_back(track);
    }
    if (accepted.empty()) {
        return {};
    }
    cancelPendingInjectedServiceStart();
    const int insertAt = std::clamp(destinationRow, 0, static_cast<int>(m_queue.size()));
    const bool touchesActiveOrSuccessor = m_preparedOccurrenceId.empty()
        || m_queueIndex < 0
        || insertAt <= m_queueIndex + 1
        || (m_preparedNext.index >= 0 && insertAt <= m_preparedNext.index);
    if (touchesActiveOrSuccessor) {
        m_backend->stabilizeGaplessHandoff();
    } else {
        m_backend->commitClaimedServiceHandoff();
    }

    std::vector<std::string> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);

    const int oldQueueIndex = m_queueIndex;
    const int oldPlayNextInsertIndex = m_playNextInsertIndex;
    const std::vector<Track> insertedTracks = queueOccurrences(accepted, m_queue);
    std::vector<std::string> ids = occurrenceIds(insertedTracks);
    const int inserted = static_cast<int>(insertedTracks.size());
    m_queue.insert(m_queue.begin() + insertAt, insertedTracks.begin(), insertedTracks.end());
    m_runtimeInjectedOccurrences.insert(ids.begin(), ids.end());
    if (oldQueueIndex >= insertAt) {
        m_queueIndex = oldQueueIndex + inserted;
    }
    if (oldPlayNextInsertIndex > oldQueueIndex && oldPlayNextInsertIndex > insertAt) {
        m_playNextInsertIndex = oldPlayNextInsertIndex + inserted;
    } else if (oldQueueIndex >= insertAt && oldPlayNextInsertIndex == oldQueueIndex + 1) {
        m_playNextInsertIndex = m_queueIndex + 1;
    }
    collapsePlayNextIfStale();
    followRouteWaitRow();
    remapShuffleStateByOccurrence(oldOrder);
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
    playNextRangeChanged();
    return ids;
}

void PlayerCore::insertTracksAt(int destinationRow, const std::vector<Track> &tracks, const std::string &actorId)
{
    std::vector<Track> accepted;
    accepted.reserve(tracks.size());
    for (const Track &track : tracks) {
        if (acceptTrack(track)) accepted.push_back(track);
    }
    if (accepted.empty()) {
        return;
    }
    cancelPendingInjectedServiceStart();
    const int clampedDest = std::clamp(destinationRow, 0, static_cast<int>(m_queue.size()));
    const bool touchesActiveOrSuccessor = m_preparedOccurrenceId.empty()
        || m_queueIndex < 0
        || clampedDest <= m_queueIndex + 1
        || (m_preparedNext.index >= 0 && clampedDest <= m_preparedNext.index);
    if (touchesActiveOrSuccessor) {
        m_backend->stabilizeGaplessHandoff();
    } else {
        m_backend->commitClaimedServiceHandoff();
    }
    aboutToAddTracks(accepted);

    std::vector<std::string> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);
    const std::string playNextBefore = playNextBoundaryOccurrenceId();

    const int insertAt = std::clamp(destinationRow, 0, static_cast<int>(m_queue.size()));
    const std::string prevAnchor = insertAt > 0 ? m_queue.at(insertAt - 1).queueOccurrenceId : std::string{};
    const std::string nextAnchor = insertAt < std::ssize(m_queue) ? m_queue.at(insertAt).queueOccurrenceId : std::string{};
    const int oldQueueIndex = m_queueIndex;
    const int oldPlayNextInsertIndex = m_playNextInsertIndex;
    std::vector<Track> insertedTracks = queueOccurrences(accepted, m_queue);
    const std::vector<std::string> ids = occurrenceIds(insertedTracks);
    const int inserted = static_cast<int>(insertedTracks.size());
    m_queue.insert(m_queue.begin() + insertAt, insertedTracks.begin(), insertedTracks.end());
    if (oldQueueIndex >= insertAt) {
        m_queueIndex = oldQueueIndex + inserted;
    }
    if (oldPlayNextInsertIndex > oldQueueIndex && oldPlayNextInsertIndex > insertAt) {
        m_playNextInsertIndex = oldPlayNextInsertIndex + inserted;
    } else if (oldQueueIndex >= insertAt && oldPlayNextInsertIndex == oldQueueIndex + 1) {
        m_playNextInsertIndex = m_queueIndex + 1;
    }
    collapsePlayNextIfStale();
    const std::uint64_t seq = nextQueueOpSeq();
    pushOccurrenceTouch(ids, seq);
    if (!m_suppressQueueUndo) {
        QueueUndoOp op;
        op.kind = QueueUndoOp::Kind::Insert;
        op.opSeq = seq;
        op.actorId = normalizeActorId(actorId);
        op.touchedOccurrenceIds = ids;
        op.playNextBoundaryBefore = playNextBefore;
        op.playNextBoundaryAfter = playNextBoundaryOccurrenceId();
        op.insertedTracks = std::move(insertedTracks);
        op.insertPrevAnchorOccId = prevAnchor;
        op.insertNextAnchorOccId = nextAnchor;
        pushActorUndoOp(actorId, std::move(op));
        recordQueueHistory(actorId, std::string("insert"), ids);
    }
    followRouteWaitRow();
    remapShuffleStateByOccurrence(oldOrder);
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
    playNextRangeChanged();
}

void PlayerCore::moveRows(const std::vector<int> &rows, int destinationRow, const std::string &actorId)
{
    if (rows.empty() || m_queue.empty()) {
        return;
    }

    std::vector<int> sortedRows = rows;
    std::sort(sortedRows.begin(), sortedRows.end());
    sortedRows.erase(std::unique(sortedRows.begin(), sortedRows.end()), sortedRows.end());
    sortedRows.erase(std::remove_if(sortedRows.begin(), sortedRows.end(), [this](int row) {
                         return row < 0 || row >= std::ssize(m_queue);
                     }),
                     sortedRows.end());
    if (sortedRows.empty()) {
        return;
    }
    // Allow dropping anywhere, including above the current track: newQueueIndex
    // below tracks where the playing track lands, so playback stays correct.
    destinationRow = std::clamp(destinationRow, 0, static_cast<int>(m_queue.size()));
    const int minProtected = std::max(m_queueIndex, m_preparedNext.index);
    const bool tailOnlyReorder = !m_preparedOccurrenceId.empty()
        && m_queueIndex >= 0
        && minProtected >= 0
        && destinationRow > minProtected + 1
        && sortedRows.front() > minProtected;
    if (!tailOnlyReorder) {
        m_backend->stabilizeGaplessHandoff();
        // Re-validate indices if stabilizeGaplessHandoff committed a gapless advance.
        sortedRows.erase(std::remove_if(sortedRows.begin(), sortedRows.end(), [this](int row) {
                             return row < 0 || row >= std::ssize(m_queue);
                         }),
                         sortedRows.end());
        if (sortedRows.empty()) {
            return;
        }
        destinationRow = std::clamp(destinationRow, 0, static_cast<int>(m_queue.size()));
    }

    std::unordered_set<int> movedSet;
    movedSet.reserve(sortedRows.size());
    for (int row : sortedRows) movedSet.insert(row);

    std::vector<std::string> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);
    const std::string playNextBefore = playNextBoundaryOccurrenceId();

    std::vector<Track> moving;
    moving.reserve(sortedRows.size());
    int removedBeforeDestination = 0;
    for (int row : sortedRows) {
        moving.push_back(m_queue.at(row));
        if (row < destinationRow) {
            ++removedBeforeDestination;
        }
    }
    const int adjustedDestination = destinationRow - removedBeforeDestination;

    std::vector<Track> remaining;
    remaining.reserve(m_queue.size() - moving.size());
    int removeCursor = 0;
    for (int row = 0; row < std::ssize(m_queue); ++row) {
        if (removeCursor < std::ssize(sortedRows) && sortedRows.at(removeCursor) == row) {
            ++removeCursor;
            continue;
        }
        remaining.push_back(m_queue.at(row));
    }

    std::vector<Track> reordered = remaining;
    reordered.insert(reordered.begin() + adjustedDestination, moving.begin(), moving.end());
    bool orderChanged = reordered.size() != m_queue.size();
    for (int i = 0; !orderChanged && i < std::ssize(reordered); ++i) {
        if (reordered.at(i).queueOccurrenceId != m_queue.at(i).queueOccurrenceId
            || reordered.at(i).path != m_queue.at(i).path) {
            orderChanged = true;
        }
    }
    if (!orderChanged) {
        return;
    }

    std::vector<QueueUndoOp::MovedOccurrence> movedUndoItems;
    movedUndoItems.reserve(sortedRows.size());
    std::vector<std::string> movedIds;
    const SurvivingNeighbours neighbours = survivingNeighbours(m_queue, [&movedSet](std::size_t row) {
        return movedSet.contains(static_cast<int>(row));
    });
    for (int row : sortedRows) {
        const std::string prevOriginal = row > 0 ? m_queue.at(row - 1).queueOccurrenceId : std::string{};
        const std::string occId = m_queue.at(row).queueOccurrenceId;
        movedUndoItems.push_back({occId, prevOriginal, neighbours.before.at(row), neighbours.after.at(row)});
        movedIds.push_back(occId);
    }
    const bool newBeforeStart = adjustedDestination == 0;
    const std::string newAfterAnchor = adjustedDestination > 0
        ? remaining.at(adjustedDestination - 1).queueOccurrenceId
        : std::string{};

    m_queue = std::move(reordered);

    int newQueueIndex = -1;
    if (m_queueIndex >= 0) {
        const auto movedCurrent = std::find(sortedRows.begin(), sortedRows.end(), m_queueIndex);
        if (movedCurrent != sortedRows.end()) {
            newQueueIndex = adjustedDestination + static_cast<int>(std::distance(sortedRows.begin(), movedCurrent));
        } else {
            const int removedBeforeCurrent = static_cast<int>(std::count_if(sortedRows.begin(), sortedRows.end(), [this](int row) {
                return row < m_queueIndex;
            }));
            newQueueIndex = m_queueIndex - removedBeforeCurrent;
            if (adjustedDestination <= newQueueIndex) {
                newQueueIndex += static_cast<int>(moving.size());
            }
        }
    }
    m_queueIndex = newQueueIndex;
    // Manually reordering the upcoming tracks collapses the play-next priority
    // block only when the edit touches rows at or before the play-next boundary.
    if (!tailOnlyReorder) {
        m_playNextInsertIndex = std::clamp(m_queueIndex + 1, 0, static_cast<int>(m_queue.size()));
    }
    const std::uint64_t seq = nextQueueOpSeq();
    pushOccurrenceTouch(movedIds, seq);
    if (!m_suppressQueueUndo) {
        QueueUndoOp op;
        op.kind = QueueUndoOp::Kind::Move;
        op.opSeq = seq;
        op.actorId = normalizeActorId(actorId);
        op.touchedOccurrenceIds = movedIds;
        op.playNextBoundaryBefore = playNextBefore;
        op.playNextBoundaryAfter = playNextBoundaryOccurrenceId();
        op.movedItems = std::move(movedUndoItems);
        op.moveAfterAnchorOccId = newAfterAnchor;
        op.moveBeforeStart = newBeforeStart;
        pushActorUndoOp(actorId, std::move(op));
        recordQueueHistory(actorId, std::string("move"), movedIds);
    }
    cancelPendingInjectedServiceStart();
    followRouteWaitRow();
    remapShuffleStateByOccurrence(oldOrder);
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
}

void PlayerCore::removeRows(const std::vector<int> &rows, const std::string &actorId)
{
    if (rows.empty() || m_queue.empty()) {
        return;
    }
    m_backend->stabilizeGaplessHandoff();

    // Capture playback state before mutating: if the current track is among the
    // removed rows we advance the backend onto its successor instead of leaving
    // the (now-removed) audio playing. Only attribute playback when the removed
    // row actually owns active playback, never from a stale prior-queue source.
    const bool hadActiveCurrent = hasActivePlayback();
    const auto transport = m_backend->state();
    // A song that is still being fetched has no source yet, but it already
    // holds the listener's wish to play or to stay paused.
    const bool fetching = m_pendingServiceStart || m_pendingServiceResume;
    const bool fetchingToPlay = (m_pendingServiceStart && !m_pendingServiceStart->startPaused)
        || (m_pendingServiceResume && m_pendingServiceResume->playing);
    const bool wasPlaying = fetchingToPlay
        || (hadActiveCurrent && (transport == PlaybackBackend::State::Playing
                                 || transport == PlaybackBackend::State::Buffering));
    const bool hadSource = fetching || (hadActiveCurrent && m_backend->hasSource());

    std::vector<int> sortedRows = rows;
    std::sort(sortedRows.begin(), sortedRows.end());
    sortedRows.erase(std::unique(sortedRows.begin(), sortedRows.end()), sortedRows.end());
    sortedRows.erase(std::remove_if(sortedRows.begin(), sortedRows.end(), [this](int row) {
                         return row < 0 || row >= std::ssize(m_queue);
                     }),
                     sortedRows.end());
    if (sortedRows.empty()) {
        return;
    }

    std::unordered_set<int> removedSet;
    removedSet.reserve(sortedRows.size());
    for (int row : sortedRows) removedSet.insert(row);

    std::vector<std::string> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);
    const std::string playNextBefore = playNextBoundaryOccurrenceId();

    std::vector<QueueUndoOp::AnchoredTrack> removedUndoItems;
    removedUndoItems.reserve(sortedRows.size());
    std::vector<std::string> removedIds;
    const SurvivingNeighbours neighbours = survivingNeighbours(m_queue, [&removedSet](std::size_t row) {
        return removedSet.contains(static_cast<int>(row));
    });
    for (int row : sortedRows) {
        const std::string prevOriginal = row > 0 ? m_queue.at(row - 1).queueOccurrenceId : std::string{};
        removedUndoItems.push_back({m_queue.at(row), prevOriginal, neighbours.before.at(row),
                                    neighbours.after.at(row), row == m_queueIndex});
        removedIds.push_back(m_queue.at(row).queueOccurrenceId);
    }

    // The play-next region is [m_queueIndex+1, m_playNextInsertIndex). Removing
    // rows shifts its end left by the number of removed rows that sat before it,
    // preserving the order/size of the surviving play-next tracks (instead of
    // collapsing the region). It only empties when every play-next track is gone.
    const int oldPlayNextInsertIndex = m_playNextInsertIndex;
    std::vector<Track> remaining;
    remaining.reserve(m_queue.size());
    int newQueueIndex = -1;
    int removedBeforeCurrent = 0;
    int removedBeforePlayNextEnd = 0;
    bool removedCurrent = false;
    int removeCursor = 0;
    for (int row = 0; row < std::ssize(m_queue); ++row) {
        const bool remove = removeCursor < std::ssize(sortedRows) && sortedRows.at(removeCursor) == row;
        if (remove) {
            if (row < m_queueIndex) {
                ++removedBeforeCurrent;
            } else if (row == m_queueIndex) {
                removedCurrent = true;
            }
            if (row < oldPlayNextInsertIndex) {
                ++removedBeforePlayNextEnd;
            }
            ++removeCursor;
            continue;
        }
        remaining.push_back(m_queue.at(row));
    }

    if (!removedCurrent && m_queueIndex >= 0) {
        newQueueIndex = m_queueIndex - removedBeforeCurrent;
    } else if (!remaining.empty()) {
        newQueueIndex = std::min(m_queueIndex - removedBeforeCurrent, static_cast<int>(remaining.size()) - 1);
    }

    const bool removedQueueEnd = removedCurrent && !remaining.empty()
        && m_queueIndex - removedBeforeCurrent >= std::ssize(remaining);
    int lastRemainingRow = static_cast<int>(m_queue.size()) - 1;
    while (removedSet.contains(lastRemainingRow)) --lastRemainingRow;
    const bool lastRemainingHeard = m_shuffleVisited.contains(lastRemainingRow);
    if (removedCurrent) {
        m_pendingDsdTakeover.active = false;
        cancelMediaResolution();
        releaseActiveLease();
    }
    m_queue = remaining;
    m_queueIndex = std::clamp(newQueueIndex, -1, static_cast<int>(m_queue.size()) - 1);
    // Shift the play-next end by removals before it, then clamp into the valid
    // range; if it lands at/below m_queueIndex+1 the region empties on its own.
    m_playNextInsertIndex = std::clamp(oldPlayNextInsertIndex - removedBeforePlayNextEnd,
                                       m_queueIndex + 1, static_cast<int>(m_queue.size()));
    const std::uint64_t seq = nextQueueOpSeq();
    pushOccurrenceTouch(removedIds, seq);
    if (!m_suppressQueueUndo) {
        QueueUndoOp op;
        op.kind = QueueUndoOp::Kind::Remove;
        op.opSeq = seq;
        op.actorId = normalizeActorId(actorId);
        op.touchedOccurrenceIds = removedIds;
        op.playNextBoundaryBefore = playNextBefore;
        op.playNextBoundaryAfter = playNextBoundaryOccurrenceId();
        op.removedItems = std::move(removedUndoItems);
        pushActorUndoOp(actorId, std::move(op));
        recordQueueHistory(actorId, std::string("remove"), removedIds);
    }
    cancelPendingInjectedServiceStart();
    followRouteWaitRow();
    remapShuffleStateByOccurrence(oldOrder);
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
    if (m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)) {
        if (removedCurrent) {
            // The track playing/loaded was removed; m_queueIndex now points at the
            // one that shifted into its slot — the next in queue order (even under
            // shuffle, since this is a direct advance, not an auto-next decision).
            // Match the prior transport state: keep playing, or stay paused on the
            // new track so the backend's source doesn't lag behind the queue.
            currentIndexChanged(m_queueIndex, /*userInitiated=*/false);
            if (wasPlaying && removedQueueEnd) {
                continueAfterRemovedEnd(lastRemainingHeard);
            } else if (wasPlaying) {
                playCurrent({true, false, false});
            } else if (hadSource) {
                playCurrent({false, true, false});
            } else {
                presentTrack(m_queue.at(m_queueIndex));
            }
        } else if (!m_resolveRequest && m_currentTrack.queueOccurrenceId != m_queue.at(m_queueIndex).queueOccurrenceId) {
            // Queue-only mutations already refresh every row/index through
            // queueChanged. Re-present only when no matching track was active;
            // currentTrackChanged resets the visible and MPRIS timelines to 0.
            presentTrack(m_queue.at(m_queueIndex));
        }
    } else {
        m_sessionTracker->end(PlaybackSessionEvent::EndReason::Stopped);
        ++m_playbackCommandGeneration;
        m_currentTrack = {};
        m_pendingStagedStartPath.clear();
        m_activePlaybackDetachedByReset = false;
        disarmStopAfter(/*restoreGaplessPreparation=*/false);
        transitionPlayInstanceState(muzaiten::PlayInstanceState::Ended);
        m_backend->stop();
        playbackCleared();
    }
}

void PlayerCore::continueAfterRemovedEnd(bool currentHeard)
{
    // The queue ended with the removed song, so what follows is what follows
    // the end of a queue: the first row under repeat all, an unheard one under
    // shuffle, a new pick in a Radio session, and otherwise silence. The row
    // that became current was not heard and stays out of the shuffle history.
    if (!currentHeard) m_shuffleVisited.erase(m_queueIndex);
    AutoNext next = boundaryAutoNext();
    if (next.index < 0 && next.injected.path.empty() && m_shuffleMode != ShuffleMode::Off && !currentHeard) {
        next = {m_queueIndex, {}};
    }
    if (!next.injected.path.empty()) {
        if (applyInjectedAutoNext(next, /*userInitiated=*/false, /*recordHistory=*/false,
                                  /*endSessionAsSkipped=*/true, /*enterSkipCascade=*/true, 0)
            != InjectedAdmission::Declined) return;
    } else if (next.index >= 0) {
        recordForwardStep(-1, next.index);
        m_playNextInsertIndex = -1;
        playAt(next.index, true, false, false, /*userInitiated=*/false);
        return;
    }
    stop();
    presentTrack(m_queue.at(m_queueIndex));
}

void PlayerCore::clearKeepingCurrent(const std::string &actorId)
{
    m_backend->stabilizeGaplessHandoff();
    const bool keepCurrent = m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue);
    if (!keepCurrent) {
        clearAll(actorId);
        return;
    }
    const std::string playNextBefore = playNextBoundaryOccurrenceId();
    std::vector<QueueUndoOp::AnchoredTrack> removedUndoItems;
    std::vector<std::string> removedIds;
    if (m_queue.size() > 1) {
        const std::string currentOcc = m_queue.at(m_queueIndex).queueOccurrenceId;
        for (int row = 0; row < std::ssize(m_queue); ++row) {
            if (row == m_queueIndex) continue;
            const std::string prevOriginal = row > 0 ? m_queue.at(row - 1).queueOccurrenceId : std::string{};
            const std::string prevSurviving = row > m_queueIndex ? currentOcc : std::string{};
            const std::string nextSurviving = row < m_queueIndex ? currentOcc : std::string{};
            removedUndoItems.push_back({m_queue.at(row), prevOriginal, prevSurviving, nextSurviving, false});
            removedIds.push_back(m_queue.at(row).queueOccurrenceId);
        }
    }
    const Track current = m_queue.at(m_queueIndex);
    const bool preservePendingStagedStart = m_backend->hasSource()
        && !m_pendingStagedStartPath.empty()
        && m_pendingStagedStartPath == m_currentTrack.path
        && m_currentTrack.queueOccurrenceId == current.queueOccurrenceId;
    if (!preservePendingStagedStart) {
        m_pendingStagedStartPath.clear();
    }
    m_queue.clear();
    m_queue.push_back(current);
    m_queueIndex = 0;
    m_playNextInsertIndex = 1;
    if (!removedUndoItems.empty()) {
        const std::uint64_t seq = nextQueueOpSeq();
        pushOccurrenceTouch(removedIds, seq);
        if (!m_suppressQueueUndo) {
            QueueUndoOp op;
            op.kind = QueueUndoOp::Kind::Remove;
            op.opSeq = seq;
            op.actorId = normalizeActorId(actorId);
            op.touchedOccurrenceIds = removedIds;
            op.playNextBoundaryBefore = playNextBefore;
            op.playNextBoundaryAfter = playNextBoundaryOccurrenceId();
            op.removedItems = std::move(removedUndoItems);
            pushActorUndoOp(actorId, std::move(op));
            recordQueueHistory(actorId, std::string("clear-keeping-current"), removedIds);
        }
    }
    followRouteWaitRow();
    cancelPendingInjectedServiceStart();
    resetShuffleState();
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
    if (m_currentTrack.queueOccurrenceId != current.queueOccurrenceId) {
        presentTrack(current);
    }
}

void PlayerCore::clearAll(const std::string &actorId)
{
    const std::vector<Track> beforeQueue = m_queue;
    const std::string beforeCurOcc = currentOccurrenceId();
    const int beforeCurIndex = m_queueIndex;
    const std::string playNextBefore = playNextBoundaryOccurrenceId();
    m_failureStreakAnchorOccurrenceId.clear();
    m_pendingTrippedSourceKey.reset();
    std::vector<std::string> removedIds;
    for (const Track &t : beforeQueue) removedIds.push_back(t.queueOccurrenceId);

    ++m_playbackCommandGeneration;
    m_pendingDsdTakeover.active = false;
    clearPlaybackStall();
    cancelMediaResolution();
    releasePreparedLease();
    releaseActiveLease();
    m_activeSource = {};
    m_pendingStagedStartPath.clear();
    m_activePlaybackDetachedByReset = false;
    disarmStopAfter(/*restoreGaplessPreparation=*/false);
    m_backend->stabilizeGaplessHandoff();
    m_sessionTracker->end(PlaybackSessionEvent::EndReason::Stopped);
    m_queue.clear();
    m_queueIndex = -1;
    m_playNextInsertIndex = -1;
    m_currentTrack = {};
    if (!beforeQueue.empty()) {
        const std::uint64_t seq = nextQueueOpSeq();
        pushOccurrenceTouch(removedIds, seq);
        if (!m_suppressQueueUndo) {
            QueueUndoOp op;
            op.kind = QueueUndoOp::Kind::Replace;
            op.opSeq = seq;
            op.actorId = normalizeActorId(actorId);
            op.touchedOccurrenceIds = removedIds;
            op.playNextBoundaryBefore = playNextBefore;
            op.playNextBoundaryAfter = {};
            op.beforeQueue = beforeQueue;
            op.beforeCurrentOccurrenceId = beforeCurOcc;
            op.beforeCurrentIndex = beforeCurIndex;
            op.afterQueue = {};
            op.afterOccurrenceIds = {};
            op.afterCurrentOccurrenceId = {};
            op.replaceIntent = QueueResetIntent::IntentionalReplace;
            pushActorUndoOp(actorId, std::move(op));
            recordQueueHistory(actorId, std::string("clear-all"), removedIds);
        }
    }
    resetShuffleState();
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
    transitionPlayInstanceState(muzaiten::PlayInstanceState::Ended);
    m_backend->stop();
    playbackCleared();
}

int PlayerCore::deduplicateQueue(const std::string &actorId)
{
    if (m_queue.size() <= 1) {
        return 0;
    }
    m_backend->stabilizeGaplessHandoff();

    std::unordered_map<std::string, int> keeperForKey;
    keeperForKey.reserve(m_queue.size());
    if (m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)) {
        keeperForKey.insert_or_assign(canonicalTrackKey(m_queue.at(static_cast<std::size_t>(m_queueIndex)), m_mediaResolver), m_queueIndex);
    }
    for (int row = 0; row < std::ssize(m_queue); ++row) {
        const std::string key = canonicalTrackKey(m_queue.at(row), m_mediaResolver);
        if (!keeperForKey.contains(key)) {
            keeperForKey.insert_or_assign(key, row);
        }
    }

    std::vector<int> duplicateRows;
    for (int row = 0; row < std::ssize(m_queue); ++row) {
        const std::string key = canonicalTrackKey(m_queue.at(row), m_mediaResolver);
        if (const auto kit = keeperForKey.find(key); (kit != keeperForKey.end() ? kit->second : row) != row) {
            duplicateRows.push_back(row);
        }
    }
    if (duplicateRows.empty()) {
        return 0;
    }
    removeRows(duplicateRows, actorId);
    return static_cast<int>(duplicateRows.size());
}

std::string PlayerCore::normalizeActorId(const std::string &actorId)
{
    return actorId.empty() ? defaultActorId() : actorId;
}

std::uint64_t PlayerCore::topOccurrenceTouchSeq(const std::string &occurrenceId) const
{
    if (occurrenceId.empty()) {
        return 0;
    }
    const auto it = m_occurrenceTouchStacks.find(occurrenceId);
    return (it != m_occurrenceTouchStacks.end() && !it->second.empty()) ? it->second.back() : 0;
}

void PlayerCore::pushOccurrenceTouch(const std::vector<std::string> &occurrenceIds, std::uint64_t opSeq)
{
    for (const std::string &id : occurrenceIds) {
        if (id.empty()) {
            continue;
        }
        auto &stack = m_occurrenceTouchStacks[id];
        if (stack.empty() || stack.back() != opSeq) {
            stack.push_back(opSeq);
        }
    }
    if (m_occurrenceTouchStacks.size() > m_touchPruneThreshold) {
        pruneOccurrenceTouchStacks();
    }
}

void PlayerCore::popOccurrenceTouch(const std::vector<std::string> &occurrenceIds, std::uint64_t expectedSeq)
{
    for (const std::string &id : occurrenceIds) {
        if (id.empty()) {
            continue;
        }
        const auto it = m_occurrenceTouchStacks.find(id);
        if (it != m_occurrenceTouchStacks.end() && !it->second.empty() && it->second.back() == expectedSeq) {
            it->second.pop_back();
            if (it->second.empty()) {
                m_occurrenceTouchStacks.erase(it);
            }
        }
    }
}

bool PlayerCore::checkCausalTopTouch(const std::string &occurrenceId, const QueueUndoOp &op, bool isRedo) const
{
    if (!isRedo) {
        return topOccurrenceTouchSeq(occurrenceId) == op.opSeq;
    }
    const auto eit = op.expectedTopTouchByOccurrence.find(occurrenceId);
    return topOccurrenceTouchSeq(occurrenceId) == (eit != op.expectedTopTouchByOccurrence.end() ? eit->second : 0);
}

void PlayerCore::pruneOccurrenceTouchStacks()
{
    if (m_occurrenceTouchStacks.empty()) {
        m_touchPruneThreshold = 256;
        return;
    }
    std::unordered_set<std::uint64_t> activeUndoSeqs;
    std::unordered_set<std::string> liveOccurrences;
    liveOccurrences.reserve(m_queue.size() + 64);
    for (const Track &t : m_queue) {
        if (!t.queueOccurrenceId.empty()) {
            liveOccurrences.insert(t.queueOccurrenceId);
        }
    }
    const auto markOpOccurrences = [&liveOccurrences](const QueueUndoOp &op) {
        for (const std::string &id : op.touchedOccurrenceIds) {
            if (!id.empty()) liveOccurrences.insert(id);
        }
        for (const Track &t : op.insertedTracks) {
            if (!t.queueOccurrenceId.empty()) liveOccurrences.insert(t.queueOccurrenceId);
        }
        for (const auto &item : op.removedItems) {
            if (!item.track.queueOccurrenceId.empty()) liveOccurrences.insert(item.track.queueOccurrenceId);
        }
        for (const auto &item : op.movedItems) {
            if (!item.occurrenceId.empty()) liveOccurrences.insert(item.occurrenceId);
        }
        for (const Track &t : op.beforeQueue) {
            if (!t.queueOccurrenceId.empty()) liveOccurrences.insert(t.queueOccurrenceId);
        }
        for (const Track &t : op.afterQueue) {
            if (!t.queueOccurrenceId.empty()) liveOccurrences.insert(t.queueOccurrenceId);
        }
        for (const std::string &id : op.afterOccurrenceIds) {
            if (!id.empty()) liveOccurrences.insert(id);
        }
        for (auto expIt = op.expectedTopTouchByOccurrence.begin();
             expIt != op.expectedTopTouchByOccurrence.end(); ++expIt) {
            if (!expIt->first.empty()) liveOccurrences.insert(expIt->first);
        }
    };
    for (auto it = m_actorUndoStacks.begin(); it != m_actorUndoStacks.end(); ++it) {
        for (const QueueUndoOp &op : it->second.undoStack) {
            activeUndoSeqs.insert(op.opSeq);
            markOpOccurrences(op);
        }
        for (const QueueUndoOp &op : it->second.redoStack) {
            markOpOccurrences(op);
        }
    }
    for (auto it = m_occurrenceTouchStacks.begin(); it != m_occurrenceTouchStacks.end();) {
        if (!liveOccurrences.contains(it->first) || it->second.empty()) {
            it = m_occurrenceTouchStacks.erase(it);
            continue;
        }
        // Any entry strictly below the highest non-undoable sequence number can
        // never be exposed as the stack top again.
        auto &stack = it->second;
        std::size_t keepFrom = 0;
        for (std::ptrdiff_t i = static_cast<std::ptrdiff_t>(stack.size()) - 1; i >= 0; --i) {
            if (!activeUndoSeqs.contains(stack.at(static_cast<std::size_t>(i)))) {
                keepFrom = static_cast<std::size_t>(i);
                break;
            }
        }
        if (keepFrom > 0) {
            stack.erase(stack.begin(), stack.begin() + static_cast<std::ptrdiff_t>(keepFrom));
        }
        ++it;
    }
    m_touchPruneThreshold = std::max<std::size_t>(256, m_occurrenceTouchStacks.size() * 2);
}

void PlayerCore::pushActorUndoOp(const std::string &actorId, QueueUndoOp op)
{
    if (m_suppressQueueUndo) {
        return;
    }
    constexpr int kMaxQueueUndo = 64;
    const std::string key = normalizeActorId(actorId);
    op.actorId = key;
    auto &stacks = m_actorUndoStacks[key];
    stacks.undoStack.push_back(std::move(op));
    bool evictedOrCleared = false;
    if (stacks.undoStack.size() > kMaxQueueUndo) {
        stacks.undoStack.erase(stacks.undoStack.begin());
        evictedOrCleared = true;
    }
    if (!stacks.redoStack.empty()) {
        stacks.redoStack.clear();
        evictedOrCleared = true;
    }
    if (evictedOrCleared) {
        pruneOccurrenceTouchStacks();
    }
    queueUndoStateChanged();
}

void PlayerCore::recordQueueHistory(const std::string &actorId, const std::string &operation, const std::vector<std::string> &occurrenceIds)
{
    constexpr int kMaxHistory = 256;
    m_queueOperationHistory.push_back(QueueHistoryEntry{
        ++m_queueHistorySeq,
        nowMs(),
        normalizeActorId(actorId),
        operation,
        occurrenceIds,
    });
    if (m_queueOperationHistory.size() > kMaxHistory) {
        m_queueOperationHistory.erase(m_queueOperationHistory.begin());
    }
}

void PlayerCore::restorePlayNextBoundaryByOccurrence(const std::string &boundaryOccurrenceId)
{
    if (m_queueIndex < 0 || m_queue.empty()) {
        m_playNextInsertIndex = -1;
        return;
    }
    if (boundaryOccurrenceId.empty()) {
        m_playNextInsertIndex = m_queueIndex + 1;
        return;
    }
    const int idx = indexOfOccurrence(boundaryOccurrenceId);
    if (idx > m_queueIndex) {
        m_playNextInsertIndex = idx + 1;
    } else {
        m_playNextInsertIndex = m_queueIndex + 1;
    }
}

bool PlayerCore::hasActivePlayback() const
{
    if (m_activePlaybackDetachedByReset) {
        return false;
    }
    const std::string curOcc = currentOccurrenceId();
    if (curOcc.empty()) {
        return false;
    }
    const bool playInstanceMatchesCurrent = isPlayInstanceActive()
        && m_playInstanceOccurrenceId == curOcc;
    const bool loadedTrackMatchesCurrent = m_currentTrack.queueOccurrenceId == curOcc;
    if (!playInstanceMatchesCurrent && !loadedTrackMatchesCurrent) {
        return false;
    }
    const auto st = m_backend->state();
    return playInstanceMatchesCurrent
        || m_backend->hasSource()
        || st == PlaybackBackend::State::Playing
        || st == PlaybackBackend::State::Paused
        || st == PlaybackBackend::State::Buffering;
}

bool PlayerCore::canUndoQueueEdit(const std::string &actorId) const
{
    const auto it = m_actorUndoStacks.find(normalizeActorId(actorId));
    return it != m_actorUndoStacks.end() && !it->second.undoStack.empty();
}

bool PlayerCore::canRedoQueueEdit(const std::string &actorId) const
{
    const auto it = m_actorUndoStacks.find(normalizeActorId(actorId));
    return it != m_actorUndoStacks.end() && !it->second.redoStack.empty();
}

int PlayerCore::undoDepthForActor(const std::string &actorId) const
{
    const auto it = m_actorUndoStacks.find(normalizeActorId(actorId));
    return it == m_actorUndoStacks.end() ? 0 : static_cast<int>(it->second.undoStack.size());
}

int PlayerCore::redoDepthForActor(const std::string &actorId) const
{
    const auto it = m_actorUndoStacks.find(normalizeActorId(actorId));
    return it == m_actorUndoStacks.end() ? 0 : static_cast<int>(it->second.redoStack.size());
}

std::uint64_t PlayerCore::lastUndoOpSeqForActor(const std::string &actorId) const
{
    const auto it = m_actorUndoStacks.find(normalizeActorId(actorId));
    if (it == m_actorUndoStacks.end() || it->second.undoStack.empty()) return 0;
    return it->second.undoStack.back().opSeq;
}

bool PlayerCore::extendReplaceUndoOpWithInjected(const std::string &actorId, std::uint64_t opSeq,
                                                 const std::vector<Track> &appended)
{
    if (opSeq == 0 || appended.empty()) return false;
    const std::string key = normalizeActorId(actorId);
    auto it = m_actorUndoStacks.find(key);
    if (it == m_actorUndoStacks.end()) return false;
    for (auto opIt = it->second.undoStack.rbegin(); opIt != it->second.undoStack.rend(); ++opIt) {
        if (opIt->opSeq != opSeq) continue;
        if (opIt->kind != QueueUndoOp::Kind::Replace) return false;
        std::vector<std::string> newIds;
        newIds.reserve(appended.size());
        for (const Track &t : appended) {
            opIt->afterQueue.push_back(t);
            opIt->afterOccurrenceIds.push_back(t.queueOccurrenceId);
            opIt->touchedOccurrenceIds.push_back(t.queueOccurrenceId);
            newIds.push_back(t.queueOccurrenceId);
        }
        pushOccurrenceTouch(newIds, opSeq);
        return true;
    }
    return false;
}

bool PlayerCore::discardTopUndoOp(const std::string &actorId, std::uint64_t opSeq)
{
    if (opSeq == 0) return false;
    const std::string key = normalizeActorId(actorId);
    auto it = m_actorUndoStacks.find(key);
    if (it == m_actorUndoStacks.end() || it->second.undoStack.empty()) return false;
    const QueueUndoOp &top = it->second.undoStack.back();
    if (top.opSeq != opSeq) return false;
    popOccurrenceTouch(top.touchedOccurrenceIds, top.opSeq);
    it->second.undoStack.pop_back();
    queueUndoStateChanged();
    return true;
}

PlayerCore::UndoOutcome PlayerCore::applyUndoOp(const std::string &actorId, QueueUndoOp &op, bool isRedo,
                                                UndoPolicy policy, QueueUndoOp &inverseOut)
{
    muzaiten::native::ScopedValueRollback activeUndo(m_activeUndoOpSeq, isRedo ? std::uint64_t{0} : op.opSeq);
    m_backend->stabilizeGaplessHandoff();
    const std::string key = normalizeActorId(actorId);
    const std::string curOccBefore = currentOccurrenceId();
    const int curIdxBefore = m_queueIndex;
    const bool activePlayback = hasActivePlayback();
    const std::string playNextBefore = playNextBoundaryOccurrenceId();

    std::vector<std::string> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);

    // Rows of the queue as the operation finds it.
    std::unordered_map<std::string, int> rowByOccurrence;
    rowByOccurrence.reserve(oldOrder.size());
    for (int row = 0; row < std::ssize(oldOrder); ++row) rowByOccurrence.emplace(oldOrder.at(row), row);
    const auto rowOf = [&rowByOccurrence](const std::string &occurrenceId) {
        const auto it = occurrenceId.empty() ? rowByOccurrence.end() : rowByOccurrence.find(occurrenceId);
        return it != rowByOccurrence.end() ? it->second : -1;
    };

    const auto conflict = [this](const std::string &msg) -> UndoOutcome {
        prepareNext();
        return {UndoStatus::Conflict, std::string("undo-conflict"), msg};
    };
    // Without playback nothing else shows the row that became current.
    const auto presentCurrent = [this, activePlayback] {
        if (activePlayback || m_backend->hasSource()) return;
        const std::string current = currentOccurrenceId();
        if (current == m_currentTrack.queueOccurrenceId) return;
        if (!current.empty()) {
            presentTrack(m_queue.at(m_queueIndex));
        } else {
            m_currentTrack = {};
            m_pendingStagedStartPath.clear();
            playbackCleared();
        }
    };

    if (op.kind == QueueUndoOp::Kind::Insert) {
        // Inverse of Insert: remove only the occurrences introduced by this op.
        std::vector<int> indices;
        indices.reserve(op.insertedTracks.size());
        std::vector<std::string> touchedIds;
        for (const Track &t : op.insertedTracks) {
            const int idx = rowOf(t.queueOccurrenceId);
            if (idx < 0) {
                return conflict(std::string("Inserted queue item was already removed"));
            }
            if (!checkCausalTopTouch(t.queueOccurrenceId, op, isRedo)) {
                return conflict(std::string("Inserted queue item was modified by a later edit"));
            }
            if (activePlayback && t.queueOccurrenceId == curOccBefore) {
                return conflict(std::string("Undoing this insertion would disrupt active playback"));
            }
            indices.push_back(idx);
            touchedIds.push_back(t.queueOccurrenceId);
        }
        std::sort(indices.begin(), indices.end());
        std::unordered_set<int> removeSet(indices.begin(), indices.end());
        std::vector<QueueUndoOp::AnchoredTrack> removedForInverse;
        removedForInverse.reserve(indices.size());
        const SurvivingNeighbours neighbours = survivingNeighbours(m_queue, [&removeSet](std::size_t row) {
            return removeSet.contains(static_cast<int>(row));
        });
        for (int row : indices) {
            const std::string prevOriginal = row > 0 ? m_queue.at(row - 1).queueOccurrenceId : std::string{};
            removedForInverse.push_back({m_queue.at(row), prevOriginal, neighbours.before.at(row),
                                         neighbours.after.at(row), false});
        }
        std::vector<Track> nextQueue;
        nextQueue.reserve(m_queue.size() - indices.size());
        for (int row = 0; row < std::ssize(m_queue); ++row) {
            if (!removeSet.contains(row)) nextQueue.push_back(m_queue.at(row));
        }
        m_queue = std::move(nextQueue);
        m_queueIndex = curOccBefore.empty() ? -1 : indexOfOccurrence(curOccBefore);
        restorePlayNextBoundaryByOccurrence(op.playNextBoundaryBefore);

        inverseOut = {};
        inverseOut.kind = QueueUndoOp::Kind::Remove;
        inverseOut.opSeq = op.opSeq;
        inverseOut.actorId = key;
        inverseOut.touchedOccurrenceIds = touchedIds;
        inverseOut.playNextBoundaryBefore = playNextBefore;
        inverseOut.playNextBoundaryAfter = playNextBoundaryOccurrenceId();
        inverseOut.removedItems = std::move(removedForInverse);
        if (isRedo) {
            pushOccurrenceTouch(touchedIds, op.opSeq);
        } else {
            popOccurrenceTouch(touchedIds, op.opSeq);
            inverseOut.expectedTopTouchByOccurrence.reserve(touchedIds.size());
            for (const std::string &occ : touchedIds) {
                inverseOut.expectedTopTouchByOccurrence.insert_or_assign(occ, topOccurrenceTouchSeq(occ));
            }
        }

        followRouteWaitRow();
        cancelPendingInjectedServiceStart();
        remapShuffleStateByOccurrence(oldOrder);
        m_queueRevision->advance();
        prepareNext();
        queueChanged();
        playNextRangeChanged();
        if (m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)) {
            if (m_queueIndex != curIdxBefore) {
                currentIndexChanged(m_queueIndex, /*userInitiated=*/false);
            }
        } else if (!activePlayback && !curOccBefore.empty()) {
            m_currentTrack = {};
            m_pendingStagedStartPath.clear();
            playbackCleared();
        }
        recordQueueHistory(key, isRedo ? std::string("redo") : std::string("undo"), touchedIds);
        return {UndoStatus::Applied, {}, {}};
    }

    if (op.kind == QueueUndoOp::Kind::Remove) {
        // Inverse of Remove: re-insert each removed track at its recorded neighbor anchor.
        std::vector<std::string> touchedIds;
        for (const auto &item : op.removedItems) {
            if (rowOf(item.track.queueOccurrenceId) >= 0) {
                return conflict(std::string("Removed queue item already exists in queue"));
            }
            if (!checkCausalTopTouch(item.track.queueOccurrenceId, op, isRedo)) {
                return conflict(std::string("Removed queue item was modified by a later edit"));
            }
            if (!item.prevSurvivingOccId.empty() && !item.nextSurvivingOccId.empty()
                && rowOf(item.prevSurvivingOccId) < 0
                && rowOf(item.nextSurvivingOccId) < 0) {
                return conflict(std::string("Original anchor occurrences are no longer present"));
            }
            touchedIds.push_back(item.track.queueOccurrenceId);
        }
        std::vector<Track> reinserted;
        reinserted.reserve(op.removedItems.size());
        for (const auto &item : op.removedItems) reinserted.push_back(item.track);
        m_queue = reinsertAtAnchors(std::move(m_queue), op.removedItems, [](const QueueUndoOp::AnchoredTrack &item) {
            return item.track;
        });
        if (!curOccBefore.empty()) {
            m_queueIndex = indexOfOccurrence(curOccBefore);
        } else if (!activePlayback) {
            for (const auto &item : op.removedItems) {
                if (item.wasCurrent) {
                    m_queueIndex = indexOfOccurrence(item.track.queueOccurrenceId);
                    break;
                }
            }
        }
        // A removal that stopped the music gives its song back as the current one.
        const auto restored = std::ranges::find_if(op.removedItems, &QueueUndoOp::AnchoredTrack::wasCurrent);
        const bool restoredCurrent = !activePlayback && restored != op.removedItems.end();
        if (restoredCurrent) m_queueIndex = indexOfOccurrence(restored->track.queueOccurrenceId);
        restorePlayNextBoundaryByOccurrence(op.playNextBoundaryBefore);

        inverseOut = {};
        inverseOut.kind = QueueUndoOp::Kind::Insert;
        inverseOut.opSeq = op.opSeq;
        inverseOut.actorId = key;
        inverseOut.touchedOccurrenceIds = touchedIds;
        inverseOut.playNextBoundaryBefore = playNextBefore;
        inverseOut.playNextBoundaryAfter = playNextBoundaryOccurrenceId();
        inverseOut.insertedTracks = std::move(reinserted);
        if (isRedo) {
            pushOccurrenceTouch(touchedIds, op.opSeq);
        } else {
            popOccurrenceTouch(touchedIds, op.opSeq);
            inverseOut.expectedTopTouchByOccurrence.reserve(touchedIds.size());
            for (const std::string &occ : touchedIds) {
                inverseOut.expectedTopTouchByOccurrence.insert_or_assign(occ, topOccurrenceTouchSeq(occ));
            }
        }

        followRouteWaitRow();
        cancelPendingInjectedServiceStart();
        remapShuffleStateByOccurrence(oldOrder);
        m_queueRevision->advance();
        prepareNext();
        queueChanged();
        playNextRangeChanged();
        if (restoredCurrent) presentTrack(m_queue.at(m_queueIndex));
        if (m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)) {
            if (m_queueIndex != curIdxBefore) {
                currentIndexChanged(m_queueIndex, /*userInitiated=*/false);
            }
        }
        presentCurrent();
        recordQueueHistory(key, isRedo ? std::string("redo") : std::string("undo"), touchedIds);
        return {UndoStatus::Applied, {}, {}};
    }

    if (op.kind == QueueUndoOp::Kind::Move) {
        // Inverse of Move: verify every moved occurrence is still present and untouched by later edits.
        std::unordered_set<std::string> movedIdSet;
        std::vector<std::string> movedIds;
        movedIdSet.reserve(op.movedItems.size());
        for (const auto &item : op.movedItems) {
            if (rowOf(item.occurrenceId) < 0) {
                return conflict(std::string("Moved occurrence is no longer in the queue"));
            }
            if (!checkCausalTopTouch(item.occurrenceId, op, isRedo)) {
                return conflict(std::string("Moved occurrence was edited by another actor"));
            }
            if (!item.prevSurvivingOccId.empty() && !item.nextSurvivingOccId.empty()
                && rowOf(item.prevSurvivingOccId) < 0
                && rowOf(item.nextSurvivingOccId) < 0) {
                return conflict(std::string("Move anchors were removed by another edit"));
            }
            movedIdSet.insert(item.occurrenceId);
            movedIds.push_back(item.occurrenceId);
        }

        // Capture current anchors before moving back so redo is exact.
        std::vector<QueueUndoOp::MovedOccurrence> inverseMoved;
        inverseMoved.reserve(op.movedItems.size());
        std::unordered_map<std::string, Track> extracted;
        extracted.reserve(op.movedItems.size());
        const SurvivingNeighbours neighbours = survivingNeighbours(m_queue, [&](std::size_t row) {
            return movedIdSet.contains(m_queue.at(row).queueOccurrenceId);
        });
        for (int row = 0; row < std::ssize(m_queue); ++row) {
            const std::string &occ = m_queue.at(row).queueOccurrenceId;
            if (!movedIdSet.contains(occ)) continue;
            const std::string prevOrig = row > 0 ? m_queue.at(row - 1).queueOccurrenceId : std::string{};
            inverseMoved.push_back({occ, prevOrig, neighbours.before.at(row), neighbours.after.at(row)});
            extracted.insert_or_assign(occ, m_queue.at(static_cast<std::size_t>(row)));
        }

        std::vector<Track> working;
        working.reserve(m_queue.size());
        for (const Track &t : m_queue) {
            if (!movedIdSet.contains(t.queueOccurrenceId)) {
                working.push_back(t);
            }
        }
        working = reinsertAtAnchors(std::move(working), op.movedItems,
                                    [&extracted](const QueueUndoOp::MovedOccurrence &item) {
            return extracted.at(item.occurrenceId);
        });

        m_queue = std::move(working);
        m_queueIndex = curOccBefore.empty() ? -1 : indexOfOccurrence(curOccBefore);
        restorePlayNextBoundaryByOccurrence(op.playNextBoundaryBefore);

        inverseOut = {};
        inverseOut.kind = QueueUndoOp::Kind::Move;
        inverseOut.opSeq = op.opSeq;
        inverseOut.actorId = key;
        inverseOut.touchedOccurrenceIds = movedIds;
        inverseOut.playNextBoundaryBefore = playNextBefore;
        inverseOut.playNextBoundaryAfter = playNextBoundaryOccurrenceId();
        inverseOut.movedItems = std::move(inverseMoved);
        if (isRedo) {
            pushOccurrenceTouch(movedIds, op.opSeq);
        } else {
            popOccurrenceTouch(movedIds, op.opSeq);
            inverseOut.expectedTopTouchByOccurrence.reserve(movedIds.size());
            for (const std::string &occ : movedIds) {
                inverseOut.expectedTopTouchByOccurrence.insert_or_assign(occ, topOccurrenceTouchSeq(occ));
            }
        }

        followRouteWaitRow();
        cancelPendingInjectedServiceStart();
        remapShuffleStateByOccurrence(oldOrder);
        m_queueRevision->advance();
        prepareNext();
        queueChanged();
        playNextRangeChanged();
        if (m_queueIndex >= 0 && m_queueIndex != curIdxBefore) {
            currentIndexChanged(m_queueIndex, /*userInitiated=*/false);
        }
        recordQueueHistory(key, isRedo ? std::string("redo") : std::string("undo"), movedIds);
        return {UndoStatus::Applied, {}, {}};
    }

    // QueueUndoOp::Kind::Replace (actor-scoped undoable queue replacement)
    std::unordered_set<std::string> currentIds;
    currentIds.reserve(m_queue.size());
    for (const Track &t : m_queue) {
        currentIds.insert(t.queueOccurrenceId);
    }
    // Any non-runtime-injected occurrence touched above the causal ceiling conflicts.
    const std::uint64_t causalCeiling = (isRedo && op.hasRedoWatermark) ? op.redoWatermark : op.opSeq;
    for (const Track &t : m_queue) {
        if (m_runtimeInjectedOccurrences.contains(t.queueOccurrenceId)) {
            continue;
        }
        if (topOccurrenceTouchSeq(t.queueOccurrenceId) > causalCeiling) {
            return conflict(std::string("Queue was modified by an intervening edit after replacement"));
        }
    }
    for (const std::string &afterId : op.afterOccurrenceIds) {
        if (!currentIds.contains(afterId)) {
            return conflict(std::string("Replaced queue rows were modified or removed by another edit"));
        }
    }

    // Collect runtime-injected tracks added after the replacement so user undo never drops them.
    std::unordered_set<std::string> afterIdSet(op.afterOccurrenceIds.begin(), op.afterOccurrenceIds.end());
    std::vector<Track> preservedInjections;
    for (const Track &t : m_queue) {
        if (m_runtimeInjectedOccurrences.contains(t.queueOccurrenceId) && !afterIdSet.contains(t.queueOccurrenceId)) {
            preservedInjections.push_back(t);
        }
    }

    const std::vector<Track> currentQueueSnapshot = m_queue;
    const std::string currentOccSnapshot = curOccBefore;
    const int currentIdxSnapshot = curIdxBefore;

    std::vector<Track> restored = op.beforeQueue;
    {
        std::unordered_map<std::string, std::size_t> liveByOcc;
        liveByOcc.reserve(currentQueueSnapshot.size());
        for (std::size_t i = 0; i < currentQueueSnapshot.size(); ++i) {
            if (!currentQueueSnapshot[i].queueOccurrenceId.empty()) {
                liveByOcc.emplace(currentQueueSnapshot[i].queueOccurrenceId, i);
            }
        }
        for (Track &t : restored) {
            if (const auto it = liveByOcc.find(t.queueOccurrenceId); it != liveByOcc.end()) {
                t = currentQueueSnapshot[it->second];
            }
        }
    }
    std::unordered_set<std::string> restoredIds;
    restoredIds.reserve(restored.size() + preservedInjections.size() + 1);
    for (const Track &t : restored) restoredIds.insert(t.queueOccurrenceId);

    int newIndex = -1;
    if (activePlayback) {
        int activePos = -1;
        for (int i = 0; i < std::ssize(restored); ++i) {
            if (restored.at(i).queueOccurrenceId == curOccBefore) {
                activePos = i;
                break;
            }
        }
        if (activePos >= 0) {
            newIndex = activePos;
        } else {
            // Active playing occurrence is not in the prior queue.
            const bool activeChangedExternally = !op.afterCurrentOccurrenceId.empty()
                && curOccBefore != op.afterCurrentOccurrenceId
                && !afterIdSet.contains(curOccBefore);
            if (policy == UndoPolicy::RefuseIfWouldRemoveActive || activeChangedExternally) {
                return conflict(std::string("Undoing replacement conflicts with active playback policy"));
            }
            // Default policy: restore prior queue order/intent around active playback
            // without stopping, seeking, restarting audio, or creating a new listen.
            const Track activeTrack = m_queue.at(curIdxBefore);
            const int insertAt = op.beforeCurrentIndex >= 0
                ? std::clamp(op.beforeCurrentIndex, 0, static_cast<int>(restored.size()))
                : 0;
            restored.insert(restored.begin() + insertAt, activeTrack);
            restoredIds.insert(activeTrack.queueOccurrenceId);
            newIndex = insertAt;
        }
    } else if (!op.beforeCurrentOccurrenceId.empty()) {
        for (int i = 0; i < std::ssize(restored); ++i) {
            if (restored.at(i).queueOccurrenceId == op.beforeCurrentOccurrenceId) {
                newIndex = i;
                break;
            }
        }
    }

    for (const Track &inj : preservedInjections) {
        if (!restoredIds.contains(inj.queueOccurrenceId)) {
            restored.push_back(inj);
            restoredIds.insert(inj.queueOccurrenceId);
        }
    }

    std::vector<std::string> restoredIdList;
    restoredIdList.reserve(restored.size());
    for (const Track &t : restored) restoredIdList.push_back(t.queueOccurrenceId);

    m_queue = std::move(restored);
    m_queueIndex = newIndex;
    restorePlayNextBoundaryByOccurrence(op.playNextBoundaryBefore);

    if (isRedo) {
        pushOccurrenceTouch(op.touchedOccurrenceIds, op.opSeq);
    } else {
        popOccurrenceTouch(op.touchedOccurrenceIds, op.opSeq);
    }

    inverseOut = {};
    inverseOut.kind = QueueUndoOp::Kind::Replace;
    inverseOut.opSeq = op.opSeq;
    inverseOut.actorId = key;
    inverseOut.touchedOccurrenceIds = op.touchedOccurrenceIds;
    inverseOut.hasRedoWatermark = !isRedo;
    inverseOut.redoWatermark = isRedo ? 0 : m_queueOpSeq;
    inverseOut.playNextBoundaryBefore = playNextBefore;
    inverseOut.playNextBoundaryAfter = playNextBoundaryOccurrenceId();
    inverseOut.beforeQueue = currentQueueSnapshot;
    inverseOut.beforeCurrentOccurrenceId = currentOccSnapshot;
    inverseOut.beforeCurrentIndex = currentIdxSnapshot;
    inverseOut.afterQueue = m_queue;
    inverseOut.afterOccurrenceIds = restoredIdList;
    inverseOut.afterCurrentOccurrenceId = currentOccurrenceId();
    inverseOut.replaceIntent = op.replaceIntent;

    followRouteWaitRow();
    cancelPendingInjectedServiceStart();
    remapShuffleStateByOccurrence(oldOrder);
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
    playNextRangeChanged();
    if (m_queueIndex >= 0 && m_queueIndex != curIdxBefore) {
        currentIndexChanged(m_queueIndex, /*userInitiated=*/false);
    }
    presentCurrent();
    recordQueueHistory(key, isRedo ? std::string("redo") : std::string("undo"), restoredIdList);
    return {UndoStatus::Applied, {}, {}};
}

PlayerCore::UndoOutcome PlayerCore::undoQueueEditForActor(const std::string &actorId, UndoPolicy policy)
{
    const std::string key = normalizeActorId(actorId);
    auto it = m_actorUndoStacks.find(key);
    if (it == m_actorUndoStacks.end() || it->second.undoStack.empty()) {
        return {UndoStatus::Empty, std::string("undo-empty"), std::string("Nothing to undo")};
    }
    QueueUndoOp top = it->second.undoStack.back();
    QueueUndoOp inverse;
    const UndoOutcome outcome = applyUndoOp(key, top, /*isRedo=*/false, policy, inverse);
    if (outcome.status != UndoStatus::Applied) {
        // Conflict preserves the actor's stack intact (never silently pops or skips).
        return outcome;
    }
    it = m_actorUndoStacks.find(key);
    if (it == m_actorUndoStacks.end() || it->second.undoStack.empty()) {
        return outcome;
    }
    constexpr int kMaxQueueUndo = 64;
    it->second.undoStack.pop_back();
    it->second.redoStack.push_back(std::move(inverse));
    if (it->second.redoStack.size() > kMaxQueueUndo) {
        it->second.redoStack.erase(it->second.redoStack.begin());
        pruneOccurrenceTouchStacks();
    }
    queueUndoStateChanged();
    queueUndoApplied(top.opSeq);
    return outcome;
}

PlayerCore::UndoOutcome PlayerCore::redoQueueEditForActor(const std::string &actorId, UndoPolicy policy)
{
    const std::string key = normalizeActorId(actorId);
    auto it = m_actorUndoStacks.find(key);
    if (it == m_actorUndoStacks.end() || it->second.redoStack.empty()) {
        return {UndoStatus::Empty, std::string("redo-empty"), std::string("Nothing to redo")};
    }
    QueueUndoOp top = it->second.redoStack.back();
    QueueUndoOp inverse;
    const UndoOutcome outcome = applyUndoOp(key, top, /*isRedo=*/true, policy, inverse);
    if (outcome.status != UndoStatus::Applied) {
        return outcome;
    }
    it = m_actorUndoStacks.find(key);
    if (it == m_actorUndoStacks.end() || it->second.redoStack.empty()) {
        return outcome;
    }
    constexpr int kMaxQueueUndo = 64;
    it->second.redoStack.pop_back();
    it->second.undoStack.push_back(std::move(inverse));
    if (it->second.undoStack.size() > kMaxQueueUndo) {
        it->second.undoStack.erase(it->second.undoStack.begin());
        pruneOccurrenceTouchStacks();
    }
    queueUndoStateChanged();
    return outcome;
}

bool PlayerCore::undoQueueEdit()
{
    return undoQueueEditForActor(defaultActorId()).status == UndoStatus::Applied;
}

bool PlayerCore::redoQueueEdit()
{
    return redoQueueEditForActor(defaultActorId()).status == UndoStatus::Applied;
}

void PlayerCore::clearQueueUndoHistory()
{
    const bool hadState = !m_actorUndoStacks.empty()
        || !m_occurrenceTouchStacks.empty()
        || !m_runtimeInjectedOccurrences.empty()
        || !m_queueOperationHistory.empty();
    m_actorUndoStacks.clear();
    m_occurrenceTouchStacks.clear();
    m_touchPruneThreshold = 256;
    m_queueHistorySeq = 0;
    m_runtimeInjectedOccurrences.clear();
    m_queueOperationHistory.clear();
    if (hadState) {
        queueUndoStateChanged();
    }
}

void PlayerCore::collapsePlayNext()
{
    m_playNextInsertIndex = m_queueIndex >= 0 ? m_queueIndex + 1 : -1;
    playNextRangeChanged();
}

void PlayerCore::patchTracksFromMetadata(const std::vector<Track> &tracks)
{
    if (tracks.empty() || m_queue.empty()) {
        return;
    }

    std::unordered_map<std::string, Track> byPath;
    byPath.reserve(tracks.size());
    for (const Track &track : tracks) {
        if (!track.path.empty() && !track.hasServiceSource()) {
            byPath.insert_or_assign(track.path, track);
        }
    }
    if (byPath.empty()) {
        return;
    }

    std::vector<int> changedRows;
    bool currentTrackChangedAny = false;
    for (int row = 0; row < std::ssize(m_queue); ++row) {
        Track &queuedTrack = m_queue[row];
        if (queuedTrack.hasServiceSource()) {
            continue;
        }
        const auto it = byPath.find(queuedTrack.path);
        if (it == byPath.end() || queuedTrack.localCatalogue) {
            continue;
        }
        const std::string occurrenceId = queuedTrack.queueOccurrenceId;
        auto body = std::move(queuedTrack.queueOccurrenceBody);
        queuedTrack = it->second;
        queuedTrack.queueOccurrenceId = occurrenceId;
        queuedTrack.queueOccurrenceBody = std::move(body);
        changedRows.push_back(row);
        const bool currentOccurrence = !occurrenceId.empty()
            && m_currentTrack.queueOccurrenceId == occurrenceId;
        const bool currentWithoutOccurrence = m_currentTrack.queueOccurrenceId.empty()
            && row == m_queueIndex && m_currentTrack.path == queuedTrack.path;
        if (!m_currentTrack.localCatalogue && (currentOccurrence || currentWithoutOccurrence)) {
            m_currentTrack = queuedTrack;
            currentTrackChangedAny = true;
        }
    }

    if (changedRows.empty()) {
        return;
    }
    // Paths are unchanged, so the prepared gapless "next" stays valid; only the
    // displayed metadata refreshes.
    queueTracksChanged(changedRows);
    if (currentTrackChangedAny) {
        currentTrackUpdated(m_currentTrack);
    }
}

void PlayerCore::locateTracks(const std::vector<Track> &tracks)
{
    std::unordered_map<std::string_view, const Track *> located;
    for (const Track &track : tracks)
        if (track.localFile && !track.queueOccurrenceId.empty()) located.emplace(track.queueOccurrenceId, &track);
    const bool changed = patchExtensionRows([&](Track &row) {
        if (row.localFile || row.hasServiceSource()) return false;
        const auto found = located.find(row.queueOccurrenceId);
        if (found == located.end()) return false;
        row = *found->second;
        return true;
    });
    if (changed) prepareNext();
}

bool PlayerCore::updateExtensionArtwork(const ExtensionTrackOwnerKey &owner, const ExtensionArtworkUpdate &update)
{
    if (!owner.valid()) return false;
    return patchExtensionRows([&](Track &row) {
        if (row.path != owner.uri || (!update.albumKey.empty() && !row.extensionAlbumKey.empty()
                                      && update.albumKey != row.extensionAlbumKey)) return false;
        const auto key = playerTrackOwnerKey(row, m_mediaResolver);
        if (!key || key->extension != owner.extension || key->uri != owner.uri) return false;
        // A playback pin cannot turn a public cover into account-owned artwork.
        const bool publicArtwork = row.isPublicExtensionListing() || key->isPublic();
        const bool fallback = owner.isPublic() && !publicArtwork;
        if (!owner.isPublic() && (publicArtwork || *key != owner || !hasExplicitAccountPin(row))) return false;
        if (fallback != row.extensionArtworkPublicFallback) {
            if (update.kind != ExtensionArtworkUpdate::Kind::Heal) return false;
            return mergeExtensionArtwork(row, update.resolvedRef, update.sha256, 0, 0,
                                         update.provisional, false, fallback, true);
        }
        return update.apply(row.extensionArtworkRef, row.extensionArtworkSha256, row.extensionArtworkWidth,
                            row.extensionArtworkHeight, row.extensionArtworkProvisional, row.extensionArtworkRefDead);
    });
}

bool PlayerCore::mergeExtensionTrackMetadata(const std::vector<Track> &updates, bool fresherLive)
{
    if (updates.empty() || (m_queue.empty() && m_currentTrack.path.empty())) return false;

    std::unordered_map<ExtensionTrackOwnerKey, const Track *> byOwner;
    byOwner.reserve(updates.size());
    for (const Track &update : updates) {
        if (const auto key = playerTrackOwnerKey(update, m_mediaResolver); key && key->valid())
            byOwner.insert_or_assign(*key, &update);
    }
    if (byOwner.empty()) return false;

    const auto mergeArt = [fresherLive](Track &dst, const Track &src, bool fallback) {
        if (dst.path != src.path || (!dst.extensionAlbumKey.empty() && !src.extensionAlbumKey.empty()
                                    && dst.extensionAlbumKey != src.extensionAlbumKey)) return false;
        return mergeExtensionArtwork(dst, src.extensionArtworkRef, src.extensionArtworkSha256,
            src.extensionArtworkWidth, src.extensionArtworkHeight, src.extensionArtworkProvisional,
            src.extensionArtworkRefDead, fallback || src.extensionArtworkPublicFallback, fresherLive);
    };
    const auto mergeOne = [&](Track &dst, const Track &rawSrc, const ExtensionTrackOwnerKey &dstOwner) -> bool {
        if (!dstOwner.isPublic() && hasExplicitAccountPin(dst) != hasExplicitAccountPin(rawSrc)) return false;
        const auto srcDisplay = dstOwner.isPublic()
            ? (m_mediaResolver ? m_mediaResolver->sharedExtensionDisplay(rawSrc) : std::nullopt)
                .value_or(rawSrc.persistedDisplayFields(Track::Destination::Shared))
            : rawSrc.persistedDisplayFields(Track::Destination::Private);
        const Track &src = rawSrc;
        bool changed = false;
        if ((dst.title.empty() || (dst.extensionAccountDisplayMask & Track::AccountDisplayTitle))
            && !srcDisplay.title.empty()) {
            dst.title = srcDisplay.title;
            dst.clearAccountDisplayField(Track::AccountDisplayTitle);
            changed = true;
        }
        if (dst.artistName.empty() && !srcDisplay.artistName.empty()) {
            dst.artistName = srcDisplay.artistName;
            changed = true;
        }
        if (dst.albumTitle.empty() && !srcDisplay.albumTitle.empty()) {
            dst.albumTitle = srcDisplay.albumTitle;
            changed = true;
        }
        if (!src.date.empty()
            && (dst.date.empty()
                || (src.date.size() > dst.date.size() && src.date.starts_with(dst.date)))) {
            dst.date = src.date;
            changed = true;
        }
        if ((dst.durationMs <= 0 || (dst.extensionAccountDisplayMask & Track::AccountDisplayDuration))
            && srcDisplay.durationMs > 0) {
            dst.durationMs = srcDisplay.durationMs;
            dst.clearAccountDisplayField(Track::AccountDisplayDuration);
            changed = true;
        }
        if (dst.trackNumber <= 0 && src.trackNumber > 0) {
            dst.trackNumber = src.trackNumber;
            changed = true;
        }
        if (dst.discNumber <= 0 && src.discNumber > 0) {
            dst.discNumber = src.discNumber;
            changed = true;
        }
        if (!dst.extensionEntities && src.extensionEntities) {
            dst.extensionEntities = src.extensionEntities;
            changed = true;
        }
        if (dst.extensionAlbumKey.empty() && !src.extensionAlbumKey.empty()) {
            dst.extensionAlbumKey = src.extensionAlbumKey;
            changed = true;
        }
        if (dst.extensionArtistKey.empty() && !src.extensionArtistKey.empty()) {
            dst.extensionArtistKey = src.extensionArtistKey;
            changed = true;
        }
        if (dst.isrc.empty() && !src.isrc.empty()) {
            dst.isrc = src.isrc;
            changed = true;
        }
        if (!src.extensionLikeStatus.empty() && dst.extensionLikeStatus != src.extensionLikeStatus) {
            dst.extensionLikeStatus = src.extensionLikeStatus;
            changed = true;
        }
        if (src.hasCorePreference
            && (!dst.hasCorePreference || dst.corePreference != src.corePreference)) {
            dst.hasCorePreference = true;
            dst.corePreference = src.corePreference;
            changed = true;
        }
        if (dst.extensionListingId.empty() && !src.extensionListingId.empty()) {
            dst.extensionListingId = src.extensionListingId;
            changed = true;
        }
        if (!dst.extensionListing && src.extensionListing) {
            dst.extensionListing = src.extensionListing;
            changed = true;
        }
        if (dst.path == dstOwner.uri && mergeArt(dst, src, false)) changed = true;
        if (!dst.localCatalogue && src.localCatalogue) {
            dst.localCatalogue = src.localCatalogue;
            changed = true;
        }
        if (dst.effectiveRating0To100 < 0 && src.effectiveRating0To100 >= 0) {
            dst.effectiveRating0To100 = src.effectiveRating0To100;
            dst.hasUserRating = src.hasUserRating;
            changed = true;
        }
        return changed;
    };

    return patchExtensionRows([&](Track &dst) {
        const auto key = playerTrackOwnerKey(dst, m_mediaResolver);
        if (!key || !key->valid()) return false;
        bool changed = false;
        if (const auto oit = byOwner.find(*key); oit != byOwner.end()) changed = mergeOne(dst, *oit->second, *key);
        if (!key->isPublic() && dst.path == key->uri) {
            const ExtensionTrackOwnerKey pub{key->uri, ExtensionCatalogue::ObservationScope::Public, key->extension, {}};
            if (const auto oit = byOwner.find(pub); oit != byOwner.end()) changed = mergeArt(dst, *oit->second, true) || changed;
        }
        return changed;
    });
}

bool PlayerCore::patchHydratedExtensionQueueRows(const std::vector<Track> &hydrated)
{
    if (hydrated.empty() || (m_queue.empty() && m_currentTrack.path.empty())) return false;

    std::unordered_map<std::string, const Track *> byOccurrence;
    byOccurrence.reserve(hydrated.size());
    for (const Track &track : hydrated) {
        if (!track.queueOccurrenceId.empty()) {
            byOccurrence.insert_or_assign(track.queueOccurrenceId, &track);
        }
    }
    if (byOccurrence.empty()) return false;

    const auto sameListing = [](const std::optional<TrackListingIdentity> &a,
                                const std::optional<TrackListingIdentity> &b) -> bool {
        if (a.has_value() != b.has_value()) return false;
        if (!a) return true;
        return a->service == b->service
            && a->key == b->key
            && a->ownerExtension == b->ownerExtension
            && a->ownerAccount == b->ownerAccount
            && a->instance == b->instance
            && a->accountScoped == b->accountScoped;
    };

    return patchExtensionRows([&](Track &dst) {
        if (dst.queueOccurrenceId.empty()) return false;
        if (!dst.hasServiceSource() && dst.extensionListingId.empty()) return false;
        const auto oit = byOccurrence.find(dst.queueOccurrenceId);
        const Track *src = oit != byOccurrence.end() ? oit->second : nullptr;
        if (!src) return false;
        bool changed = false;
        if (src->localCatalogue && dst.localCatalogue != src->localCatalogue) {
            dst.localCatalogue = src->localCatalogue;
            changed = true;
        }
        if (src->extensionListing && !sameListing(dst.extensionListing, src->extensionListing)) {
            dst.extensionListing = src->extensionListing;
            changed = true;
        }
        if (dst.extensionListingId.empty() && !src->extensionListingId.empty()) {
            dst.extensionListingId = src->extensionListingId;
            changed = true;
        }
        if (src->localCatalogue) {
            if (dst.hasUserRating != src->hasUserRating
                || dst.effectiveRating0To100 != src->effectiveRating0To100) {
                dst.hasUserRating = src->hasUserRating;
                dst.effectiveRating0To100 = src->effectiveRating0To100;
                changed = true;
            }
            if (src->hasCorePreference
                && (!dst.hasCorePreference || dst.corePreference != src->corePreference)) {
                dst.hasCorePreference = true;
                dst.corePreference = src->corePreference;
                changed = true;
            }
        }
        if (dst.title.empty() && !src->title.empty()) {
            dst.title = src->title;
            changed = true;
        }
        if (dst.artistName.empty() && !src->artistName.empty()) {
            dst.artistName = src->artistName;
            changed = true;
        }
        if (dst.albumTitle.empty() && !src->albumTitle.empty()) {
            dst.albumTitle = src->albumTitle;
            changed = true;
        }
        if (dst.durationMs <= 0 && src->durationMs > 0) {
            dst.durationMs = src->durationMs;
            changed = true;
        }
        if (dst.extensionAlbumKey.empty() && !src->extensionAlbumKey.empty()) {
            dst.extensionAlbumKey = src->extensionAlbumKey;
            changed = true;
        }
        if (dst.extensionArtistKey.empty() && !src->extensionArtistKey.empty()) {
            dst.extensionArtistKey = src->extensionArtistKey;
            changed = true;
        }
        if (dst.path == src->path && !src->extensionArtworkRef.empty()
            && mergeExtensionArtwork(dst, src->extensionArtworkRef, src->extensionArtworkSha256,
                                     src->extensionArtworkWidth, src->extensionArtworkHeight,
                                     src->extensionArtworkProvisional, src->extensionArtworkRefDead,
                                     src->extensionArtworkPublicFallback, /*fresherLive=*/false)) {
            changed = true;
        }
        return changed;
    });
}

bool PlayerCore::patchExtensionRows(const std::function<bool(Track &)> &mergeRow)
{
    std::vector<int> changedRows;
    for (int row = 0; row < std::ssize(m_queue); ++row) {
        if (mergeRow(m_queue[row])) {
            changedRows.push_back(row);
        }
    }

    const bool currentChanged = mergeRow(m_currentTrack);

    if (changedRows.empty() && !currentChanged) {
        return false;
    }
    if (!changedRows.empty()) {
        queueTracksChanged(changedRows);
    }
    if (currentChanged) {
        currentTrackUpdated(m_currentTrack);
    }
    return true;
}

void PlayerCore::serviceRoutingChanged(bool approvalsSettled)
{
    const auto routing = approvalsSettled && m_mediaResolver ? m_mediaResolver->serviceRouting() : nullptr;
    if (routing) {
        std::vector<int> changed;
        for (int i = 0; i < std::ssize(m_queue); ++i) {
            const auto &row = m_queue.at(i);
            if (row.localFile || !row.extensionListing || row.extensionListing->accountScoped
                || !row.extensionListingError.empty()) continue;
            const auto route = routing->routeTrack(row);
            if (route.uri.empty() || route.uri == row.path) continue;
            if (row.queueOccurrenceId == m_currentTrack.queueOccurrenceId)
                applyPublicListingRoute(m_currentTrack, route);
            applyPublicListingRoute(m_queue[i], route);
            changed.push_back(i);
        }
        if (!changed.empty()) queueTracksChanged(changed);
    }
    if (m_currentTrack.hasServiceSource()) currentTrackUpdated(m_currentTrack);
    if (m_routeWait) {
        const auto pending = *m_routeWait;
        const int index = indexOfOccurrence(pending.occurrenceId);
        if (index < 0) {
            m_routeWait.reset();
            return;
        }
        const auto &track = m_queue.at(index);
        const auto route = m_mediaResolver->trackRoute(track);
        if (route && !m_mediaResolver->playbackWaitReason(track, *route).empty()) return;
        m_routeWait.reset();
        m_leavingRouteWait = true;
        const auto left = muzaiten::native::makeScopeGuard([this] { m_leavingRouteWait = false; });
        switch (pending.kind) {
        case RouteWait::Kind::StagedAutoNext:
            // Play during the wait asks for the song to be heard.
            if (pending.start.startPaused) stageExistingAutoNext({index, {}});
            else applyAutoNext({index, {}}, pending.userInitiated, pending.purpose, pending.endSessionAsSkipped,
                               pending.start.timingAttempt, /*startPaused=*/false);
            break;
        case RouteWait::Kind::AutoNext:
            applyAutoNext({index, {}}, pending.userInitiated, pending.purpose, pending.endSessionAsSkipped,
                          pending.start.timingAttempt, pending.start.startPaused);
            break;
        case RouteWait::Kind::PreviousShuffle:
            if (m_shuffleMode != ShuffleMode::Off && !m_shuffleHistory.empty()
                && std::clamp(m_shuffleHistory.back(), 0, static_cast<int>(m_queue.size()) - 1) == index) {
                if (blockServiceStart(m_queue.at(index), pending.start, pending.purpose,
                                      false, pending.userInitiated, RouteWait::Kind::PreviousShuffle))
                    return;
                m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
                aboutToNavigateWithoutRejecting();
                m_shuffleHistory.pop_back();
                if (m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)) {
                    m_shuffleForward.push_back(m_queueIndex);
                }
            }
            playShuffleJump(index, pending.start);
            break;
        case RouteWait::Kind::PreviousLinear:
            if (blockServiceStart(m_queue.at(index), pending.start, pending.purpose,
                                  false, pending.userInitiated, RouteWait::Kind::PreviousLinear))
                return;
            m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
            aboutToNavigateWithoutRejecting();
            m_playNextInsertIndex = -1;
            startAt(index, pending.start, false, pending.userInitiated, pending.purpose);
            break;
        case RouteWait::Kind::NextLinear:
            if (blockServiceStart(m_queue.at(index), pending.start, pending.purpose,
                                  false, pending.userInitiated, RouteWait::Kind::NextLinear))
                return;
            m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
            startAt(index, pending.start, false, pending.userInitiated, pending.purpose);
            break;
        case RouteWait::Kind::PlayCurrent:
        case RouteWait::Kind::PlayAt:
            if (index == m_queueIndex && !pending.explicitJump) {
                m_startUserInitiated = pending.userInitiated;
                playCurrent(pending.start, pending.purpose);
            } else {
                startAt(index, pending.start, pending.explicitJump, pending.userInitiated, pending.purpose);
            }
            break;
        }
        return;
    }
    if (m_waitingInjectedStart && m_pendingInjectedServiceStart) {
        m_waitingInjectedStart = false;
        const auto pending = *m_pendingInjectedServiceStart;
        if (isPendingInjectedServiceCurrent(pending.startGeneration, pending.occurrence.queueOccurrenceId))
            resolvePendingInjectedServiceStart(pending);
        else
            m_pendingInjectedServiceStart.reset();
        return;
    }
    if (m_preparedNext.index >= 0 && m_preparedNext.index < std::ssize(m_queue)
        && m_queue.at(m_preparedNext.index).hasServiceSource()) {
        releasePreparedLease();
        prepareNext();
    }
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] { maybeBootPrefetch(); });
}

void PlayerCore::markTracksMissing(const std::vector<std::string> &paths)
{
    setTracksMissing(paths, true);
}

void PlayerCore::markTracksPresent(const std::vector<std::string> &paths)
{
    setTracksMissing(paths, false);
}

void PlayerCore::setTracksMissing(const std::vector<std::string> &paths, bool missing)
{
    if (paths.empty() || m_queue.empty()) {
        return;
    }

    const std::unordered_set<std::string> changedPaths(paths.begin(), paths.end());
    if (missing && changedPaths.contains(m_preparedNext.injected.path)) {
        m_preparedContext.reset();
    }
    std::vector<int> changedRows;
    bool currentUpdated = false;
    for (int row = 0; row < std::ssize(m_queue); ++row) {
        Track &track = m_queue[row];
        if (!changedPaths.contains(track.path) || track.missing == missing) {
            continue;
        }
        track.missing = missing;
        changedRows.push_back(row);
        if (m_currentTrack.path == track.path) {
            m_currentTrack.missing = missing;
            currentUpdated = true;
        }
    }

    if (changedRows.empty()) {
        return;
    }
    queueTracksChanged(changedRows);
    if (currentUpdated) {
        currentTrackUpdated(m_currentTrack);
    }
}

void PlayerCore::updateTrackRating(const std::string &path, int rating0To100, bool hasUserRating,
                                   bool useFileFallback, const std::string &recordingSubject,
                                   const std::optional<ExtensionTrackOwnerKey> &ownerKey)
{
    const auto matchesRecording = [&](const Track &track) -> bool {
        return track.localCatalogue
            && (track.localCatalogue->recording == recordingSubject
                || track.localCatalogue->canonicalRecording == recordingSubject
                || track.localCatalogue->observedRecording == recordingSubject);
    };
    const auto matchesTrack = [&](const Track &track) -> bool {
        if (track.hasServiceSource()) {
            const bool hasBoundRecording = track.localCatalogue
                && (!track.localCatalogue->recording.empty()
                    || !track.localCatalogue->canonicalRecording.empty()
                    || !track.localCatalogue->observedRecording.empty());
            if (hasBoundRecording) {
                if (!recordingSubject.empty()) return matchesRecording(track);
                if (ownerKey && ownerKey->valid()) {
                    const auto rowOwner = playerTrackOwnerKey(track, m_mediaResolver);
                    return rowOwner && *rowOwner == *ownerKey;
                }
                return !path.empty() && track.path == path;
            }
            if (ownerKey && ownerKey->valid()) {
                const auto rowOwner = playerTrackOwnerKey(track, m_mediaResolver);
                return rowOwner && *rowOwner == *ownerKey;
            }
            if (!recordingSubject.empty()) return false;
            return !path.empty() && track.path == path;
        }
        if (!path.empty() && track.path == path) return true;
        return !recordingSubject.empty() && matchesRecording(track);
    };
    std::vector<int> changedRows;
    for (int row = 0; row < std::ssize(m_queue); ++row) {
        Track &queuedTrack = m_queue[row];
        if (!matchesTrack(queuedTrack)) {
            continue;
        }
        queuedTrack.hasUserRating = hasUserRating;
        queuedTrack.effectiveRating0To100 = hasUserRating || !useFileFallback ? rating0To100 : queuedTrack.rating0To100;
        changedRows.push_back(row);
    }
    bool currentUpdated = false;
    if (matchesTrack(m_currentTrack)) {
        m_currentTrack.hasUserRating = hasUserRating;
        m_currentTrack.effectiveRating0To100 = hasUserRating || !useFileFallback ? rating0To100 : m_currentTrack.rating0To100;
        currentUpdated = true;
    }
    if (!changedRows.empty()) {
        queueTracksChanged(changedRows);
    }
    if (currentUpdated) {
        currentTrackUpdated(m_currentTrack);
    }
}

void PlayerCore::updateTrackPreference(const std::string &path, const std::string &preference,
                                       const std::string &recordingSubject,
                                       const std::optional<ExtensionTrackOwnerKey> &ownerKey)
{
    const auto matchesRecording = [&](const Track &track) -> bool {
        return track.localCatalogue
            && (track.localCatalogue->recording == recordingSubject
                || track.localCatalogue->canonicalRecording == recordingSubject
                || track.localCatalogue->observedRecording == recordingSubject);
    };
    const auto matchesTrack = [&](const Track &track) -> bool {
        if (track.hasServiceSource()) {
            const bool hasBoundRecording = track.localCatalogue
                && (!track.localCatalogue->recording.empty()
                    || !track.localCatalogue->canonicalRecording.empty()
                    || !track.localCatalogue->observedRecording.empty());
            if (hasBoundRecording) {
                if (!recordingSubject.empty()) return matchesRecording(track);
                if (ownerKey && ownerKey->valid()) {
                    const auto rowOwner = playerTrackOwnerKey(track, m_mediaResolver);
                    return rowOwner && *rowOwner == *ownerKey;
                }
                return !path.empty() && track.path == path;
            }
            if (ownerKey && ownerKey->valid()) {
                const auto rowOwner = playerTrackOwnerKey(track, m_mediaResolver);
                return rowOwner && *rowOwner == *ownerKey;
            }
            if (!recordingSubject.empty()) return false;
            return !path.empty() && track.path == path;
        }
        if (!path.empty() && track.path == path) return true;
        return !recordingSubject.empty() && matchesRecording(track);
    };
    const std::string normalized = (preference == "like" || preference == "dislike")
        ? preference
        : std::string{};
    std::vector<int> changedRows;
    for (int row = 0; row < std::ssize(m_queue); ++row) {
        Track &queuedTrack = m_queue[row];
        if (!matchesTrack(queuedTrack)) {
            continue;
        }
        if (!queuedTrack.hasCorePreference || queuedTrack.corePreference != normalized) {
            queuedTrack.hasCorePreference = true;
            queuedTrack.corePreference = normalized;
            changedRows.push_back(row);
        }
    }
    bool currentUpdated = false;
    if (matchesTrack(m_currentTrack)
        && (!m_currentTrack.hasCorePreference || m_currentTrack.corePreference != normalized)) {
        m_currentTrack.hasCorePreference = true;
        m_currentTrack.corePreference = normalized;
        currentUpdated = true;
    }
    if (!changedRows.empty()) {
        queueTracksChanged(changedRows);
    }
    if (currentUpdated) {
        currentTrackUpdated(m_currentTrack);
    }
}

bool PlayerCore::applyRatingSync(const std::string &path, int effectiveRating0To100)
{
    const bool hasUserRating = effectiveRating0To100 >= 0;
    std::vector<int> changedRows;
    for (int row = 0; row < std::ssize(m_queue); ++row) {
        Track &queuedTrack = m_queue[row];
        if (queuedTrack.path != path) {
            continue;
        }
        queuedTrack.rating0To100 = effectiveRating0To100;
        queuedTrack.hasUserRating = hasUserRating;
        queuedTrack.effectiveRating0To100 = effectiveRating0To100;
        changedRows.push_back(row);
    }
    const bool currentUpdated = m_currentTrack.path == path;
    if (currentUpdated) {
        m_currentTrack.rating0To100 = effectiveRating0To100;
        m_currentTrack.hasUserRating = hasUserRating;
        m_currentTrack.effectiveRating0To100 = effectiveRating0To100;
    }
    if (!changedRows.empty()) {
        queueTracksChanged(changedRows);
    }
    if (currentUpdated) {
        currentTrackUpdated(m_currentTrack);
    }
    return currentUpdated;
}

void PlayerCore::resetQueue(const std::vector<Track> &tracks, int index, int playNextInsertIndex,
                            QueueResetIntent intent, const std::string &actorId, bool recordUndo,
                            bool touchOccurrences)
{
    const std::vector<Track> beforeQueue = m_queue;
    const std::string beforeCurOcc = currentOccurrenceId();
    const int beforeCurIndex = m_queueIndex;
    const std::string playNextBefore = playNextBoundaryOccurrenceId();
    m_failureStreakAnchorOccurrenceId.clear();
    m_pendingTrippedSourceKey.reset();

    std::vector<std::string> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);

    std::vector<Track> replacement;
    replacement.reserve(tracks.size());
    std::vector<bool> hadExplicitOccurrenceId;
    hadExplicitOccurrenceId.reserve(tracks.size());
    std::unordered_set<std::string> usedIds;
    usedIds.reserve(tracks.size());
    for (const Track &track : tracks) {
        if (!acceptTrack(track)) continue;
        const bool hadExplicitId = !track.queueOccurrenceId.empty();
        Track &row = replacement.emplace_back(track);
        while (row.queueOccurrenceId.empty() || usedIds.contains(row.queueOccurrenceId))
            row.queueOccurrenceId = muzaiten::musicdata::TypeId::mint("occurrence").format();
        usedIds.insert(row.queueOccurrenceId);
        hadExplicitOccurrenceId.push_back(hadExplicitId);
    }

    int targetIndex = -1;
    if (intent == QueueResetIntent::DerivedEdit && !beforeCurOcc.empty()) {
        if (index >= 0 && index < std::ssize(replacement)
            && replacement.at(index).queueOccurrenceId == beforeCurOcc) {
            targetIndex = index;
        } else {
            for (int i = 0; i < std::ssize(replacement); ++i) {
                if (replacement.at(i).queueOccurrenceId == beforeCurOcc) {
                    targetIndex = i;
                    break;
                }
            }
        }
    } else {
        targetIndex = std::clamp(index, -1, static_cast<int>(replacement.size()) - 1);
    }

    const bool activeOccurrenceRetained = !beforeCurOcc.empty()
        && targetIndex >= 0 && targetIndex < std::ssize(replacement)
        && replacement.at(targetIndex).queueOccurrenceId == beforeCurOcc;
    const bool preserveActive = intent == QueueResetIntent::DerivedEdit && activeOccurrenceRetained;

    // Determine whether the prepared successor also survives untouched so we can
    // keep active resolution, boot prefetch, prepared lease, and gapless handoff intact.
    int preservedPreparedIndex = -1;
    bool preservePrepared = false;
    if (preserveActive && m_preparedContext) {
        if (!m_preparedOccurrenceId.empty()) {
            for (int i = 0; i < std::ssize(replacement); ++i) {
                if (replacement.at(i).queueOccurrenceId == m_preparedOccurrenceId) {
                    preservedPreparedIndex = i;
                    break;
                }
            }
            if (preservedPreparedIndex >= 0 && preservedPreparedIndex != targetIndex) {
                if (m_shuffleMode == ShuffleMode::Off || (m_radioActive && m_radioTracks)) {
                    const int expectedNext = (targetIndex + 1 < std::ssize(replacement))
                        ? targetIndex + 1
                        : (m_repeatMode == RepeatMode::All && !replacement.empty() ? 0 : -1);
                    preservePrepared = (preservedPreparedIndex == expectedNext);
                } else {
                    preservePrepared = true;
                }
            }
        } else if (!m_preparedNext.injected.path.empty()) {
            const bool dup = std::ranges::any_of(replacement, [this](const Track &t) {
                return t.path == m_preparedNext.injected.path;
            });
            preservePrepared = !dup;
        }
    }

    if (!preserveActive) {
        m_bootPrefetchEligible = false;
        m_backend->stabilizeGaplessHandoff();
        m_pendingDsdTakeover.active = false;
        clearPlaybackStall();
        cancelMediaResolution();
        releaseBootPrefetch();
        releasePreparedLease();
        m_backendGaplessCleared = true;
        m_backend->prepareNext({});
    } else if (!preservePrepared) {
        m_backend->stabilizeGaplessHandoff();
        releasePreparedLease();
        m_backendGaplessCleared = true;
        m_backend->prepareNext({});
    }

    m_queue = std::move(replacement);
    m_queueIndex = targetIndex;
    if (playNextInsertIndex >= 0) {
        m_playNextInsertIndex = m_queue.empty() || m_queueIndex < 0
            ? -1
            : std::clamp(playNextInsertIndex, m_queueIndex + 1, static_cast<int>(m_queue.size()));
    } else if (preserveActive) {
        restorePlayNextBoundaryByOccurrence(playNextBefore);
    } else {
        m_playNextInsertIndex = m_queue.empty() || m_queueIndex < 0
            ? -1
            : std::clamp(playNextInsertIndex, m_queueIndex + 1, static_cast<int>(m_queue.size()));
    }

    if (preservePrepared) {
        if (!m_preparedOccurrenceId.empty()) {
            m_preparedNext.index = preservedPreparedIndex;
        }
        remapShuffleStateByOccurrence(oldOrder);
        m_preparedContext = decisionContext();
    } else {
        m_preparedNext = {};
        m_preparedContext.reset();
        m_preparedOccurrenceId.clear();
        if (preserveActive) {
            remapShuffleStateByOccurrence(oldOrder);
        } else {
            resetShuffleState();
        }
    }

    const bool stagedRowPreserved = activeOccurrenceRetained
        || (intent == QueueResetIntent::IntentionalReplace
            && m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)
            && !hadExplicitOccurrenceId.at(m_queueIndex)
            && m_queue.at(m_queueIndex).path == m_currentTrack.path);
    if (!stagedRowPreserved || m_pendingStagedStartPath != m_currentTrack.path) {
        m_pendingStagedStartPath.clear();
    }
    m_queueRevision->advance();
    if (!preserveActive) {
        ++m_queueResetGeneration;
        m_activePlaybackDetachedByReset = true;
    }

    std::vector<std::string> afterIds;
    afterIds.reserve(m_queue.size());
    for (const Track &t : m_queue) afterIds.push_back(t.queueOccurrenceId);
    std::uint64_t seq = 0;
    if (touchOccurrences || (recordUndo && !m_suppressQueueUndo)) {
        seq = nextQueueOpSeq();
        pushOccurrenceTouch(afterIds, seq);
    }

    if (recordUndo && !m_suppressQueueUndo) {
        QueueUndoOp op;
        op.kind = QueueUndoOp::Kind::Replace;
        op.opSeq = seq;
        op.actorId = normalizeActorId(actorId);
        op.touchedOccurrenceIds = afterIds;
        op.playNextBoundaryBefore = playNextBefore;
        op.playNextBoundaryAfter = playNextBoundaryOccurrenceId();
        op.beforeQueue = beforeQueue;
        op.beforeCurrentOccurrenceId = beforeCurOcc;
        op.beforeCurrentIndex = beforeCurIndex;
        op.afterQueue = m_queue;
        op.afterOccurrenceIds = afterIds;
        op.afterCurrentOccurrenceId = currentOccurrenceId();
        op.replaceIntent = intent;
        pushActorUndoOp(actorId, std::move(op));
        recordQueueHistory(actorId,
                           intent == QueueResetIntent::DerivedEdit ? std::string("replace-derived")
                                                                   : std::string("replace"),
                           afterIds);
    }
    queueReset();
}

void PlayerCore::patchExtensionIdentity(const ExtensionTrackOwnerKey &ownerKey,
                                        const LocalCatalogueIdentity &catalogue,
                                        const std::string &listingId)
{
    if (!ownerKey.valid()) return;
    const auto matchesRow = [&](const Track &track) -> bool {
        if (!track.hasServiceSource()) return false;
        if (!track.extensionListingId.empty() && !listingId.empty() && track.extensionListingId != listingId)
            return false;
        const auto rowOwner = playerTrackOwnerKey(track, m_mediaResolver);
        return rowOwner && *rowOwner == ownerKey;
    };
    bool queueTouched = false;
    bool preparedRowMatched = false;
    for (Track &row : m_queue) {
        if (!matchesRow(row)) continue;
        row.localCatalogue = catalogue;
        if (!listingId.empty()) row.extensionListingId = listingId;
        if (!m_preparedOccurrenceId.empty() && row.queueOccurrenceId == m_preparedOccurrenceId) {
            preparedRowMatched = true;
        }
        queueTouched = true;
    }
    const bool currentRowMatched = matchesRow(m_currentTrack);
    if (currentRowMatched) {
        m_currentTrack.localCatalogue = catalogue;
        if (!listingId.empty()) m_currentTrack.extensionListingId = listingId;
    }
    if (!listingId.empty()) {
        if (currentRowMatched && m_activeSource.listingId.empty() && m_activeSource.mediaPath == ownerKey.uri
            && (m_activeSource.queueOccurrenceId.empty()
                || m_activeSource.queueOccurrenceId == m_currentTrack.queueOccurrenceId)) {
            m_activeSource.listingId = listingId;
        }
        if (preparedRowMatched && m_preparedSource.listingId.empty() && m_preparedSource.mediaPath == ownerKey.uri) {
            m_preparedSource.listingId = listingId;
        }
    }
    if (queueTouched) {
        queueChanged();
    }
}

void PlayerCore::patchExtensionIdentity(const std::string &path, const LocalCatalogueIdentity &catalogue,
                                        const std::string &listingId, const ExtensionIdentityScope &scope)
{
    const auto ref = MediaRef::fromUri(path);
    if (!ref || ref->extensionId.empty() || ref->item.empty()) return;
    ExtensionTrackOwnerKey key;
    key.uri = ref->toUri();
    key.extension = ref->extensionId;
    if (scope.publicScope) {
        key.scope = ExtensionCatalogue::ObservationScope::Public;
    } else {
        key.scope = ExtensionCatalogue::ObservationScope::Account;
        key.account = scope.connectionId.empty()
            ? std::string(ExtensionCatalogue::extensionOwnerAccountToken)
            : scope.connectionId;
    }
    patchExtensionIdentity(key, catalogue, listingId);
}

void PlayerCore::backfillCurrentTrackDuration(std::int64_t durationMs)
{
    if (durationMs <= 0 || m_queueIndex < 0 || m_queueIndex >= std::ssize(m_queue)) return;
    if (!m_currentTrack.hasServiceSource()) return;
    const auto currentOwner = playerTrackOwnerKey(m_currentTrack, m_mediaResolver);
    const bool currentIsPublic = currentOwner && currentOwner->isPublic();
    const bool markAccountDuration = currentIsPublic && !m_activeSource.connectionId.empty();
    const std::string supplierExt = !m_activeSource.extensionId.empty()
        ? m_activeSource.extensionId
        : (currentOwner ? currentOwner->extension : std::string{});
    std::vector<int> updatedRows;
    for (int i = 0; i < std::ssize(m_queue); ++i) {
        if (m_queue[i].durationMs > 0) continue;
        bool matches = false;
        if (m_queue[i].queueOccurrenceId == m_currentTrack.queueOccurrenceId) {
            matches = true;
        } else if (currentOwner && !currentIsPublic) {
            const auto rowOwner = playerTrackOwnerKey(m_queue[i], m_mediaResolver);
            matches = rowOwner && *rowOwner == *currentOwner;
        }
        if (matches) {
            m_queue[i].durationMs = durationMs;
            if (markAccountDuration) {
                m_queue[i].markAccountDisplayField(Track::AccountDisplayDuration, supplierExt,
                                                   m_activeSource.connectionId);
            }
            updatedRows.push_back(i);
        }
    }
    bool currentUpdated = false;
    if (m_currentTrack.durationMs <= 0) {
        m_currentTrack.durationMs = durationMs;
        if (markAccountDuration) {
            m_currentTrack.markAccountDisplayField(Track::AccountDisplayDuration, supplierExt,
                                                   m_activeSource.connectionId);
        }
        currentUpdated = true;
    }
    if (!updatedRows.empty()) {
        queueTracksChanged(updatedRows);
    }
    if (currentUpdated) {
        currentTrackUpdated(m_currentTrack);
        extensionTrackMetadataBackfilled(m_currentTrack);
    }
}

void PlayerCore::presentTrack(const Track &track)
{
    if (!track.path.empty() && !acceptTrack(track)) return;
    m_pendingStagedStartPath.clear();
    m_currentTrack = track;
    currentTrackChanged(m_currentTrack, /*notifyScrobbler=*/false);
}

void PlayerCore::armBootPrefetchForRestoredCurrent()
{
    m_bootPrefetchEligible = m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)
        && m_queue.at(m_queueIndex).queueOccurrenceId == m_currentTrack.queueOccurrenceId
        && m_currentTrack.hasServiceSource();
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] { maybeBootPrefetch(); });
}

void PlayerCore::prepareNext()
{
    recountStopAfter();
    const bool stopGapless = m_stopAfterMode == StopAfterMode::NaturalCompletions
        && m_stopAfterRemainingCompletions == 1;
    if (stopGapless && m_preservePreparedNextForStopAfter) {
        const auto pending = std::exchange(m_prepareResolveRequest, 0);
        if (m_mediaResolver && pending) m_mediaResolver->cancel(pending);
        const std::uint64_t generation = ++m_prepareNextGeneration;
        m_preparedSourceGeneration = generation;
        m_backendGaplessCleared = true;
        m_backend->setGaplessStopPending(true);
        if (generation != m_prepareNextGeneration) {
            return;
        }
        m_backend->prepareNext({});
        return;
    }
    if (m_queueIndex < 0 || m_queueIndex >= std::ssize(m_queue) || repeatsSong()) {
        const auto pending = std::exchange(m_prepareResolveRequest, 0);
        if (m_mediaResolver && pending) m_mediaResolver->cancel(pending);
        releasePreparedLease();
        const std::uint64_t generation = ++m_prepareNextGeneration;
        m_preparedNext = {};
        m_preparedContext.reset();
        m_preparedOccurrenceId.clear();
        m_preparedSource = {};
        m_backendGaplessCleared = true;
        m_backend->setGaplessStopPending(stopGapless);
        if (generation != m_prepareNextGeneration) {
            return;
        }
        m_backend->prepareNext({});
        return;
    }

    // Preserve an existing prepared advance (including positive shuffle pull
    // roll outcome, prepared lease, and armed gapless handoff) when the
    // narrowed decision context has not changed.
    std::optional<AutoNext> reusedTarget;
    if (!stopGapless && m_preparedContext && *m_preparedContext == decisionContext()) {
        if (!m_preparedNext.injected.path.empty()) {
            if (isInjectedPullPlayable(m_preparedNext)) {
                return;
            }
            // The prepared pull candidate became unplayable or was duplicated in
            // the queue: preserve the positive pull roll outcome and pick a fresh
            // candidate via ShufflePull::ForcePull without re-rolling.
            const std::uint64_t beforeRepick = m_prepareNextGeneration;
            const AutoNext repicked = decideAutoNext(ShufflePull::ForcePull);
            if (m_prepareNextGeneration != beforeRepick) {
                return;
            }
            reusedTarget = repicked;
        } else if (m_preparedNext.index >= 0 && m_preparedNext.index < std::ssize(m_queue)
                   && !m_preparedOccurrenceId.empty()
                   && m_queue.at(m_preparedNext.index).queueOccurrenceId == m_preparedOccurrenceId) {
            const Track &candidate = m_queue.at(m_preparedNext.index);
            if (candidate.hasServiceSource()) {
                if (!m_preparedLeaseInvalidated
                    && (sourceUsable(m_preparedSource) || m_prepareResolveRequest != 0
                        || m_preparedRefreshRequest != 0)) {
                    if (m_backendGaplessCleared) {
                        m_backend->setGaplessStopPending(false);
                        m_backendGaplessCleared = false;
                    }
                    return;
                }
                if (!m_currentFirstAudioRendered) {
                    return;
                }
                reusedTarget = m_preparedNext;
            } else if (!isDsdTrack(m_currentTrack) && !isDsdTrack(candidate)) {
                const std::string nextPath = resolvePath(candidate);
                const std::string expectedUrl = localFileUrl(nextPath);
                if (m_preparedSource.url == expectedUrl) {
                    if (m_backendGaplessCleared && !expectedUrl.empty()) {
                        m_backend->setGaplessStopPending(false);
                        m_backend->setSourceIdentity(toStd(candidate.path), toStd(m_preparedSource.url));
                        m_backend->prepareNext(toStd(expectedUrl));
                        m_backendGaplessCleared = false;
                    }
                    return;
                }
                reusedTarget = m_preparedNext;
            } else {
                return;
            }
        }
    }

    const std::uint64_t beforeDecide = m_prepareNextGeneration;
    const AutoNext target = reusedTarget ? *reusedTarget : decideAutoNext();
    if (m_prepareNextGeneration != beforeDecide) {
        return;
    }
    const bool gapless = target.index >= 0 && target.index < std::ssize(m_queue)
        && target.injected.path.empty();
    const Track candidate = gapless ? m_queue.at(target.index) : Track{};
    // Preserve an existing valid prepared lease when an unrelated queue edit did not
    // change which occurrence is next.
    if (!stopGapless && gapless && candidate.hasServiceSource()
        && !isDsdTrack(m_currentTrack) && !isDsdTrack(candidate)
        && !m_preparedOccurrenceId.empty() && m_preparedOccurrenceId == candidate.queueOccurrenceId
        && !m_preparedLeaseInvalidated && sourceUsable(m_preparedSource) && !m_prepareResolveRequest) {
        m_preparedNext = target;
        m_preparedContext = decisionContext();
        return;
    }
    const auto pending = std::exchange(m_prepareResolveRequest, 0);
    if (m_mediaResolver && pending) m_mediaResolver->cancel(pending);
    releasePreparedLease();
    const std::uint64_t generation = ++m_prepareNextGeneration;
    m_preparedNext = target;
    m_preparedOccurrenceId.clear();
    m_preparedSource = {};
    // Only an in-queue follow-up can be gaplessly preloaded; injections (and
    // end-of-queue) preload nothing and are handled in onFinished. A radio pick
    // stays a proposal the owner may still decline at the boundary, which a
    // backend already playing it could not honour.
    // A song in another format opens the output anew when it could not keep its
    // quality otherwise.
    const auto differs = [](int before, int after) { return before > 0 && after > 0 && before != after; };
    const bool reopens = gapless && !m_currentTrack.hasServiceSource() && !candidate.hasServiceSource()
        && (differs(m_currentTrack.sampleRateHz, candidate.sampleRateHz)
            || differs(m_currentTrack.channels, candidate.channels)
            || differs(m_currentTrack.bitDepth, candidate.bitDepth))
        && !m_backend->followsFormatChanges();
    if (!gapless || reopens || isDsdTrack(m_currentTrack) || isDsdTrack(candidate)) {
        // Kept, so that asking again does not draw another song.
        if (reopens) m_preparedOccurrenceId = candidate.queueOccurrenceId;
        m_preparedContext = decisionContext();
        m_backendGaplessCleared = true;
        m_backend->setGaplessStopPending(stopGapless);
        if (generation != m_prepareNextGeneration) {
            return;
        }
        m_backend->prepareNext({});
        return;
    }
    m_preparedOccurrenceId = candidate.queueOccurrenceId;
    m_preparedSourceGeneration = generation;
    m_preparedContext = decisionContext();
    const std::string nextPath = candidate.hasServiceSource() ? std::string() : resolvePath(candidate);
    m_backend->setGaplessStopPending(stopGapless);
    if (generation != m_prepareNextGeneration) {
        return;
    }
    if (!stopGapless && candidate.hasServiceSource()) {
        m_backendGaplessCleared = true;
        m_backend->prepareNext({});
        if (!m_currentFirstAudioRendered) return;
        if (!m_mediaResolver) return;
        if (const auto key = serviceSourceKey(candidate); key && m_sourceBreaker.isOpen(*key, monotonicNowMs())) return;
        m_preparedResolveExtensionId.clear();
        m_preparedResolveConnectionId.clear();
        if (const auto route = m_mediaResolver->trackRoute(candidate)) {
            if (route->status != ServiceRouteResult::Status::Routed
                || !m_mediaResolver->playbackWaitReason(candidate, *route).empty()) {
                return;
            }
            m_preparedResolveExtensionId = route->extensionId;
            m_preparedResolveConnectionId = m_mediaResolver->routedConnection(*route);
        } else if (const auto ref = MediaRef::fromUri(candidate.path)) {
            m_preparedResolveExtensionId = ref->extensionId;
            m_preparedResolveConnectionId = candidate.extensionConnectionId;
        }
        const PlayerCoreGuard guard{this, m_alive.token()};
        MediaResolver *resolver = m_mediaResolver;
        const auto completed = std::make_shared<bool>(false);
        const auto request = m_mediaResolver->resolve(candidate, ResolvePurpose::PrepareNext, m_qualityPolicy,
            [guard, resolver, completed, generation, candidate](Async::Result<PlayableSource> result) {
                *completed = true;
                if (!guard || generation != guard->m_prepareNextGeneration
                    || candidate.queueOccurrenceId != guard->m_preparedOccurrenceId) {
                    if (result.ok() && result.value->lease.valid() && resolver)
                        resolver->releaseLease(result.value->lease);
                    return;
                }
                guard->m_prepareResolveRequest = 0;
                guard->m_preparedResolveExtensionId.clear();
                guard->m_preparedResolveConnectionId.clear();
                if (!result.ok() || !guard->sourceUsable(*result.value)
                    || !resolver->sourceIsCurrent(*result.value)
                    || !guard->sourceMatchesOccurrence(*result.value, candidate)
                    || result.value->requestedRendition != guard->m_qualityPolicy.requested) {
                    if (result.ok() && result.value->lease.valid() && resolver)
                        resolver->releaseLease(result.value->lease);
                    return;
                }
                guard->m_preparedSource = *result.value;
                guard->m_preparedLeaseInvalidated = false;
                guard->m_preparedRefreshFailed = false;
                guard->m_preparedRefreshCount = 0;
                const auto reservation = resolver->beginRead(guard->m_preparedSource, true);
                // The prepared lease can still be checked at advance when no reader is available.
                if (!reservation) return;
                auto info = makeServiceStreamInfo(candidate, guard->m_preparedSource, false);
                guard->m_preparedOpeningKey = std::string(info.openingKey);
                guard->m_preparedReadReservation = *reservation;
                guard->m_activeReadReservations.insert_or_assign(*reservation, std::string(info.extensionId));
                const PlayerCoreGuard owner = guard;
                auto *loop = owner->m_loop;
                info.readFinished = [owner, loop, token = *reservation] {
                    if (!owner || loop == nullptr) return;
                    muzaiten::native::postGuarded(*loop, owner.alive, [self = owner.ptr, token] {
                        self->endReadReservation(token);
                    });
                };
                guard->m_backend->prepareServiceOpening(toStd(guard->m_preparedSource.url), info, false);
                guard->maybeArmServiceHandoff();

            });
        if (!*completed) m_prepareResolveRequest = request;
        return;
    }
    m_preparedSource = localSource(localFileUrl(nextPath));
    m_backend->setSourceIdentity(toStd(candidate.path), toStd(m_preparedSource.url));
    const std::string preparedUrl = stopGapless || nextPath.empty()
        ? std::string()
        : localFileUrl(nextPath);
    m_backendGaplessCleared = preparedUrl.empty();
    m_backend->prepareNext(toStd(preparedUrl));
}

bool PlayerCore::playNextAhead() const
{
    return m_queueIndex >= 0 && m_playNextInsertIndex > m_queueIndex + 1
        && m_playNextInsertIndex <= std::ssize(m_queue);
}

bool PlayerCore::isLinearConsume(int index) const
{
    return index == m_queueIndex + 1 && (m_shuffleMode == ShuffleMode::Off || playNextAhead());
}

void PlayerCore::collapsePlayNextIfStale()
{
    if (m_queueIndex < 0) {
        m_playNextInsertIndex = -1;
    } else if (m_playNextInsertIndex <= m_queueIndex || m_playNextInsertIndex > std::ssize(m_queue)) {
        m_playNextInsertIndex = m_queueIndex + 1;
    }
}

void PlayerCore::scheduleStopAfterDeadlineWakeup()
{
    if (m_stopAfterMode != StopAfterMode::Deadline) {
        return;
    }
    const std::int64_t remaining = m_stopAfterDeadline.remainingTimeMs();
    if (remaining <= 0) {
        m_stopAfterTimer.start(0);
        return;
    }
    const std::int64_t wakeupMs = std::min<std::int64_t>(remaining, 1000);
    m_stopAfterTimer.start(static_cast<int>(wakeupMs));
}

void PlayerCore::handleStopAfterDeadlineWakeup()
{
    if (m_stopAfterMode != StopAfterMode::Deadline) {
        return;
    }
    const std::int64_t remaining = m_stopAfterDeadline.remainingTimeMs();
    if (remaining > 0) {
        stopAfterChanged();
        scheduleStopAfterDeadlineWakeup();
        return;
    }
    pause();
    disarmStopAfter(/*restoreGaplessPreparation=*/false);
    stopAfterTriggered();
}

bool PlayerCore::consumeNaturalCompletion()
{
    if (m_stopAfterMode != StopAfterMode::NaturalCompletions) {
        return false;
    }
    if (m_stopAfterRemainingCompletions > 1) {
        // An album or the queue is counted again once the next song is current.
        if (m_stopAfterScope != StopAfterScope::Count) return false;
        --m_stopAfterRemainingCompletions;
        stopAfterChanged();
        return false;
    }
    return true;
}

void PlayerCore::disarmStopAfter(bool restoreGaplessPreparation)
{
    const bool wasArmed = m_stopAfterMode != StopAfterMode::None;
    m_stopAfterTimer.stop();
    m_stopAfterDeadline = muzaiten::native::Deadline();
    m_stopAfterMode = StopAfterMode::None;
    m_stopAfterRemainingCompletions = 0;
    m_stopAfterScope = StopAfterScope::Count;
    m_stopAfterAlbum.clear();
    m_preservePreparedNextForStopAfter = false;
    m_backend->setGaplessStopPending(false);
    if (restoreGaplessPreparation) {
        prepareNext();
    }
    if (wasArmed) {
        stopAfterChanged();
    }
}

void PlayerCore::setRepeatMode(RepeatMode mode)
{
    if (m_repeatMode == mode) {
        return;
    }
    m_backend->stabilizeGaplessHandoff();
    m_repeatMode = mode;
    repeatModeChanged(m_repeatMode);
    // Re-derive the gapless preload: e.g. enabling repeat-all on the last track
    // must now preload the first track for a seamless wrap.
    prepareNext();
}

void PlayerCore::setShuffleMode(ShuffleMode mode)
{
    if (m_shuffleMode == mode) {
        return;
    }
    m_backend->stabilizeGaplessHandoff();
    m_shuffleMode = mode;
    if (m_pendingInjectedServiceStart && m_pendingInjectedServiceStart->radioPick
        && !m_radioActive && m_shuffleMode != ShuffleMode::Radio) {
        cancelPendingInjectedServiceStart();
    }
    if (m_shuffleMode != ShuffleMode::Off) {
        resetShuffleState();
    }
    shuffleModeChanged(m_shuffleMode);
    prepareNext();
}

void PlayerCore::setLibraryShufflePercent(int percent)
{
    percent = std::clamp(percent, 0, 100);
    if (m_libraryShufflePercent == percent) {
        return;
    }
    const auto affectsActive = [this] {
        return m_shuffleMode == ShuffleMode::Library
            && !(m_radioActive && m_preparedNext.radioDecided)
            && m_queueIndex >= 0 && m_backend->hasSource();
    };
    if (affectsActive()) {
        m_backend->stabilizeGaplessHandoff();
    }
    m_libraryShufflePercent = percent;
    libraryShufflePercentChanged(m_libraryShufflePercent);
    if (affectsActive()) {
        prepareNext();
    }
}

void PlayerCore::setRadioShufflePercent(int percent)
{
    percent = std::clamp(percent, 0, 100);
    if (m_radioShufflePercent == percent) {
        return;
    }
    const auto affectsActive = [this] {
        return m_shuffleMode == ShuffleMode::Radio
            && !(m_radioActive && m_preparedNext.radioDecided)
            && m_queueIndex >= 0 && m_backend->hasSource();
    };
    if (affectsActive()) {
        m_backend->stabilizeGaplessHandoff();
    }
    m_radioShufflePercent = percent;
    radioShufflePercentChanged(m_radioShufflePercent);
    if (affectsActive()) {
        prepareNext();
    }
}

void PlayerCore::setRadioActive(bool active)
{
    if (m_radioActive == active) {
        return;
    }
    disarmServiceHandoff("radio");
    m_radioActive = active;
    if (!active) {
        if (m_pendingDsdTakeover.active && m_pendingDsdTakeover.radioPick) {
            m_pendingDsdTakeover.active = false;
        }
        if (m_pendingInjectedServiceStart && m_pendingInjectedServiceStart->radioPick) {
            cancelPendingInjectedServiceStart();
        }
    }
    // Deactivating clears only the flag: the queue, shuffle/repeat state and the
    // installed radio provider are left as-is for the owner to tear down.
    radioActiveChanged(m_radioActive);
}

std::string PlayerCore::effectiveNextOccurrenceId() const
{
    if (m_queueIndex < 0 || m_queueIndex >= std::ssize(m_queue)) {
        return {};
    }
    if (playNextAhead()) {
        return m_queue.at(m_queueIndex + 1).queueOccurrenceId;
    }
    if (m_shuffleMode != ShuffleMode::Off && !m_shuffleForward.empty()) {
        const int idx = std::clamp(m_shuffleForward.back(), 0, static_cast<int>(m_queue.size()) - 1);
        return m_queue.at(idx).queueOccurrenceId;
    }
    if ((m_radioActive && m_radioTracks) || m_shuffleMode == ShuffleMode::Off) {
        if (m_queueIndex + 1 < std::ssize(m_queue)) {
            return m_queue.at(m_queueIndex + 1).queueOccurrenceId;
        }
        if (!(m_radioActive && m_radioTracks) && m_repeatMode == RepeatMode::All && !m_queue.empty()) {
            return m_queue.at(0).queueOccurrenceId;
        }
        return {};
    }
    if (!m_preparedOccurrenceId.empty()) {
        if (m_preparedNext.index >= 0 && m_preparedNext.index < std::ssize(m_queue)
            && m_preparedNext.index != m_queueIndex
            && m_queue.at(m_preparedNext.index).queueOccurrenceId == m_preparedOccurrenceId) {
            return m_preparedOccurrenceId;
        }
        const int idx = indexOfOccurrence(m_preparedOccurrenceId);
        if (idx >= 0 && idx != m_queueIndex) {
            return m_preparedOccurrenceId;
        }
    }
    return {};
}

PlayerCore::DecisionContext PlayerCore::decisionContext() const
{
    const bool radioHandled = m_radioActive && m_preparedNext.radioDecided;
    const bool effectiveRadioActive = m_radioActive
        && (m_shuffleMode != ShuffleMode::Off || m_queueIndex < 0 || m_queueIndex + 1 >= std::ssize(m_queue));
    const int effectiveLibraryPercent = (!radioHandled && m_shuffleMode == ShuffleMode::Library)
        ? m_libraryShufflePercent : 0;
    const int effectiveRadioPercent = (!radioHandled && m_shuffleMode == ShuffleMode::Radio)
        ? m_radioShufflePercent : 0;
    return {
        currentOccurrenceId(),
        effectiveNextOccurrenceId(),
        playNextBoundaryOccurrenceId(),
        m_shufflePoolVersion,
        m_shuffleMode,
        effectiveLibraryPercent,
        effectiveRadioPercent,
        effectiveRadioActive,
        !m_shuffleForward.empty(),
        m_repeatMode,
    };
}

bool PlayerCore::isInjectedPullPlayable(const AutoNext &prepared) const
{
    if (prepared.injected.path.empty()) {
        return false;
    }
    if (prepared.injected.hasServiceSource()) {
        if (const auto key = serviceSourceKey(prepared.injected);
            key && m_sourceBreaker.isOpen(*key, monotonicNowMs())) {
            return false;
        }
    }
    const bool resolvable = prepared.injected.hasServiceSource()
        ? (m_mediaResolver != nullptr && (m_mediaResolver->trackRoute(prepared.injected).has_value()
                                          || MediaRef::fromUri(prepared.injected.path).has_value()))
        : !resolvePath(prepared.injected).empty();
    return resolvable && std::ranges::none_of(m_queue, [&prepared](const Track &track) {
        return track.path == prepared.injected.path;
    });
}

PlayerCore::AutoNext PlayerCore::decideAutoNext(ShufflePull pull)
{
    if (m_queue.empty() || m_queueIndex < 0) {
        return {};
    }
    // Songs the listener asked to play next come first in every shuffle mode.
    if (playNextAhead()) {
        return {m_queueIndex + 1, {}, /*radioPick=*/false, /*radioDecided=*/m_radioActive && m_radioTracks};
    }
    // A remembered forward trail (built by Previous) wins over any re-roll or
    // library injection: Next/auto-advance must retrace the exact order the user
    // already heard until the trail is spent, then resume fresh randomness.
    if (m_shuffleMode != ShuffleMode::Off && !m_shuffleForward.empty()) {
        return {std::clamp(m_shuffleForward.back(), 0, static_cast<int>(m_queue.size()) - 1), {}};
    }
    // Radio session: a scored auto-queue. Queued rows still win — a mid-queue
    // advance plays the plain next row (play-next / user appends keep priority) —
    // but past the queue's end we extend with a fresh recommendation pick. This
    // deliberately precedes the library-shuffle percent roll below: a radio
    // session must not be diluted by random library pulls. If the provider yields
    // nothing, fall through to the normal shuffle/end-of-queue/repeat handling.
    if (m_radioActive && m_radioTracks) {
        if (m_queueIndex + 1 < std::ssize(m_queue)) {
            return {m_queueIndex + 1, {}, /*radioPick=*/false, /*radioDecided=*/true};
        }
        std::unordered_set<std::string> exclude = m_transientExcludePaths;
        exclude.reserve(m_queue.size() + m_transientExcludePaths.size());
        for (const Track &track : m_queue) {
            exclude.insert(track.path);
        }
        const std::vector<Track> picks = m_radioTracks(1, exclude);
        if (!picks.empty() && !picks.front().path.empty()) {
            return {-1, picks.front(), /*radioPick=*/true, /*radioDecided=*/true};
        }
    }
    // On the way to a stop after the album or the queue, shuffle draws from the
    // queue only, so that every draw brings the stop closer.
    if (m_stopAfterScope != StopAfterScope::Count) pull = ShufflePull::Skip;
    // Library-wide shuffle: with the configured probability (or ForcePull when
    // re-picking a candidate after a positive roll), pull a fresh track from
    // the whole library instead of advancing within the queue.
    if (pull != ShufflePull::Skip && m_shuffleMode == ShuffleMode::Library && m_randomTracks
        && m_libraryShufflePercent > 0) {
        if (pull == ShufflePull::ForcePull
            || std::uniform_int_distribution<int>(0, 99)(m_random) < m_libraryShufflePercent) {
            std::unordered_set<std::string> exclude = m_transientExcludePaths;
            exclude.reserve(m_queue.size() + m_transientExcludePaths.size());
            for (const Track &track : m_queue) {
                exclude.insert(track.path);
            }
            const std::vector<Track> picks = m_randomTracks(1, exclude);
            if (!picks.empty() && !picks.front().path.empty()) {
                return {-1, picks.front()};
            }
        }
    }
    // Ambient Radio shuffle: same queue-vs-library semantics as Library shuffle,
    // but taste-aware pulls use the radio provider. Explicit Start Radio is
    // handled above by m_radioActive and always takes precedence.
    if (pull != ShufflePull::Skip && m_shuffleMode == ShuffleMode::Radio && m_radioTracks
        && m_radioShufflePercent > 0) {
        if (pull == ShufflePull::ForcePull
            || std::uniform_int_distribution<int>(0, 99)(m_random) < m_radioShufflePercent) {
            std::unordered_set<std::string> exclude = m_transientExcludePaths;
            exclude.reserve(m_queue.size() + m_transientExcludePaths.size());
            for (const Track &track : m_queue) {
                exclude.insert(track.path);
            }
            const std::vector<Track> picks = m_radioTracks(1, exclude);
            if (!picks.empty() && !picks.front().path.empty()) {
                return {-1, picks.front(), /*radioPick=*/true};
            }
        }
    }
    if (m_shuffleMode != ShuffleMode::Off) {
        return {pickShuffleIndex(), {}};
    }
    if (m_queueIndex + 1 < std::ssize(m_queue)) {
        return {m_queueIndex + 1, {}};
    }
    if (m_repeatMode == RepeatMode::All) {
        return {0, {}};
    }
    return {};
}

PlayerCore::AutoNext PlayerCore::boundaryAutoNext()
{
    // The prepared advance already rolled this step's pull chance and asked
    // the provider. Deciding again would roll and ask a second time, raising
    // the pull rate and discarding the prepared pull.
    const bool preparedApplies = m_preparedContext && *m_preparedContext == decisionContext();
    m_preparedContext.reset();
    if (!preparedApplies) {
        return validatedRadioAutoNext(decideAutoNext());
    }
    const AutoNext prepared = m_preparedNext;
    if (prepared.injected.path.empty()) {
        return validatedRadioAutoNext(decideAutoNext(ShufflePull::Skip));
    }
    return validatedRadioAutoNext(isInjectedPullPlayable(prepared)
                                      ? prepared
                                      : decideAutoNext(ShufflePull::ForcePull));
}

PlayerCore::AutoNext PlayerCore::validatedRadioAutoNext(AutoNext next)
{
    if (!next.radioPick || !m_canCommitRadioPick || m_canCommitRadioPick(next.injected)) {
        return next;
    }
    next = decideAutoNext();
    if (next.radioPick && !m_canCommitRadioPick(next.injected)) {
        return {};
    }
    return next;
}

int PlayerCore::pickShuffleIndex()
{
    const int size = static_cast<int>(m_queue.size());
    if (size <= 1) {
        // A single-track queue can only loop (repeat-all) or stop.
        return m_repeatMode == RepeatMode::All ? m_queueIndex : -1;
    }

    std::vector<int> candidates;
    candidates.reserve(size);
    for (int index = 0; index < size; ++index) {
        if (index != m_queueIndex && !m_shuffleVisited.contains(index)) {
            candidates.push_back(index);
        }
    }
    if (candidates.empty()) {
        // Every other track has played this cycle. Repeat-all reshuffles from a
        // clean slate; otherwise the shuffle is exhausted.
        if (m_repeatMode != RepeatMode::All) {
            return -1;
        }
        // A stop after the album or the queue still counts the songs of this round.
        if (m_stopAfterScope == StopAfterScope::Count) {
            m_shuffleVisited.clear();
            m_shuffleVisited.insert(m_queueIndex);
        }
        for (int index = 0; index < size; ++index) {
            if (index != m_queueIndex) {
                candidates.push_back(index);
            }
        }
    }
    const int pick = std::uniform_int_distribution<int>(0, static_cast<int>(candidates.size()) - 1)(m_random);
    return candidates.at(pick);
}

void PlayerCore::commitInjectedLocalTrack(const Track &track, const std::string &playbackPath,
                                          bool notifyScrobbler, bool startPaused, bool userInitiated,
                                          bool recordHistory, const PlaybackStartPlan &plan, std::uint64_t timingAttempt)
{
    m_transientExcludePaths.clear();
    const Track occurrence = queueOccurrence(track, m_queue);
    aboutToInjectLibraryTrack(occurrence);
    m_queue.push_back(occurrence);
    m_runtimeInjectedOccurrences.insert(occurrence.queueOccurrenceId);
    if (m_radioActive || m_shuffleMode == ShuffleMode::Radio)
        recommendationsAdded({occurrence.queueOccurrenceId});
    if (recordHistory) {
        pushHistory(m_queueIndex);
        m_shuffleForward.clear();
    }
    m_queueRevision->advance();
    queueChanged();

    m_pendingStagedStartPath.clear();
    ++m_playbackCommandGeneration;
    cancelMediaResolution();
    m_startUserInitiated = userInitiated;
    if (userInitiated) m_resolutionFailures = 0;
    if (userInitiated) m_failureStreakAnchorOccurrenceId.clear();
    m_pendingDsdTakeover.active = false;
    m_queueIndex = static_cast<int>(m_queue.size()) - 1;
    collapsePlayNextIfStale();
    const std::uint64_t commandGen = m_playbackCommandGeneration;
    currentIndexChanged(m_queueIndex, userInitiated);
    playNextRangeChanged();
    if (m_playbackCommandGeneration != commandGen
        || m_queueIndex < 0 || m_queueIndex >= std::ssize(m_queue)
        || m_queue.at(m_queueIndex).queueOccurrenceId != occurrence.queueOccurrenceId) {
        return;
    }
    ++m_playbackCommandGeneration;
    releaseActiveLease();
    releasePreparedLease();
    mintPlayInstance(occurrence.queueOccurrenceId, muzaiten::PlayInstanceState::Pending, 0);
    startTrack(m_queue.at(m_queueIndex), playbackPath, notifyScrobbler, startPaused, plan, timingAttempt);
}

bool PlayerCore::isPendingInjectedServiceCurrent(std::uint64_t generation, const std::string &occurrenceId) const
{
    if (!m_pendingInjectedServiceStart) {
        return false;
    }
    const PendingInjectedServiceStart &pending = *m_pendingInjectedServiceStart;
    if (generation != m_startGeneration
        || pending.startGeneration != generation
        || pending.occurrence.queueOccurrenceId != occurrenceId
        || pending.queueRevision != queueRevision()) {
        return false;
    }
    if (pending.radioPick && pending.providerRevision != m_providerRevision) {
        return false;
    }
    return true;
}

void PlayerCore::clearMatchingPendingInjectedServiceStart(std::uint64_t generation, const std::string &occurrenceId)
{
    if (m_pendingInjectedServiceStart
        && m_pendingInjectedServiceStart->startGeneration == generation
        && m_pendingInjectedServiceStart->occurrence.queueOccurrenceId == occurrenceId) {
        m_pendingInjectedServiceStart.reset();
    }
}

void PlayerCore::cancelPendingInjectedServiceStart()
{
    if (!m_pendingInjectedServiceStart) {
        return;
    }
    m_pendingInjectedServiceStart.reset();
    m_waitingInjectedStart = false;
    ++m_startGeneration;
    const auto start = std::exchange(m_resolveRequest, 0);
    if (m_mediaResolver && start) {
        m_mediaResolver->cancel(start);
    }
    if (m_sessionTracker->isAdmitting()) {
        m_sessionTracker->discardDurableStart();
    }
}

PlayerCore::InjectedAdmission PlayerCore::startInjectedExtensionTrack(
    const Track &track, bool radioPick, bool userInitiated, bool recordHistory, bool endSessionAsSkipped, std::uint64_t timingAttempt)
{
    const Track occurrence = queueOccurrence(track, m_queue);
    if (endSessionAsSkipped) {
        m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
    } else {
        m_sessionTracker->end(PlaybackSessionEvent::EndReason::Replaced);
    }
    m_pendingStagedStartPath.clear();
    ++m_playbackCommandGeneration;
    cancelMediaResolution();
    releaseActiveLease();
    releasePreparedLease();
    m_startUserInitiated = userInitiated;
    if (userInitiated) m_resolutionFailures = 0;
    if (userInitiated) m_failureStreakAnchorOccurrenceId.clear();
    m_pendingDsdTakeover.active = false;
    m_backend->prepareNext({});
    m_backend->stop();

    PendingInjectedServiceStart pending;
    pending.timingAttempt = timingAttempt;
    pending.occurrence = occurrence;
    pending.radioPick = radioPick;
    pending.userInitiated = userInitiated;
    pending.recordHistory = recordHistory;
    pending.providerRevision = m_providerRevision;
    pending.startGeneration = m_startGeneration;
    pending.queueRevision = queueRevision();
    pending.excludePaths = m_transientExcludePaths;
    pending.excludePaths.insert(occurrence.path);
    m_pendingInjectedServiceStart = pending;
    mintPlayInstance(occurrence.queueOccurrenceId, muzaiten::PlayInstanceState::Pending, 0);

    auto syncOutcome = std::make_shared<InjectedAdmission>(InjectedAdmission::Deferred);
    resolvePendingInjectedServiceStart(std::move(pending), syncOutcome);
    return *syncOutcome;
}

void PlayerCore::resolvePendingInjectedServiceStart(
    PendingInjectedServiceStart pending, const std::shared_ptr<InjectedAdmission> &syncOutcome)
{
    if (!m_mediaResolver) {
        m_pendingInjectedServiceStart.reset();
        if (syncOutcome) *syncOutcome = InjectedAdmission::Declined;
        return;
    }
    std::string routedExtensionId;
    std::string routedConnectionId = pending.occurrence.extensionConnectionId;
    std::string routedMediaPath = pending.occurrence.path;
    if (const auto route = m_mediaResolver->trackRoute(pending.occurrence)) {
        if (!m_mediaResolver->playbackWaitReason(pending.occurrence, *route).empty()) {
            m_waitingInjectedStart = true;
            return;
        }
        if (route->status != ServiceRouteResult::Status::Routed) {
            m_pendingInjectedServiceStart.reset();
            trackStartBlocked(route->message);
            if (syncOutcome) *syncOutcome = InjectedAdmission::Declined;
            return;
        }
        routedExtensionId = route->extensionId;
        routedConnectionId = m_mediaResolver->routedConnection(*route);
        if (!route->uri.empty()) routedMediaPath = route->uri;
    } else if (const auto ref = MediaRef::fromUri(pending.occurrence.path)) {
        routedExtensionId = ref->extensionId;
    }
    const PlaybackSourceKey resolvedSourceKey{routedExtensionId, routedConnectionId};
    const bool sourceOpenBeforeResolve = resolvedSourceKey.valid()
        && m_sourceBreaker.isOpen(resolvedSourceKey, monotonicNowMs());
    if (sourceOpenBeforeResolve && !pending.userInitiated) {
        m_pendingInjectedServiceStart.reset();
        m_transientExcludePaths.insert(pending.excludePaths.begin(), pending.excludePaths.end());
        m_transientExcludePaths.insert(pending.occurrence.path);
        m_pendingTrippedSourceKey = resolvedSourceKey;
        m_pendingTrippedTrack = pending.occurrence;
        if (m_skipInProgress) {
            if (syncOutcome) *syncOutcome = InjectedAdmission::Skipped;
            return;
        }
        if (pending.startPaused) {
            m_pendingTrippedSourceKey.reset();
            if (syncOutcome) *syncOutcome = InjectedAdmission::Declined;
            stop();
            return;
        }
        if (syncOutcome) *syncOutcome = InjectedAdmission::Skipped;
        skipCurrentTrack(pending.occurrence.path);
        return;
    }
    const bool halfOpenProbe = sourceOpenBeforeResolve && pending.userInitiated;
    if (m_pendingInjectedServiceStart
        && m_pendingInjectedServiceStart->startGeneration == pending.startGeneration
        && m_pendingInjectedServiceStart->occurrence.queueOccurrenceId == pending.occurrence.queueOccurrenceId) {
        m_pendingInjectedServiceStart->routedExtensionId = routedExtensionId;
        m_pendingInjectedServiceStart->routedConnectionId = routedConnectionId;
    }
    const PlayerCoreGuard guard{this, m_alive.token()};
    MediaResolver *resolver = m_mediaResolver;
    const std::uint64_t generation = pending.startGeneration;
    const Track occurrence = pending.occurrence;
    const auto completed = std::make_shared<bool>(false);
    const auto inResolveCall = std::make_shared<bool>(true);
    const auto request = m_mediaResolver->resolve(occurrence, ResolvePurpose::Play, m_qualityPolicy,
        [guard, resolver, completed, inResolveCall, syncOutcome, generation, occurrence, timingAttempt = pending.timingAttempt,
         routedConnectionId, routedMediaPath, resolvedSourceKey, halfOpenProbe](Async::Result<PlayableSource> result) {
            *completed = true;
            const std::shared_ptr<InjectedAdmission> liveOutcome = *inResolveCall ? syncOutcome : nullptr;
            if (!guard || guard->m_mediaResolver != resolver
                || !guard->isPendingInjectedServiceCurrent(generation, occurrence.queueOccurrenceId)) {
                if (guard) {
                    guard->clearMatchingPendingInjectedServiceStart(generation, occurrence.queueOccurrenceId);
                }
                if (result.ok() && result.value->lease.valid() && guard && guard->m_mediaResolver == resolver) {
                    resolver->releaseLease(result.value->lease);
                }
                return;
            }
            guard->m_resolveRequest = 0;
            if (!result.ok() || !guard->sourceUsable(*result.value) || !resolver->sourceIsCurrent(*result.value)
                || !guard->sourceMatchesOccurrence(*result.value, occurrence)) {
                PlaybackTiming::mark(timingAttempt, "handle-accepted", false);
                if (result.ok() && result.value->lease.valid()) {
                    resolver->releaseLease(result.value->lease);
                }
                if (const auto liveRoute = resolver->trackRoute(occurrence)) {
                    if (!resolver->playbackWaitReason(occurrence, *liveRoute).empty()) {
                        guard->m_waitingInjectedStart = true;
                        if (liveOutcome) *liveOutcome = InjectedAdmission::Deferred;
                        return;
                    }
                    if (liveRoute->status != ServiceRouteResult::Status::Routed) {
                        guard->m_pendingInjectedServiceStart.reset();
                        guard->stop();
                        guard->trackStartBlocked(liveRoute->message);
                        if (liveOutcome) *liveOutcome = InjectedAdmission::Declined;
                        return;
                    }
                }
                if (!result.ok() && result.error.code == std::string("connections_loading")) {
                    guard->m_waitingInjectedStart = true;
                    if (liveOutcome) *liveOutcome = InjectedAdmission::Deferred;
                    return;
                }
                const PendingInjectedServiceStart failed = *std::exchange(guard->m_pendingInjectedServiceStart, std::nullopt);
                const std::string code = !result.ok() && !result.error.code.empty()
                    ? result.error.code : std::string("resolve_failed");
                const std::string reason = !result.ok() ? result.error.reason : std::string{};
                const std::string message = !result.ok() && !result.error.message.empty()
                    ? result.error.message
                    : std::string("Extension media is unavailable or its stream handle has expired");
                if (!result.ok() && result.error.code == std::string("storage_unavailable")) {
                    if (resolvedSourceKey.valid()) {
                        guard->m_sourceBreaker.recordFailure(
                            resolvedSourceKey, code, reason, message, result.error.retryAfterMs,
                            guard->monotonicNowMs(), halfOpenProbe);
                    }
                    guard->trackStartSkipped(occurrence, result.error.message.empty()
                        ? std::string("Extension report storage is unavailable") : result.error.message, {});
                    if (liveOutcome) *liveOutcome = InjectedAdmission::Declined;
                    guard->stop();
                    return;
                }
                if (!result.ok() && (result.error.code == std::string("needs_sign_in")
                                     || result.error.code == std::string("auth_expired")
                                     || result.error.code == std::string("choose_account")
                                     || result.error.code == std::string("extension_disabled"))) {
                    if (resolvedSourceKey.valid()) {
                        guard->m_sourceBreaker.recordFailure(
                            resolvedSourceKey, code, reason, message, result.error.retryAfterMs,
                            guard->monotonicNowMs(), halfOpenProbe);
                    }
                    guard->stop();
                    guard->m_playbackError = {occurrence.queueOccurrenceId, code, message};
                    guard->playbackStallChanged();
                    guard->trackStartBlocked(message);
                    if (liveOutcome) *liveOutcome = InjectedAdmission::Declined;
                    return;
                }
                if (result.status != Async::Status::Canceled && result.status != Async::Status::Superseded) {
                    guard->m_sessionTracker->recordResolveFailed(occurrence, code, guard->m_qualityPolicy.requested,
                        routedConnectionId, 0, guard->m_startUserInitiated, ++guard->m_playbackSessionGeneration,
                        routedMediaPath);
                    if (resolvedSourceKey.valid()) {
                        const auto outcome = guard->m_sourceBreaker.recordFailure(
                            resolvedSourceKey, code, reason, message, result.error.retryAfterMs,
                            guard->monotonicNowMs(), halfOpenProbe);
                        if (halfOpenProbe) {
                            guard->stopForTrippedSource(
                                resolvedSourceKey, occurrence, code, reason, message, /*preserveExactTrack=*/true);
                            if (liveOutcome) *liveOutcome = InjectedAdmission::Declined;
                            return;
                        }
                        if (outcome.trippedNow || outcome.open) {
                            guard->m_pendingTrippedSourceKey = resolvedSourceKey;
                            guard->m_pendingTrippedTrack = occurrence;
                        }
                    }
                }
                guard->trackStartSkipped(occurrence, message, result.error.code);
                guard->m_transientExcludePaths.insert(failed.excludePaths.begin(), failed.excludePaths.end());
                guard->m_transientExcludePaths.insert(occurrence.path);
                if (++guard->m_resolutionFailures >= 64 || guard->m_transientExcludePaths.size() >= 64) {
                    if (liveOutcome) *liveOutcome = InjectedAdmission::Declined;
                    guard->stop();
                    return;
                }
                if (liveOutcome && guard->m_skipInProgress) {
                    *liveOutcome = InjectedAdmission::Skipped;
                    return;
                }
                if (failed.startPaused) {
                    if (liveOutcome) *liveOutcome = InjectedAdmission::Declined;
                    guard->stop();
                    return;
                }
                if (liveOutcome) *liveOutcome = InjectedAdmission::Skipped;
                guard->skipCurrentTrack(occurrence.path);
                return;
            }
            result.value->timingAttempt = timingAttempt;
            PendingInjectedServiceStart current = *guard->m_pendingInjectedServiceStart;
            if (current.radioPick && guard->m_canCommitRadioPick && !guard->m_canCommitRadioPick(occurrence)) {
                if (result.value->lease.valid()) {
                    resolver->releaseLease(result.value->lease);
                }
                guard->m_pendingInjectedServiceStart.reset();
                guard->m_transientExcludePaths.insert(current.excludePaths.begin(), current.excludePaths.end());
                if (liveOutcome && guard->m_skipInProgress) {
                    *liveOutcome = InjectedAdmission::Skipped;
                    return;
                }
                if (current.startPaused) {
                    if (liveOutcome) *liveOutcome = InjectedAdmission::Declined;
                    guard->stop();
                    return;
                }
                if (liveOutcome) *liveOutcome = InjectedAdmission::Skipped;
                guard->skipCurrentTrack(occurrence.path);
                return;
            }
            guard->admitPendingInjectedServiceStart(std::move(current), std::move(*result.value), liveOutcome);
        }, pending.timingAttempt);
    *inResolveCall = false;
    if (!*completed) {
        m_resolveRequest = request;
    }
}

void PlayerCore::admitPendingInjectedServiceStart(
    PendingInjectedServiceStart pending, PlayableSource source,
    const std::shared_ptr<InjectedAdmission> &syncOutcome)
{
    recordAcceptedHandle(source);
    if (!m_mediaResolver->requiresPlaybackAdmission(pending.occurrence)) {
        const InjectedAdmission result = commitInjectedServiceTrack(pending, source, nullptr);
        if (syncOutcome) *syncOutcome = result;
        return;
    }
    if (pending.startPaused) {
        // Admitting a song records its start. A paused one starts with Play,
        // which asks for a fresh stream then.
        if (source.lease.valid()) m_mediaResolver->releaseLease(source.lease);
        if (m_pendingInjectedServiceStart) m_pendingInjectedServiceStart->startsOnPlay = true;
        if (syncOutcome) *syncOutcome = InjectedAdmission::Deferred;
        return;
    }
    m_sessionTracker->stage(pending.occurrence, source, m_startUserInitiated, ++m_playbackSessionGeneration);
    const auto event = m_sessionTracker->prepareDurableStart();
    const PlayerCoreGuard guard{this, m_alive.token()};
    auto *resolver = m_mediaResolver;
    const std::uint64_t generation = pending.startGeneration;
    const Track occurrence = pending.occurrence;
    const auto inAdmitCall = std::make_shared<bool>(true);
    PlaybackTiming::mark(source.timingAttempt, "durable-start-submitted");
    resolver->admitPlayback(event, [guard, resolver, inAdmitCall, syncOutcome, event, generation, occurrence,
                                    source = std::move(source)](bool ok, std::string problem) {
        PlaybackTiming::mark(source.timingAttempt, "durable-start-committed", ok);
        const std::shared_ptr<InjectedAdmission> liveOutcome = *inAdmitCall ? syncOutcome : nullptr;
        if (!guard) {
            return;
        }
        const bool sameResolver = guard->m_mediaResolver == resolver;
        const bool current = sameResolver
            && guard->isPendingInjectedServiceCurrent(generation, occurrence.queueOccurrenceId);
        if (!current) {
            if (sameResolver && source.lease.valid()) {
                resolver->releaseLease(source.lease);
            }
            guard->clearMatchingPendingInjectedServiceStart(generation, occurrence.queueOccurrenceId);
            if (ok) {
                guard->m_sessionTracker->settleAdmittedStart(event, PlaybackSessionEvent::EndReason::Replaced);
            } else {
                guard->m_sessionTracker->discardDurableStart(event.sessionId);
            }
            return;
        }
        const PendingInjectedServiceStart pendingStart = *guard->m_pendingInjectedServiceStart;
        if (!ok || !problem.empty() || !guard->sourceUsable(source)
            || !guard->sourceMatchesOccurrence(source, occurrence)
            || !resolver->sourceIsCurrent(source)) {
            if (source.lease.valid()) {
                resolver->releaseLease(source.lease);
            }
            guard->clearMatchingPendingInjectedServiceStart(generation, occurrence.queueOccurrenceId);
            if (!ok) {
                guard->m_sessionTracker->discardDurableStart(event.sessionId);
            } else {
                guard->m_sessionTracker->settleAdmittedStart(event, PlaybackSessionEvent::EndReason::Error,
                                                             std::string("lease_unavailable"));
            }
            guard->trackStartSkipped(occurrence, !problem.empty() ? problem
                : !ok ? std::string("Extension report storage is unavailable")
                      : std::string("Extension stream source is unavailable"), {});
            if (liveOutcome) *liveOutcome = InjectedAdmission::Declined;
            guard->stop();
            return;
        }
        const InjectedAdmission result = guard->commitInjectedServiceTrack(pendingStart, source, &event);
        if (liveOutcome) *liveOutcome = result;
    });
    *inAdmitCall = false;
}

PlayerCore::InjectedAdmission PlayerCore::commitInjectedServiceTrack(
    const PendingInjectedServiceStart &pending, const PlayableSource &source,
    const PlaybackSessionEvent *durableStart)
{
    m_pendingInjectedServiceStart.reset();
    MediaResolver *const resolver = m_mediaResolver;
    const std::uint64_t expectedStartGeneration = pending.startGeneration;
    if (pending.radioPick) {
        if (pending.providerRevision != m_providerRevision) {
            if (source.lease.valid() && resolver != nullptr && m_mediaResolver == resolver) {
                resolver->releaseLease(source.lease);
            }
            if (durableStart) {
                m_sessionTracker->settleAdmittedStart(*durableStart, PlaybackSessionEvent::EndReason::Replaced);
            }
            return InjectedAdmission::Declined;
        }
        if (m_commitRadioPick && !m_commitRadioPick(pending.occurrence)) {
            if (source.lease.valid() && resolver != nullptr && m_mediaResolver == resolver) {
                resolver->releaseLease(source.lease);
            }
            if (durableStart) {
                m_sessionTracker->settleAdmittedStart(*durableStart, PlaybackSessionEvent::EndReason::Skipped);
            }
            m_transientExcludePaths.insert(pending.excludePaths.begin(), pending.excludePaths.end());
            if (pending.startPaused && !m_skipInProgress) {
                stop();
                return InjectedAdmission::Declined;
            }
            if (!m_skipInProgress) {
                skipCurrentTrack(pending.occurrence.path);
            } else {
                m_skipPending = true;
            }
            return InjectedAdmission::Skipped;
        }
    }

    m_transientExcludePaths.clear();
    aboutToInjectLibraryTrack(pending.occurrence);
    m_queue.push_back(pending.occurrence);
    m_runtimeInjectedOccurrences.insert(pending.occurrence.queueOccurrenceId);
    if (m_radioActive || m_shuffleMode == ShuffleMode::Radio)
        recommendationsAdded({pending.occurrence.queueOccurrenceId});
    if (pending.recordHistory) {
        pushHistory(m_queueIndex);
        m_shuffleForward.clear();
    }
    m_queueRevision->advance();
    queueChanged();

    m_pendingStagedStartPath.clear();
    ++m_playbackCommandGeneration;
    m_startUserInitiated = pending.userInitiated;
    if (pending.userInitiated) m_resolutionFailures = 0;
    m_pendingDsdTakeover.active = false;
    m_queueIndex = static_cast<int>(m_queue.size()) - 1;
    collapsePlayNextIfStale();
    const std::uint64_t commandGen = m_playbackCommandGeneration;
    currentIndexChanged(m_queueIndex, pending.userInitiated);
    playNextRangeChanged();
    const bool resolverValid = resolver != nullptr
        && m_mediaResolver == resolver
        && sourceUsable(source)
        && sourceMatchesOccurrence(source, pending.occurrence)
        && resolver->sourceIsCurrent(source);
    if (m_playbackCommandGeneration != commandGen
        || m_startGeneration != expectedStartGeneration
        || !resolverValid
        || m_queueIndex < 0 || m_queueIndex >= std::ssize(m_queue)
        || m_queue.at(m_queueIndex).queueOccurrenceId != pending.occurrence.queueOccurrenceId) {
        if (source.lease.valid() && resolver != nullptr && m_mediaResolver == resolver) {
            resolver->releaseLease(source.lease);
        }
        if (durableStart) {
            m_sessionTracker->settleAdmittedStart(*durableStart, PlaybackSessionEvent::EndReason::Replaced);
        }
        return InjectedAdmission::Declined;
    }
    ++m_playbackCommandGeneration;
    startResolvedTrack(m_queue.at(m_queueIndex), source, /*notifyScrobbler=*/true,
                       pending.startPaused, {}, /*stagedStart=*/false, durableStart);
    return InjectedAdmission::Started;
}

PlayerCore::InjectedAdmission PlayerCore::applyInjectedAutoNext(
    AutoNext next, bool userInitiated, bool recordHistory, bool endSessionAsSkipped,
    bool enterSkipCascade, std::uint64_t timingAttempt)
{
    if (!timingAttempt) timingAttempt = PlaybackTiming::request();
    const auto failSkipped = [&](const Track &track) {
        if (endSessionAsSkipped) {
            m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
        }
        m_transientExcludePaths.insert(track.path);
        if (enterSkipCascade) {
            skipCurrentTrack(track.path);
        }
        return InjectedAdmission::Skipped;
    };

    for (int commitAttempt = 0; commitAttempt < 2; ++commitAttempt) {
        const Track track = next.injected;
        if (track.path.empty()) {
            return InjectedAdmission::Declined;
        }

        if (track.hasServiceSource()) {
            if (!m_mediaResolver || (!m_mediaResolver->trackRoute(track).has_value() && !MediaRef::fromUri(track.path))) {
                trackUnresolvable(track);
                return failSkipped(track);
            }
            if (next.radioPick && m_canCommitRadioPick && !m_canCommitRadioPick(track)) {
                if (commitAttempt > 0) {
                    return InjectedAdmission::Declined;
                }
                AutoNext replacement = decideAutoNext();
                if (replacement.injected.path.empty()) {
                    if (replacement.index >= 0 && replacement.index < std::ssize(m_queue)) {
                        if (endSessionAsSkipped) {
                            m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
                        }
                        if (enterSkipCascade) {
                            applyAutoNext(replacement, userInitiated, ResolvePurpose::Play,
                                          /*endSessionAsSkipped=*/false);
                        } else {
                            playAt(replacement.index, true, false, false, /*userInitiated=*/false);
                        }
                        return InjectedAdmission::Started;
                    }
                    return InjectedAdmission::Declined;
                }
                next = std::move(replacement);
                continue;
            }
            return startInjectedExtensionTrack(track, next.radioPick, userInitiated, recordHistory,
                                               endSessionAsSkipped, timingAttempt);
        }

        const std::string playbackPath = resolvePath(track);
        if (playbackPath.empty()) {
            trackUnresolvable(track);
            return failSkipped(track);
        }

        if (isDsdTrack(track) && m_skipDsdTakeoverBlock) {
            trackStartSkipped(track, std::string("DSD device takeover was declined for this queue block"), {});
            return failSkipped(track);
        }

        const PlaybackStartPlan plan = m_playbackStartPlanner
            ? m_playbackStartPlanner(track) : PlaybackStartPlan{};
        if (plan.action == PlaybackStartPlan::Action::Skip) {
            trackStartSkipped(track, plan.reason, {});
            return failSkipped(track);
        }
        if (plan.action == PlaybackStartPlan::Action::DeferForDsdTakeover) {
            if (endSessionAsSkipped) {
                m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
            }
            ++m_playbackCommandGeneration;
            cancelMediaResolution();
            releaseActiveLease();
            releasePreparedLease();
            m_startUserInitiated = userInitiated;
            if (userInitiated) m_resolutionFailures = 0;
            m_backend->prepareNext({});
            m_pendingStagedStartPath.clear();
            m_backend->stop();
            m_pendingDsdTakeover = {
                true, track, playbackPath, plan.device,
                /*notifyScrobbler=*/true, /*startPaused=*/false,
                /*resumePositionMs=*/0, /*seekOnResolve=*/true,
                /*injectTrack=*/true, next.radioPick, userInitiated, recordHistory,
                m_providerRevision, timingAttempt
            };
            dsdTakeoverRequested(track, plan.device);
            return InjectedAdmission::Deferred;
        }

        if (next.radioPick && m_commitRadioPick && !m_commitRadioPick(track)) {
            if (commitAttempt > 0) {
                return InjectedAdmission::Declined;
            }
            AutoNext replacement = decideAutoNext();
            if (replacement.injected.path.empty()) {
                if (replacement.index >= 0 && replacement.index < std::ssize(m_queue)) {
                    if (endSessionAsSkipped) {
                        m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
                    }
                    if (enterSkipCascade) {
                        applyAutoNext(replacement, userInitiated, ResolvePurpose::Play,
                                      /*endSessionAsSkipped=*/false);
                    } else {
                        playAt(replacement.index, true, false, false, /*userInitiated=*/false);
                    }
                    return InjectedAdmission::Started;
                }
                return InjectedAdmission::Declined;
            }
            next = std::move(replacement);
            continue;
        }

        if (endSessionAsSkipped) {
            m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
        }
        commitInjectedLocalTrack(track, playbackPath, /*notifyScrobbler=*/true,
                                 /*startPaused=*/false, userInitiated, recordHistory, plan, timingAttempt);
        return InjectedAdmission::Started;
    }
    return InjectedAdmission::Declined;
}

bool PlayerCore::applyAutoNext(const AutoNext &next, bool userInitiated, ResolvePurpose purpose,
                               bool endSessionAsSkipped, std::uint64_t timingAttempt, bool startPaused)
{
    if (!next.injected.path.empty()) {
        // Library-wide or radio injection: run admission checks before
        // committing radio state or appending the track to the queue.
        return applyInjectedAutoNext(next, userInitiated, /*recordHistory=*/true,
                                     endSessionAsSkipped, /*enterSkipCascade=*/true, timingAttempt)
            != InjectedAdmission::Declined;
    }
    if (next.index >= 0 && next.index < std::ssize(m_queue)) {
        if (blockServiceStart(m_queue.at(next.index), {true, startPaused, false, timingAttempt}, purpose,
                              false, userInitiated, RouteWait::Kind::AutoNext, endSessionAsSkipped)) return true;
        if (endSessionAsSkipped) {
            m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
        }
        // A step to the very next row, in queue order or out of the play-next
        // region, consumes the region in order; every other move (shuffle pick,
        // remembered retrace, repeat-all wrap) is a jump that must collapse the
        // region so the rows it skips over aren't spuriously badged as "play next".
        const bool linearConsume = isLinearConsume(next.index);
        recordForwardStep(m_queueIndex, next.index);
        if (!linearConsume) {
            m_playNextInsertIndex = -1;
        }
        playAt(next.index, true, startPaused, false, userInitiated, purpose, timingAttempt);
        return true;
    }
    return false;
}

void PlayerCore::markVisited(int index)
{
    if (index >= 0 && index < std::ssize(m_queue)) {
        m_shuffleVisited.insert(index);
    }
}

void PlayerCore::pushHistory(int index)
{
    if (index >= 0 && index < std::ssize(m_queue)) {
        m_shuffleHistory.push_back(index);
    }
}

void PlayerCore::recordForwardStep(int fromIndex, int toIndex)
{
    pushHistory(fromIndex);
    // If the move matches the trail's top, it's a remembered Next: consume it.
    // Otherwise it's a fresh pick that diverges from the trail, which is no longer
    // valid forward navigation, so discard it.
    if (!m_shuffleForward.empty()
        && std::clamp(m_shuffleForward.back(), 0, static_cast<int>(m_queue.size()) - 1) == toIndex) {
        m_shuffleForward.pop_back();
    } else {
        m_shuffleForward.clear();
    }
}

void PlayerCore::playShuffleJump(int index, ServiceStart start)
{
    // An internal shuffle jump is never a linear consume: force the play-next
    // region to collapse to the new current+1 (playAt's stale-collapse will turn
    // the -1 sentinel into queueIndex+1) so the rows between the old and new
    // positions aren't badged. The forward trail is intentionally preserved.
    if (blockServiceStart(m_queue.at(index), start, ResolvePurpose::Play,
                          false, true)) return;
    m_playNextInsertIndex = -1;
    startAt(index, start, false, true, ResolvePurpose::Play);
}

void PlayerCore::refreshShuffleForManualPick(int previousIndex, int selectedIndex)
{
    if (m_shuffleMode == ShuffleMode::Off) {
        m_shuffleForward.clear();
        return;
    }
    if (previousIndex >= 0 && previousIndex < std::ssize(m_queue) && previousIndex != selectedIndex) {
        m_shuffleHistory.push_back(previousIndex);
    }
    m_shuffleForward.clear();
    m_shuffleVisited.clear();
    if (selectedIndex >= 0 && selectedIndex < std::ssize(m_queue)) {
        m_shuffleVisited.insert(selectedIndex);
    }
}

void PlayerCore::resetShuffleState()
{
    m_shuffleHistory.clear();
    m_shuffleForward.clear();
    m_shuffleVisited.clear();
    ++m_shufflePoolVersion;
    if (m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)) {
        m_shuffleVisited.insert(m_queueIndex);
    }
}

void PlayerCore::remapShuffleStateByOccurrence(const std::vector<std::string> &oldOrder)
{
    std::unordered_map<std::string, int> newIndexByOcc;
    newIndexByOcc.reserve(m_queue.size());
    for (int i = 0; i < std::ssize(m_queue); ++i) {
        newIndexByOcc.insert_or_assign(m_queue.at(static_cast<std::size_t>(i)).queueOccurrenceId, i);
    }
    if (!m_preparedOccurrenceId.empty()) {
        const auto pit = newIndexByOcc.find(m_preparedOccurrenceId);
        m_preparedNext.index = pit != newIndexByOcc.end() ? pit->second : -1;
    }
    std::unordered_set<int> remappedVisited;
    for (int oldIdx : m_shuffleVisited) {
        if (oldIdx >= 0 && oldIdx < std::ssize(oldOrder)) {
            const auto it = newIndexByOcc.find(oldOrder.at(oldIdx));
            if (it != newIndexByOcc.end()) remappedVisited.insert(it->second);
        }
    }
    if (m_queueIndex >= 0 && m_queueIndex < std::ssize(m_queue)) {
        remappedVisited.insert(m_queueIndex);
    }
    m_shuffleVisited = std::move(remappedVisited);

    std::vector<int> remappedHistory;
    remappedHistory.reserve(m_shuffleHistory.size());
    for (int oldIdx : m_shuffleHistory) {
        if (oldIdx >= 0 && oldIdx < std::ssize(oldOrder)) {
            const auto it = newIndexByOcc.find(oldOrder.at(oldIdx));
            if (it != newIndexByOcc.end()) remappedHistory.push_back(it->second);
        }
    }
    m_shuffleHistory = std::move(remappedHistory);

    std::vector<int> remappedForward;
    remappedForward.reserve(m_shuffleForward.size());
    for (int oldIdx : m_shuffleForward) {
        if (oldIdx >= 0 && oldIdx < std::ssize(oldOrder)) {
            const auto it = newIndexByOcc.find(oldOrder.at(oldIdx));
            if (it != newIndexByOcc.end()) remappedForward.push_back(it->second);
        }
    }
    m_shuffleForward = std::move(remappedForward);
}

void PlayerCore::stageExistingAutoNext(const AutoNext &next)
{
    if (next.injected.path.empty() && next.index >= 0 && next.index < std::ssize(m_queue)) {
        const Track candidate = m_queue.at(next.index);
        if (blockServiceStart(candidate, {false, true, true}, ResolvePurpose::Play,
                              false, false, RouteWait::Kind::StagedAutoNext)) return;
        const bool extension = candidate.hasServiceSource();
        const std::string candidatePath = extension ? candidate.path : resolvePath(candidate);
        const PlaybackStartPlan plan = m_playbackStartPlanner
            ? m_playbackStartPlanner(candidate) : PlaybackStartPlan{};
        if (candidatePath.empty()
            || isDsdTrack(m_currentTrack)
            || isDsdTrack(candidate)
            || plan.action != PlaybackStartPlan::Action::Normal) {
            m_pendingStagedStartPath.clear();
            m_backend->stop();
            return;
        }

        m_backend->setOutputMode(PlaybackBackend::OutputMode::Normal);
        const bool linearConsume = isLinearConsume(next.index);
        recordForwardStep(m_queueIndex, next.index);
        if (linearConsume) {
            m_queueIndex = next.index;
            collapsePlayNextIfStale();
        } else {
            m_queueIndex = next.index;
            m_playNextInsertIndex = m_queueIndex + 1;
        }
        currentIndexChanged(m_queueIndex, /*userInitiated=*/false);
        playNextRangeChanged();
        m_pendingStagedStartPath.clear();
        m_currentTrack = candidate;
        m_pendingStagedStartPath = m_currentTrack.path;
        markVisited(m_queueIndex);
        currentTrackChanged(m_currentTrack, /*notifyScrobbler=*/false);
        if (extension) {
            m_startUserInitiated = false;
            playCurrent({false, true, /*stagedStart=*/true});
        } else {
            m_activeSource = localSource(localFileUrl(candidatePath));
            mintPlayInstance(candidate.queueOccurrenceId, muzaiten::PlayInstanceState::Pending, 0);
            m_sessionTracker->stage(candidate, m_activeSource, false, ++m_playbackSessionGeneration);
            m_playRequested = false;
            m_backend->loadPaused(toStd(m_activeSource.url));
            prepareNext();
        }
        return;
    }
    m_pendingStagedStartPath.clear();
    m_backend->stop();
}

void PlayerCore::onPreparedTrackStarted()
{
    auto service = std::exchange(m_serviceHandoff, {});
    const auto settleUnused = muzaiten::native::makeScopeGuard([&] {
        if (service && service->admitted)
            m_sessionTracker->settleAdmittedStart(*service->admitted, PlaybackSessionEvent::EndReason::Replaced);
    });
    // The backend started the track we gaplessly preloaded; commit the same row
    // it prepared (which, under shuffle/repeat-all, is not simply index + 1).
    const int target = m_preparedNext.index;
    const bool occurrenceUsable = target >= 0 && target < std::ssize(m_queue)
        && !m_preparedOccurrenceId.empty()
        && m_queue.at(target).queueOccurrenceId == m_preparedOccurrenceId
        && m_preparedSourceGeneration == m_prepareNextGeneration
        && !m_preparedLeaseInvalidated
        && sourceUsable(m_preparedSource);
    const bool contextMatches = m_preparedContext && *m_preparedContext == decisionContext();
    const bool stopAfterThisTrack = m_stopAfterMode == StopAfterMode::NaturalCompletions
        && m_stopAfterRemainingCompletions == 1;
    std::optional<PreResolvedAutoNext> resolvedMismatch;
    bool keepPrepared = occurrenceUsable && contextMatches;
    if (!keepPrepared && occurrenceUsable && !contextMatches
        && !repeatsSong() && !stopAfterThisTrack) {
        // When mode or provider state changed after preloading, reconcile the
        // effective successor once: keep the armed gapless handoff if the exact
        // same usable occurrence still governs, otherwise bind the fallback to
        // the current queue/mode/provider state so synchronous completion
        // callbacks cannot make it apply stale picks.
        m_preparedContext.reset();
        const AutoNext resolved = decideAutoNext();
        if (resolved.injected.path.empty() && resolved.index == target) {
            m_preparedNext = resolved;
            m_preparedContext = decisionContext();
            keepPrepared = true;
        } else {
            m_preparedNext = {};
            resolvedMismatch = PreResolvedAutoNext{
                resolved,
                decisionContext(),
                m_repeatMode,
                m_radioActive,
                m_providerRevision,
            };
        }
    }
    if (!keepPrepared) {
        releasePreparedLease();
        m_backend->stop();
        if (!occurrenceUsable || !contextMatches) {
            m_preparedNext = {};
            m_preparedContext.reset();
        }
        finishCurrentTrack(std::move(resolvedMismatch));
        return;
    }

    // The outgoing track reached its natural end: the backend never emits
    // finished() when a gaplessly-preloaded track takes over, so signal it here
    // before any state mutation swaps m_currentTrack out.
    const std::uint64_t playbackGenBefore = m_playbackCommandGeneration;
    const std::uint64_t queueResetGenBefore = m_queueResetGeneration;
    const std::string expectedOccurrenceId = m_preparedOccurrenceId;
    const std::uint64_t providerRevBefore = m_providerRevision;
    m_brokenSongsInARow = 0;
    if (!m_currentTrack.path.empty()) {
        trackFinished(m_currentTrack);
    }
    if (m_playbackCommandGeneration != playbackGenBefore) {
        return;
    }
    if (m_queueResetGeneration != queueResetGenBefore) {
        releasePreparedLease();
        releaseActiveLease();
        m_sessionTracker->end(PlaybackSessionEvent::EndReason::Natural);
        disarmStopAfter(/*restoreGaplessPreparation=*/false);
        m_pendingStagedStartPath.clear();
        m_backend->stop();
        return;
    }
    const int committedTarget = m_preparedNext.index;
    const bool stillArmed = committedTarget >= 0 && committedTarget < std::ssize(m_queue)
        && !expectedOccurrenceId.empty()
        && m_preparedOccurrenceId == expectedOccurrenceId
        && m_queue.at(committedTarget).queueOccurrenceId == expectedOccurrenceId
        && m_preparedSourceGeneration == m_prepareNextGeneration
        && !m_preparedLeaseInvalidated
        && sourceUsable(m_preparedSource)
        && m_preparedContext && *m_preparedContext == decisionContext()
        && m_providerRevision == providerRevBefore;
    if (!stillArmed) {
        releasePreparedLease();
        m_backend->stop();
        if (m_preparedOccurrenceId == expectedOccurrenceId) {
            m_preparedNext = {};
            m_preparedContext.reset();
        }
        finishCurrentTrack(std::nullopt, /*emitFinishedSignal=*/false);
        return;
    }
    const bool triggered = consumeNaturalCompletion();

    m_backend->onGaplessTrackAdvanced();
    // Mirror applyAutoNext: a step in queue order or out of the play-next region
    // consumes the region; a shuffle pick, remembered retrace or repeat-all wrap
    // is a jump that collapses it (so skipped rows aren't badged "play next").
    const bool linearConsume = isLinearConsume(committedTarget);
    recordForwardStep(m_queueIndex, committedTarget);
    m_queueIndex = committedTarget;
    if (linearConsume) {
        collapsePlayNextIfStale();
    } else {
        m_playNextInsertIndex = m_queueIndex + 1;
    }
    currentIndexChanged(m_queueIndex, /*userInitiated=*/false);
    playNextRangeChanged();
    m_pendingStagedStartPath.clear();
    m_preparedRefreshTimer.stop();
    const auto prepRefresh = std::exchange(m_preparedRefreshRequest, 0);
    if (m_mediaResolver && prepRefresh) m_mediaResolver->cancel(prepRefresh);
    const auto prepCheck = std::exchange(m_preparedCheckRequest, 0);
    if (m_mediaResolver && prepCheck) m_mediaResolver->cancel(prepCheck);
    m_preparedReadReservation = 0;
    m_preparedRefreshFailed = false;
    m_preparedRefreshCount = 0;
    releaseActiveLease();
    m_currentTrack = m_queue.at(m_queueIndex);
    m_activeSource = std::exchange(m_preparedSource, PlayableSource{});
    m_activeLeaseInvalidated = false;
    const auto resolvedUpdate = applyResolvedSourceMetadata(m_activeSource);
    const auto admitted = service ? std::exchange(service->admitted, {}) : std::nullopt;
    if (service) {
        m_currentFirstAudioRendered = false;
        m_firstAudioAttempt = service->attempt;
        m_preparedOpeningKey.clear();
        m_preparedLeaseChecked = false;
    }
    m_sessionTracker->gapless(m_currentTrack, m_activeSource,
                              admitted ? admitted->sessionGeneration : ++m_playbackSessionGeneration,
                              admitted ? &*admitted : nullptr);
    if (admitted) {
        m_sessionTracker->updateSource(m_activeSource);
    }
    const auto gaplessState = triggered
        ? muzaiten::PlayInstanceState::Paused
        : muzaiten::PlayInstanceState::Audible;
    mintPlayInstance(m_currentTrack.queueOccurrenceId, gaplessState, 0);
    if (admitted) {
        playInstanceDurable(m_playInstanceId, admitted->sessionId);
    }
    if (gaplessState == muzaiten::PlayInstanceState::Audible) {
        playInstanceFirstAudible(m_playInstanceId);
    }
    if (triggered) {
        m_pendingStagedStartPath = m_currentTrack.path;
    }
    markVisited(m_queueIndex);
    currentTrackChanged(m_currentTrack, /*notifyScrobbler=*/!triggered);
    if (resolvedUpdate.metadataBackfilled && m_currentTrack.hasServiceSource()) {
        extensionTrackMetadataBackfilled(m_currentTrack);
    }
    if (triggered) {
        pause();
        disarmStopAfter(/*restoreGaplessPreparation=*/true);
        stopAfterTriggered();
        return;
    }
    if (service) recountStopAfter();
    else prepareNext();
}

void PlayerCore::onFinished()
{
    finishCurrentTrack(std::nullopt, /*emitFinishedSignal=*/true);
}

void PlayerCore::finishCurrentTrack(std::optional<PreResolvedAutoNext> preResolved, bool emitFinishedSignal,
                                    PlaybackSessionEvent::EndReason endReason)
{
    releaseActiveLease();
    m_sessionTracker->end(endReason);
    if (m_queue.empty() || m_queueIndex < 0) {
        releasePreparedLease();
        disarmStopAfter(/*restoreGaplessPreparation=*/false);
        m_pendingStagedStartPath.clear();
        m_backend->stop();
        return;
    }
    // The backend reported the current track played out to its natural end.
    const std::uint64_t playbackGenBefore = m_playbackCommandGeneration;
    const std::uint64_t queueResetGenBefore = m_queueResetGeneration;
    if (endReason == PlaybackSessionEvent::EndReason::Natural) m_brokenSongsInARow = 0;
    if (emitFinishedSignal && !m_currentTrack.path.empty()) {
        trackFinished(m_currentTrack);
    }
    if (m_playbackCommandGeneration != playbackGenBefore) {
        return;
    }
    if (m_queueResetGeneration != queueResetGenBefore || m_queue.empty() || m_queueIndex < 0) {
        releasePreparedLease();
        disarmStopAfter(/*restoreGaplessPreparation=*/false);
        m_pendingStagedStartPath.clear();
        m_backend->stop();
        return;
    }
    const bool triggered = (endReason == PlaybackSessionEvent::EndReason::Natural)
        && consumeNaturalCompletion();
    if (triggered) {
        AutoNext next = m_preparedNext;
        if (repeatsSong()) {
            next = {m_queueIndex, {}};
        }
        disarmStopAfter(/*restoreGaplessPreparation=*/false);
        if (next.injected.path.empty() && next.index >= 0 && next.index < std::ssize(m_queue)) {
            stageExistingAutoNext(next);
        } else {
            m_pendingStagedStartPath.clear();
            m_backend->stop();
        }
        stopAfterTriggered();
        return;
    }
    if (repeatsSong()) {
        // Re-play the current track from the top.
        playAt(m_queueIndex, true, false, false, /*userInitiated=*/false);
        return;
    }
    // This path runs only when nothing was preloaded: a pull, an advance the
    // backend could not preload, or the end of the queue.
    const bool preResolvedCurrent = preResolved
        && !m_preparedContext
        && preResolved->context == decisionContext()
        && preResolved->repeatMode == m_repeatMode
        && preResolved->radioActive == m_radioActive
        && preResolved->providerRevision == m_providerRevision
        && (preResolved->target.injected.path.empty()
            ? (preResolved->target.index < 0 || preResolved->target.index < std::ssize(m_queue))
            : ((preResolved->target.injected.hasServiceSource()
                    ? (m_mediaResolver != nullptr
                       && (m_mediaResolver->trackRoute(preResolved->target.injected).has_value()
                           || MediaRef::fromUri(preResolved->target.injected.path).has_value()))
                    : !resolvePath(preResolved->target.injected).empty())
                && std::ranges::none_of(m_queue, [&preResolved](const Track &track) {
                       return track.path == preResolved->target.injected.path;
                   })));
    const AutoNext target = preResolvedCurrent
        ? validatedRadioAutoNext(std::move(preResolved->target))
        : boundaryAutoNext();
    if (target.index >= 0 || !target.injected.path.empty()) {
        const bool service = target.injected.path.empty() && target.index >= 0 && target.index < std::ssize(m_queue)
            && m_queue.at(target.index).hasServiceSource();
        if (applyAutoNext(target, /*userInitiated=*/false,
                          service ? ResolvePurpose::Revalidate : ResolvePurpose::Play)) {
            return;
        }
    }
    // End of queue: tear the pipeline down so hasSource() is false and
    // the output device is freed. A later Play will restart cleanly.
    const Track endedTrack = m_currentTrack;
    releasePreparedLease();
    disarmStopAfter(/*restoreGaplessPreparation=*/false);
    m_pendingStagedStartPath.clear();
    transitionPlayInstanceState(muzaiten::PlayInstanceState::Ended);
    m_backend->stop();
    if (endReason == PlaybackSessionEvent::EndReason::Natural && !endedTrack.path.empty()) {
        queueEndedNaturally(endedTrack);
    }
}
