#include "player/PlayerCore.h"
#include "core/MediaRef.h"
#include "core/PlaybackTiming.h"
#include "native/EventLoop.h"
#include "extensions/PublicListingRoute.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Log.h"
#include "core/JsonQt.h"
#include "native/ScopeGuard.h"
#include "playback/PlaybackBackend.h"
#include "player/PlaybackSessionTracker.h"

#include <QHash>
#include <QSet>

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <utility>

namespace {
std::string toStd(const QString &s) { return s.toStdString(); }
QString toQStr(std::string_view s) { return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size())); }

struct PlayerCoreGuard {
    PlayerCore *ptr = nullptr;
    muzaiten::native::AliveToken alive;
    explicit operator bool() const noexcept { return ptr != nullptr && alive.alive(); }
    PlayerCore *operator->() const noexcept { return ptr; }
};
constexpr qint64 kSourceExpiryMarginMs = 30000;
constexpr qint64 kServiceHandoffArmWindowMs = 8000;
constexpr qint64 kPreparedRefreshWindowMs = 16000;
constexpr qint64 kArmedRefreshLeadMs = 5000;
constexpr int kMaxPreparedRefreshes = 3;
Track queueOccurrence(Track track, const QVector<Track> &queue)
{
    if (track.queueOccurrenceId.isEmpty() || std::ranges::any_of(queue, [&](const Track &row) {
            return row.queueOccurrenceId == track.queueOccurrenceId;
        })) {
        track.queueOccurrenceId = QString::fromStdString(muzaiten::musicdata::TypeId::mint("occurrence").format());
    }
    return track;
}

QString localFileUrl(const QString &path)
{
    return path.isEmpty()
        ? QString()
        : QString::fromStdString(muzaiten::native::fileUrlFromLocalPath(path.toStdString()));
}

PlayableSource localSource(const QString &url)
{
    PlayableSource source;
    source.url = url;
    source.local = true;
    return source;
}

void recordAcceptedHandle(const PlayableSource &source)
{
    if (!source.timingAttempt) return;
    if (source.lease.valid() && source.deliveryKind == QStringLiteral("loopback-gateway")) {
        const QByteArray utf8 = source.lease.leaseId.toUtf8();
        const std::string hex = muzaiten::native::sha256Hex(
            std::string_view(utf8.constData(), static_cast<size_t>(utf8.size())));
        PlaybackTiming::record(source.timingAttempt,
                               PlaybackTiming::attemptToken(source.timingAttempt) + "/lease-"
                                   + hex.substr(0, 16),
                               "lease-link", true);
    }
    PlaybackTiming::mark(source.timingAttempt, "handle-accepted");
}

bool hasExplicitAccountPin(const Track &track)
{
    if (!track.extensionConnectionId.isEmpty()) return true;
    if (track.extensionListing && track.extensionListing->accountScoped) {
        const QString &acct = track.extensionListing->ownerAccount;
        if (!acct.isEmpty() && acct != QLatin1String("media")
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
    QString fallbackActiveConn;
    if (resolver && route && route->status == ServiceRouteResult::Status::Routed) {
        fallbackActiveConn = resolver->routedConnection(*route);
    }
    return extensionTrackOwnerKey(track, nullptr, route ? &*route : nullptr,
                                  fallbackActiveConn.isEmpty() ? nullptr : &fallbackActiveConn);
}

QString canonicalTrackKey(const Track &track, const MediaResolver *resolver)
{
    if (track.localCatalogue && !track.localCatalogue->recording.isEmpty()) {
        return QStringLiteral("rec:") + track.localCatalogue->recording;
    }
    if (track.hasServiceSource()) {
        if (const auto owner = playerTrackOwnerKey(track, resolver); owner && owner->valid()) {
            return QStringLiteral("svc:") + owner->cacheKey();
        }
        return QStringLiteral("svc:") + track.path;
    }
    return QStringLiteral("path:") + track.path;
}

// Effective owner of a media.resolve reply itself (never inherited from the requested row's scope).
std::optional<ExtensionTrackOwnerKey> sourceReplyOwnerKey(const PlayableSource &source,
                                                          const Track &originTrack)
{
    using ExtensionCatalogue::ObservationScope;
    using ExtensionCatalogue::extensionOwnerAccountToken;
    const QString uri = !source.mediaPath.isEmpty() ? source.mediaPath : originTrack.path;
    const auto ref = MediaRef::fromUri(uri);
    const QString extId = !source.extensionId.isEmpty()
        ? source.extensionId
        : (ref ? ref->extensionId : QString{});
    if (uri.isEmpty() || extId.isEmpty()) return std::nullopt;
    const QString account = !source.connectionId.isEmpty()
        ? source.connectionId
        : QString(extensionOwnerAccountToken);
    return ExtensionTrackOwnerKey{uri, ObservationScope::Account, extId, account};
}
}

bool PlayerCore::sourceMatchesOccurrence(const PlayableSource &source, const Track &track) const
{
    if (source.lease.valid() && source.lease.occurrenceId != track.queueOccurrenceId) return false;
    if (!m_mediaResolver || !track.hasServiceSource()) return true;
    const auto route = m_mediaResolver->trackRoute(track);
    if (!route) return track.extensionConnectionId.isEmpty() || track.extensionConnectionId == source.connectionId;
    return route->status == ServiceRouteResult::Status::Routed && route->extensionId == source.extensionId
        && (source.mediaPath.isEmpty() || route->uri == source.mediaPath)
        && (route->connectionId.isEmpty() || route->connectionId == source.connectionId);
}

qint64 PlayerCore::nowMs() const
{
    if (m_clock) return m_clock();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

qint64 PlayerCore::monotonicNowMs() const
{
    if (m_clock) return m_clock();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void PlayerCore::setSessionClock(std::function<qint64()> monotonicClock, std::function<qint64()> wallClock)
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
    const bool stalled = !playbackStallReason().isEmpty()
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
    const QString &occurrenceId,
    muzaiten::PlayInstanceState initialState,
    qint64 initialPositionMs)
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
    m_playInstancePositionMs = std::max<qint64>(0, initialPositionMs);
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
    const QString &errorCode,
    const QString &errorMessage)
{
    if (m_playInstanceId.empty()) return;
    const auto previous = m_playInstanceState;
    if (previous == newState && newState != muzaiten::PlayInstanceState::Refused) return;
    m_playInstanceState = newState;
    if (newState == muzaiten::PlayInstanceState::Audible) {
        m_playInstanceHasRenderedAudio = true;
        const bool stalled = m_backend->state() == PlaybackBackend::State::Buffering
            || !playbackStallReason().isEmpty()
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
                                errorCode.isEmpty() ? QStringLiteral("playback_refused") : errorCode,
                                errorMessage);
    } else if (newState == muzaiten::PlayInstanceState::Ended
               && previous == muzaiten::PlayInstanceState::Pending) {
        playInstanceSuperseded(m_playInstanceId, {});
    }
}

void PlayerCore::publishTimebaseSnapshot(qint64 positionMs, double rate)
{
    if (m_playInstanceId.empty()) return;
    m_playInstancePositionMs = std::max<qint64>(0, positionMs);
    m_playInstanceRate = rate;
    m_playInstanceMonotonicAtMs = monotonicNowMs();
    timebaseChanged(timebaseSnapshot());
}

bool PlayerCore::sourceUsable(const PlayableSource &source) const
{
    return !source.url.isEmpty() && (source.expiresAtMs == 0 || source.expiresAtMs > nowMs() + 30000);
}

namespace {

PlaybackBackend::ServiceStreamInfo makeServiceStreamInfo(const Track &track, const PlayableSource &source,
                                                         bool restoringPosition)
{
    PlaybackBackend::ServiceStreamInfo info;
    info.representation = source.representation;
    info.deliveryKind = toStd(source.deliveryKind);
    info.codec = toStd(source.actualRendition.codec.isEmpty() ? track.codec : source.actualRendition.codec);
    info.bitrateKbps = source.actualRendition.bitrateKbps > 0 ? source.actualRendition.bitrateKbps : track.bitrateKbps;
    info.sampleRateHz = source.actualRendition.sampleRateHz > 0 ? source.actualRendition.sampleRateHz : track.sampleRateHz;
    info.bitDepth = source.actualRendition.bitDepth > 0 ? source.actualRendition.bitDepth : track.bitDepth;
    info.channels = source.actualRendition.channels > 0 ? source.actualRendition.channels : track.channels;
    info.durationMs = source.metadata.durationMs > 0 ? source.metadata.durationMs : track.durationMs;
    info.expiresAtMs = source.expiresAtMs;
    info.restoringPosition = restoringPosition;
    info.extensionId = toStd(source.extensionId.isEmpty() ? source.lease.extensionId : source.extensionId);
    info.connectionId = toStd(source.connectionId.isEmpty() ? source.lease.connectionId : source.connectionId);
    info.leaseId = toStd(source.lease.leaseId);
    namespace jsonqt = muzaiten::jsonqt;
    const muzaiten::native::Json key = muzaiten::native::Json::array({
        info.extensionId,
        info.connectionId,
        source.connectionGeneration,
        static_cast<qint64>(source.processGeneration),
        jsonqt::jstr(source.mediaPath.isEmpty() ? track.path : source.mediaPath),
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
    Q_ASSERT(m_backend != nullptr);
    const auto alive = m_alive.token();
    m_backend->setServiceSourceCheck([this](const std::string &url) { return canOpenServiceSource(toQStr(url)); });
    m_backend->setServiceReadHooks(
        [this](const std::string &url) -> std::optional<std::uint64_t> {
            if (!m_mediaResolver || toQStr(url) != m_activeSource.url) return std::nullopt;
            const QString extId = !m_activeSource.extensionId.isEmpty()
                ? m_activeSource.extensionId : m_activeSource.lease.extensionId;
            if (extId.isEmpty()) return std::nullopt;
            const auto token = m_mediaResolver->beginRead(m_activeSource, /*speculative=*/false);
            if (token.has_value()) m_activeReadReservations.insert(*token, extId);
            if (!token.has_value()) return std::nullopt;
            return static_cast<std::uint64_t>(*token);
        },
        [this](std::uint64_t token) {
            endReadReservation(static_cast<quint64>(token));
        });
    m_backend->setServiceClock([this]() { return nowMs(); });
    m_internalConns.push_back(m_backend->serviceSourceOpenBlocked.connectScoped(
        alive, [this](qint64 pos, bool playing) { recoverServiceSource(pos, playing); }));
    m_internalConns.push_back(m_backend->serviceContinuationStalled.connectScoped(
        alive, [this](bool terminal) { handleServiceContinuationStalled(terminal); }));
    m_internalConns.push_back(m_sessionTracker->eventReady.connectScoped(
        alive, [this](const PlaybackSessionEvent &event) { playbackSessionEvent(event); }));
    m_internalConns.push_back(m_backend->stateChanged.connectScoped(
        alive, [this](PlaybackBackend::State state) { m_sessionTracker->stateChanged(state); }));
    m_internalConns.push_back(m_backend->positionChanged.connectScoped(
        alive, [this](qint64 pos) { m_sessionTracker->sample(pos); }));
    m_internalConns.push_back(m_backend->positionChanged.connectScoped(alive, [this](std::int64_t pos) {
        if (m_playInstanceId.empty() || m_inOutputSwitch || m_pendingServiceResume
            || !playbackStallReason().isEmpty()) {
            return;
        }
        if (m_playInstanceState == muzaiten::PlayInstanceState::Pending) {
            return;
        }
        if (m_playInstanceState == muzaiten::PlayInstanceState::Audible
            || m_playInstanceState == muzaiten::PlayInstanceState::Paused) {
            m_playInstancePositionMs = std::max<qint64>(0, pos);
            m_playInstanceMonotonicAtMs = monotonicNowMs();
        }
    }));
    m_internalConns.push_back(m_backend->errorOccurred.connectScoped(alive, [this](const std::string &errorStd) {
        clearServiceArtworkSource();
        const QString error = toQStr(errorStd);
        const std::string lastCode = m_backend->lastErrorCode();
        const QString code = lastCode.empty()
            ? QStringLiteral("playback_error")
            : toQStr(lastCode);
        const QString occId = !m_currentTrack.queueOccurrenceId.isEmpty()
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
    }));
    m_internalConns.push_back(m_backend->serviceDeliveryStalled.connectScoped(alive, [this](bool started) {
        cancelMediaResolution();
        const auto generation = m_startGeneration;
        const QString code = started ? QStringLiteral("stream_stalled") : QStringLiteral("stream_start_timeout");
        m_sessionTracker->end(PlaybackSessionEvent::EndReason::Error, code);
        // Terminal observers can synchronously start another occurrence.
        if (generation != m_startGeneration) return;
        const auto &lease = m_activeSource.lease;
        const PlaybackStall stall{
            m_currentTrack.queueOccurrenceId,
            code,
            started ? QStringLiteral("Playback timed out after audio stopped")
                    : QStringLiteral("Playback timed out waiting for audio"),
            m_activeSource.extensionId.isEmpty() ? lease.extensionId : m_activeSource.extensionId,
            m_activeSource.connectionId.isEmpty() ? lease.connectionId : m_activeSource.connectionId,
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
        alive, [this](qint64) { maybeArmServiceHandoff(); }));
    m_internalConns.push_back(m_backend->durationChanged.connectScoped(
        alive, [this](qint64) { maybeArmServiceHandoff(); }));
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
            m_playInstancePositionMs = std::max<qint64>(0, m_backend->position());
            transitionPlayInstanceState(muzaiten::PlayInstanceState::Audible);
            playInstanceFirstAudible(m_playInstanceId);
        } else if (!m_playInstanceId.empty() && !m_playInstanceHasRenderedAudio) {
            m_playInstanceHasRenderedAudio = true;
            if (m_backend->state() == PlaybackBackend::State::Playing && playbackStallReason().isEmpty()) {
                m_playInstancePositionMs = std::max<qint64>(0, m_backend->position());
                transitionPlayInstanceState(muzaiten::PlayInstanceState::Audible);
                playInstanceFirstAudible(m_playInstanceId);
            }
        }
        if (!m_startInProgress) prepareNext();
    }));
    m_internalConns.push_back(m_backend->serviceOpeningReady.connectScoped(alive, [this](const std::string &key) {
        if (toQStr(key) == m_preparedOpeningKey) {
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
                && !m_pendingServiceResume && playbackStallReason().isEmpty()) {
                if (m_playInstanceHasRenderedAudio) {
                    const qint64 pos = std::max<qint64>(0, m_backend->position());
                    if (m_playInstanceState != muzaiten::PlayInstanceState::Audible) {
                        m_playInstancePositionMs = pos;
                        transitionPlayInstanceState(muzaiten::PlayInstanceState::Audible);
                    } else if (m_playInstanceRate != 1.0) {
                        publishTimebaseSnapshot(pos, 1.0);
                    }
                } else if (m_playInstanceState == muzaiten::PlayInstanceState::Paused) {
                    m_playInstancePositionMs = std::max<qint64>(0, m_backend->position());
                    transitionPlayInstanceState(muzaiten::PlayInstanceState::Audible);
                    playInstanceFirstAudible(m_playInstanceId);
                }
            }
            maybeArmServiceHandoff();
        } else if (state == PlaybackBackend::State::Paused) {
            if (m_pausedAtMs == 0) m_pausedAtMs = nowMs();
            if (!m_inOutputSwitch && !m_playInstanceId.empty()) {
                if (m_playInstanceState == muzaiten::PlayInstanceState::Audible) {
                    m_playInstancePositionMs = std::max<qint64>(0, m_backend->position());
                    transitionPlayInstanceState(muzaiten::PlayInstanceState::Paused);
                } else if (m_playInstanceState == muzaiten::PlayInstanceState::Pending
                           && !m_pendingServiceStart && !m_resolveRequest
                           && !m_sessionTracker->isAdmitting() && m_backend->hasSource()) {
                    transitionPlayInstanceState(muzaiten::PlayInstanceState::Paused);
                }
            }
        } else if (state == PlaybackBackend::State::Buffering) {
            if (!m_playInstanceId.empty() && isPlayInstanceActive()) {
                const qint64 frozenPos = m_playInstanceHasRenderedAudio
                    ? std::max<qint64>(0, m_backend->position())
                    : m_playInstancePositionMs;
                publishTimebaseSnapshot(frozenPos, 0.0);
            }
            if (m_activeLeaseInvalidated || m_pendingServiceResume) withdrawPendingServiceSource();
        } else if (state == PlaybackBackend::State::Stopped) {
            m_pausedAtMs = 0;
        }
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
            [guard](const QString &extensionId, const QString &connectionId,
                    const QString &leaseId, const QString &reason) {
                if (guard) guard->onLeaseInvalidated(extensionId, connectionId, leaseId, reason);
            });
        m_mediaResolver->setSourceReadinessChangedCallback(
            [guard](const QString &extensionId, const QString &connectionId,
                    bool ready, const QString &code, const QString &reason) {
                if (guard) guard->onSourceReadinessChanged(extensionId, connectionId, ready, code, reason);
            });
    }
}

bool PlayerCore::isSourceBreakerOpen(const QString &extensionId, const QString &connectionId) const
{
    return m_sourceBreaker.isOpen(PlaybackSourceKey{extensionId, connectionId}, monotonicNowMs());
}

std::optional<PlaybackSourceKey> PlayerCore::serviceSourceKey(const Track &track) const
{
    if (!track.hasServiceSource()) return std::nullopt;
    QString extensionId;
    QString connectionId = track.extensionConnectionId;
    if (m_mediaResolver) {
        if (const auto route = m_mediaResolver->trackRoute(track)) {
            extensionId = route->extensionId;
            const QString routedConn = m_mediaResolver->routedConnection(*route);
            if (!routedConn.isEmpty()) connectionId = routedConn;
            else if (!route->connectionId.isEmpty()) connectionId = route->connectionId;
        }
    }
    if (extensionId.isEmpty()) {
        if (const auto ref = MediaRef::fromUri(track.path)) {
            extensionId = ref->extensionId;
        }
    }
    if (extensionId.isEmpty()) return std::nullopt;
    return PlaybackSourceKey{extensionId, connectionId};
}

QString PlayerCore::sourceDisplayName(const QString &extensionId) const
{
    if (m_mediaResolver && !extensionId.isEmpty()) {
        if (const auto routing = m_mediaResolver->serviceRouting()) {
            if (const auto ext = routing->extension(extensionId)) {
                if (!ext->name.isEmpty()) return ext->name;
            }
        }
    }
    return extensionId;
}

int PlayerCore::continuationSeedIndex() const
{
    // A shuffled queue has a known final occurrence once the last draw plays.
    if (m_shuffleMode != ShuffleMode::Off && !m_radioActive
        && m_queueIndex >= 0 && m_queueIndex < m_queue.size()
        && !shuffleHasPendingRows()) {
        const Track &current = m_queue.at(m_queueIndex);
        if (!current.missing && !current.path.isEmpty() && current.extensionListingError.isEmpty()) {
            return m_queueIndex;
        }
    }
    for (int i = static_cast<int>(m_queue.size()) - 1; i >= 0; --i) {
        const Track &track = m_queue.at(i);
        if (!track.missing && !track.path.isEmpty() && track.extensionListingError.isEmpty()) return i;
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
    if (m_queue.isEmpty()) return false;
    const qint64 now = monotonicNowMs();
    const auto isRowHealthy = [&](int idx) -> bool {
        if (idx < 0 || idx >= m_queue.size()) return false;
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
        for (int i = 0; i < m_queue.size(); ++i) {
            if (i == fromIndex) continue;
            if (!m_shuffleVisited.contains(i) && isRowHealthy(i)) return true;
        }
        if (m_repeatMode == RepeatMode::All) {
            for (int i = 0; i < m_queue.size(); ++i) {
                if (i != fromIndex && isRowHealthy(i)) return true;
            }
        }
        return false;
    }
    for (int i = fromIndex + 1; i < m_queue.size(); ++i) {
        if (isRowHealthy(i)) return true;
    }
    if (m_repeatMode == RepeatMode::All) {
        for (int i = 0; i < fromIndex && i < m_queue.size(); ++i) {
            if (isRowHealthy(i)) return true;
        }
    }
    return false;
}

void PlayerCore::stopForTrippedSource(const PlaybackSourceKey &key, const Track &fallbackTrack,
                                      const QString &code, const QString &reason,
                                      const QString &fallbackMessage, bool preserveExactTrack)
{
    const auto st = m_sourceBreaker.state(key);
    const QString effectiveCode = !code.isEmpty() ? code
        : (st && !st->lastCode.isEmpty() ? st->lastCode : QStringLiteral("unavailable"));
    const QString effectiveReason = !reason.isEmpty() ? reason
        : (st ? st->lastReason : QString{});
    const QString effectiveFallback = !fallbackMessage.isEmpty() ? fallbackMessage
        : (st ? st->lastMessage : QString{});
    const QString blockMessage = PlaybackSourceBreaker::formatBlockMessage(
        sourceDisplayName(key.extensionId), effectiveCode, effectiveReason, effectiveFallback);

    const QString anchorOcc = std::exchange(m_failureStreakAnchorOccurrenceId, {});
    if (!preserveExactTrack && !anchorOcc.isEmpty()) {
        const int anchorIdx = indexOfOccurrence(anchorOcc);
        if (anchorIdx >= 0 && anchorIdx < m_queue.size()) {
            if (m_queueIndex != anchorIdx) {
                m_queueIndex = anchorIdx;
                collapsePlayNextIfStale();
                currentIndexChanged(m_queueIndex, /*userInitiated=*/false);
                playNextRangeChanged();
            }
            presentTrack(m_queue.at(m_queueIndex));
        }
    }
    const QString errorOcc = (m_queueIndex >= 0 && m_queueIndex < m_queue.size())
        ? m_queue.at(m_queueIndex).queueOccurrenceId
        : fallbackTrack.queueOccurrenceId;
    transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused, effectiveCode, blockMessage);
    stop();
    m_playbackError = {errorOcc, effectiveCode, blockMessage};
    playbackStallChanged();
    trackStartBlocked(blockMessage);
}

void PlayerCore::onSourceReadinessChanged(const QString &extensionId, const QString &connectionId,
                                          bool ready, const QString &code, const QString &reason)
{
    if (extensionId.isEmpty()) return;
    if (ready) {
        m_sourceBreaker.clearForRecovery(extensionId, connectionId);
        if (m_backend->state() == PlaybackBackend::State::Playing && !m_startInProgress) {
            prepareNext();
        }
        return;
    }
    m_sourceBreaker.tripLatched(PlaybackSourceKey{extensionId, connectionId}, code, reason);
    const auto matchesTarget = [&](const QString &targetExt, const QString &targetConn) {
        if (targetExt != extensionId) return false;
        return connectionId.isEmpty() || targetConn.isEmpty() || targetConn == connectionId;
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
    if (m_bootResolveRequest && m_queueIndex >= 0 && m_queueIndex < m_queue.size()) {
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
    if (!m_currentTrack.hasServiceSource() || m_activeSource.url.isEmpty()) return;
    if (m_backend->state() == PlaybackBackend::State::Playing && !m_backend->sourceStartPending()) {
        revalidateAndResumeActive(std::max<qint64>(0, m_backend->position()), true);
    } else {
        ++m_startGeneration;
        withdrawPendingServiceSource();
        releaseActiveLease();
        m_activeSource.url.clear();
        m_activeLeaseInvalidated = true;
    }
}

QString PlayerCore::currentPlaybackSessionId() const
{
    return m_sessionTracker->currentSessionId();
}

std::optional<PlaybackReportScope> PlayerCore::admittedReportScope(const Track &track) const
{
    QString routedPath;
    if (m_mediaResolver && track.hasServiceSource()) {
        if (const auto route = m_mediaResolver->trackRoute(track);
            route && route->status == ServiceRouteResult::Status::Routed) {
            routedPath = route->uri;
        }
    }
    return m_sessionTracker->admittedReportScope(track, routedPath);
}

void PlayerCore::attachListenId(const QString &sessionId, const QString &listenId)
{
    m_sessionTracker->attachListenId(sessionId, listenId);
}

bool PlayerCore::usesExtensionForPlayback(const QString &id) const
{
    const auto state = m_backend->state();
    return (m_resolveRequest && m_activeResolveExtensionId == id)
        || (m_activeSource.extensionId == id && (m_sessionTracker->hasSession() || state == PlaybackBackend::State::Playing
            || state == PlaybackBackend::State::Paused || state == PlaybackBackend::State::Buffering));
}

const PlayableSource *PlayerCore::currentServiceArtworkSource() const
{
    const auto &source = m_activeSource;
    if (source.artwork.ref.isEmpty() || source.queueOccurrenceId.isEmpty()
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
    if (m_activeSource.artwork.ref.isEmpty()) return;
    m_activeSource.artwork = {};
    serviceArtworkSourceChanged();
}

void PlayerCore::releaseReadReservations()
{
    m_preparedReadReservation = 0;
    if (m_activeReadReservations.isEmpty()) return;
    const auto reservations = std::exchange(m_activeReadReservations, {});
    if (!m_mediaResolver) return;
    for (auto it = reservations.cbegin(); it != reservations.cend(); ++it) {
        m_mediaResolver->endRead(it.value(), it.key());
    }
}

void PlayerCore::endReadReservation(quint64 token)
{
    if (m_preparedReadReservation == token) m_preparedReadReservation = 0;
    const auto it = m_activeReadReservations.find(token);
    if (it == m_activeReadReservations.end()) return;
    const QString extId = it.value();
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
    if (!preserveOpening && !m_preparedOpeningKey.isEmpty()) {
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
    if (m_deeperBlocked || !m_mediaResolver || depth > 3 || m_preparedSource.url.isEmpty()
        || m_preparedNext.index != m_queueIndex + 1 || m_shuffleMode != ShuffleMode::Off
        || m_repeatMode == RepeatMode::One || m_queueIndex + depth >= m_queue.size()) return;
    const Track track = m_queue.at(m_queueIndex + depth);
    if (!track.hasServiceSource()) return;
    if (const auto key = serviceSourceKey(track); key && m_sourceBreaker.isOpen(*key, monotonicNowMs())) return;
    const auto limits = m_mediaResolver->prefetchLimits(track);
    if (depth > limits.maxDepth) return;
    const quint64 generation = ++m_deeperGeneration;
    m_loop->scheduleAfter(std::chrono::milliseconds(std::max(0, limits.intervalMs)),
                          [this, alive = m_alive.token(), generation, depth, track] {
        if (!alive) return;
        if (generation != m_deeperGeneration || m_deeperBlocked || !m_mediaResolver
            || m_queueIndex + depth >= m_queue.size()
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
                guard->m_activeReadReservations.insert(*reservation, toQStr(info.extensionId));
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
    if (!preserveOpening && !m_bootSource.url.isEmpty()) {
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
    if (!m_bootPrefetchEligible || !m_mediaResolver || m_bootResolveRequest || !m_bootOccurrenceId.isEmpty()
        || m_queueIndex < 0 || m_queueIndex >= m_queue.size()
        || m_backend->state() != PlaybackBackend::State::Stopped || m_backend->hasSource()
        || m_routeWait || m_pendingServiceStart || m_resolveRequest) return;
    const Track track = m_queue.at(m_queueIndex);
    if (!track.hasServiceSource() || track.queueOccurrenceId.isEmpty()) return;
    if (const auto key = serviceSourceKey(track); key && m_sourceBreaker.isOpen(*key, monotonicNowMs())) return;
    const auto route = m_mediaResolver->trackRoute(track);
    if (!route || route->status != ServiceRouteResult::Status::Routed
        || !m_mediaResolver->playbackWaitReason(track, *route).isEmpty()) return;
    m_bootPrefetchEligible = false;
    m_bootOccurrenceId = track.queueOccurrenceId;
    const PlayerCoreGuard guard{this, m_alive.token()};
    MediaResolver *resolver = m_mediaResolver;
    const auto completed = std::make_shared<bool>(false);
    const auto request = resolver->prefetch(track, 0, m_qualityPolicy,
        [guard, resolver, completed, track](Async::Result<PlayableSource> result) {
            *completed = true;
            if (!guard || guard->m_bootOccurrenceId != track.queueOccurrenceId
                || guard->m_queueIndex < 0 || guard->m_queueIndex >= guard->m_queue.size()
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
            guard->m_activeReadReservations.insert(*reservation, toQStr(info.extensionId));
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

qint64 PlayerCore::preparedSourceExpiryMs() const
{
    qint64 expiry = m_preparedSource.expiresAtMs > 0 ? m_preparedSource.expiresAtMs : 0;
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
        || m_preparedOpeningKey.isEmpty() || m_preparedSource.url.isEmpty()
        || m_stopAfterMode != StopAfterMode::None || m_repeatMode == RepeatMode::One
        || row < 0 || row >= m_queue.size() || m_preparedNext.radioPick || !m_preparedNext.injected.path.isEmpty()
        || m_preparedSourceGeneration != m_prepareNextGeneration || m_preparedLeaseInvalidated
        || !m_preparedContext || *m_preparedContext != decisionContext()) {
        return false;
    }
    const qint64 expiry = preparedSourceExpiryMs();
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
    const qint64 duration = m_backend->duration() > 0 ? m_backend->duration() : m_currentTrack.durationMs;
    if (duration <= 0) return false;
    const qint64 remaining = std::max<qint64>(0, duration - m_backend->position());
    if (!armed && remaining > kPreparedRefreshWindowMs) return false;
    const qint64 requiredUntil = nowMs() + remaining + kSourceExpiryMarginMs;
    return expiry <= requiredUntil + kArmedRefreshLeadMs;
}

void PlayerCore::schedulePreparedRefreshTimer()
{
    m_preparedRefreshTimer.stop();
    if (!m_serviceHandoff || m_serviceHandoff->admitting || m_serviceHandoff->refreshing
        || m_preparedRefreshFailed || m_preparedRefreshCount >= kMaxPreparedRefreshes) {
        return;
    }
    const qint64 expiry = preparedSourceExpiryMs();
    if (expiry <= 0) return;
    const qint64 duration = m_backend->duration() > 0 ? m_backend->duration() : m_currentTrack.durationMs;
    if (duration <= 0) return;
    const qint64 remaining = std::max<qint64>(0, duration - m_backend->position());
    const qint64 refreshAt = expiry - remaining - kSourceExpiryMarginMs - kArmedRefreshLeadMs;
    const qint64 delayMs = std::clamp<qint64>(refreshAt - nowMs(), 0, std::numeric_limits<int>::max());
    m_preparedRefreshTimer.start(static_cast<int>(delayMs));
}

void PlayerCore::refreshPreparedSource(bool keepAdmittedHandoff)
{
    const int row = m_preparedNext.index;
    if (!m_mediaResolver || m_preparedRefreshRequest || m_prepareResolveRequest
        || row < 0 || row >= m_queue.size()) {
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

    const quint64 generation = m_prepareNextGeneration;
    if (!m_preparedOpeningKey.isEmpty()) {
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
            || !m_mediaResolver->playbackWaitReason(candidate, *route).isEmpty()) {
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
            const qint64 duration = guard->m_backend->duration() > 0
                ? guard->m_backend->duration() : guard->m_currentTrack.durationMs;
            const qint64 remaining = std::max<qint64>(0, duration - guard->m_backend->position());
            const qint64 requiredUntil = guard->nowMs() + remaining + kSourceExpiryMarginMs;
            const qint64 newExpiry = guard->preparedSourceExpiryMs();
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
            guard->m_preparedOpeningKey = toQStr(info.openingKey);
            guard->m_preparedReadReservation = *reservation;
            guard->m_activeReadReservations.insert(*reservation, toQStr(info.extensionId));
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
    if (!m_currentFirstAudioRendered || !m_mediaResolver || m_preparedOpeningKey.isEmpty()
        || m_stopAfterMode != StopAfterMode::None || m_repeatMode == RepeatMode::One
        || row < 0 || row >= m_queue.size() || m_preparedNext.radioPick || !m_preparedNext.injected.path.isEmpty()
        || m_preparedSourceGeneration != m_prepareNextGeneration || m_preparedLeaseInvalidated
        || !m_preparedContext || *m_preparedContext != decisionContext()) return false;
    const Track &candidate = m_queue.at(row);
    const qint64 duration = m_backend->duration() > 0 ? m_backend->duration() : m_currentTrack.durationMs;
    const qint64 remaining = std::max<qint64>(0, duration - m_backend->position());
    const auto requiredUntil = nowMs() + remaining + kSourceExpiryMarginMs;
    const auto coversBoundary = [requiredUntil](qint64 expiry) { return !expiry || expiry > requiredUntil; };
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
            if (!m_preparedOpeningKey.isEmpty() && m_backend->canArmServiceHandoff()
                && m_stopAfterMode == StopAfterMode::None && m_repeatMode != RepeatMode::One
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
    const auto ready = [guard, generation, attempt, event](bool ok, const QString &problem) {
        if (event) PlaybackTiming::mark(attempt, "durable-start-committed", ok);
        if (!guard) return;
        if (!guard->m_serviceHandoff || guard->m_serviceHandoff->generation != generation) {
            if (event && ok) guard->m_sessionTracker->settleAdmittedStart(*event, PlaybackSessionEvent::EndReason::Replaced);
            return;
        }
        guard->m_serviceHandoff->admitting = false;
        if (ok) guard->m_serviceHandoff->admitted = event;
        if (!ok || !problem.isEmpty()) {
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
    const auto remaining = std::max<qint64>(0, m_backend->duration() - m_backend->position());
    if (m_preparedSource.expiresAtMs && m_preparedSource.expiresAtMs <= nowMs() + remaining + kSourceExpiryMarginMs) return;
    const quint64 generation = m_prepareNextGeneration;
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
    if (m_withdrawnServicePosition || m_activeSource.url.isEmpty()) return;
    if (!m_backend->hasSource()) ++m_startGeneration;
    m_withdrawnServicePosition = seekPosition();
    publishTimebaseSnapshot(*m_withdrawnServicePosition, 0.0);
    m_backend->stop();
}

bool PlayerCore::canOpenServiceSource(const QString &url) const
{
    return m_mediaResolver && m_sessionTracker->hasSession()
        && !m_pendingServiceStart && !m_pendingServiceResume && !m_activeLeaseInvalidated
        && m_queueIndex >= 0 && m_queueIndex < m_queue.size()
        && m_currentTrack.hasServiceSource() && currentOccurrenceId() == m_currentTrack.queueOccurrenceId
        && url == m_activeSource.url && sourceUsable(m_activeSource)
        && sourceMatchesOccurrence(m_activeSource, m_queue.at(m_queueIndex))
        && m_mediaResolver->sourceIsCurrent(m_activeSource);
}

void PlayerCore::recoverServiceSource(qint64 positionMs, bool playing)
{
    if (!m_currentTrack.hasServiceSource() || currentOccurrenceId() != m_currentTrack.queueOccurrenceId
        || !playbackStallReason().isEmpty()) return;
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
        || !playbackStallReason().isEmpty()) {
        return;
    }

    const QString occId = m_currentTrack.queueOccurrenceId;
    const qint64 pos = std::max<qint64>(0, m_backend->resumePosition());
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
    const QString reason = QStringLiteral("Stream connection closed unexpectedly");
    m_sessionTracker->end(PlaybackSessionEvent::EndReason::Error, QStringLiteral("stream_truncated"));
    if (generation != m_startGeneration) return;
    const auto &lease = m_activeSource.lease;
    const PlaybackStall stall{
        m_currentTrack.queueOccurrenceId,
        QStringLiteral("stream_truncated"),
        reason,
        m_activeSource.extensionId.isEmpty() ? lease.extensionId : m_activeSource.extensionId,
        m_activeSource.connectionId.isEmpty() ? lease.connectionId : m_activeSource.connectionId,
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

void PlayerCore::revalidateAndResumeActive(qint64 resumePositionMs, bool playing)
{
    if (!m_mediaResolver || m_queueIndex < 0 || m_queueIndex >= m_queue.size()) return;
    Track track = m_queue.at(m_queueIndex);
    if (!track.hasServiceSource()) return;
    if (!m_sessionTracker->hasSession()) {
        startAt(m_queueIndex, {true, !playing, false, 0, -1, /*preservePlayInstance=*/true},
                false, false, ResolvePurpose::Play);
        return;
    }
    const auto attempt = PlaybackTiming::request();
    const QString connection = m_activeSource.connectionId;
    m_activeResolveExtensionId = !m_activeSource.extensionId.isEmpty()
        ? m_activeSource.extensionId : m_activeSource.lease.extensionId;
    m_activeResolveConnectionId = connection;
    const quint64 generation = ++m_startGeneration;
    m_pendingServiceResume = ServiceResume{resumePositionMs, playing};
    publishTimebaseSnapshot(resumePositionMs, 0.0);
    const auto prevResolve = std::exchange(m_resolveRequest, 0);
    if (prevResolve) m_mediaResolver->cancel(prevResolve);
    releaseActiveLease();
    const QString occurrenceId = track.queueOccurrenceId;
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
                const QString code = !result.ok() && !result.error.code.isEmpty()
                    ? result.error.code : QStringLiteral("lease_unavailable");
                if (code == QStringLiteral("storage_unavailable")) {
                    guard->trackStartSkipped(track, result.error.message.isEmpty()
                        ? QStringLiteral("Extension report storage is unavailable") : result.error.message, {});
                    guard->m_backend->stop();
                    return;
                }
                guard->m_withdrawnServicePosition.reset();
                guard->m_sessionTracker->end(PlaybackSessionEvent::EndReason::Error, code);
                guard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Ended);
                guard->m_backend->stop();
                const bool needsAccount = code == QStringLiteral("needs_sign_in")
                    || code == QStringLiteral("auth_expired") || code == QStringLiteral("choose_account");
                if (needsAccount) {
                    const QString message = result.error.message.isEmpty()
                        ? QStringLiteral("Sign-in required. Open Accounts and activity to connect or sign in.")
                        : result.error.message;
                    guard->m_playbackError = {track.queueOccurrenceId, code, message};
                    guard->playbackStallChanged();
                    guard->trackStartBlocked(message);
                } else {
                    guard->trackStartSkipped(track, result.error.message.isEmpty()
                        ? QStringLiteral("Extension stream lease could not be revalidated")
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
            if (!result.value->local && !result.value->extensionId.isEmpty()) {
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
            guard->m_playInstancePositionMs = std::max<qint64>(0, position);
            if (shouldPlay && !admitResume) {
                if (guard->m_playInstanceHasRenderedAudio || guard->m_currentFirstAudioRendered) {
                    guard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Audible);
                    guard->publishTimebaseSnapshot(std::max<qint64>(0, position), 1.0);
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

void PlayerCore::onLeaseInvalidated(const QString &extensionId, const QString &connectionId,
                                    const QString &leaseId, const QString &reason)
{
    if (extensionId.isEmpty()) return;
    cancelDeeperPrefetch();
    if (m_preparedSource.extensionId == extensionId
        && (connectionId.isEmpty() || connectionId == m_preparedSource.connectionId)
        && (leaseId.isEmpty() || leaseId == m_preparedSource.lease.leaseId))
        disarmServiceHandoff("lease");
    m_backend->purgeServiceOpenings(toStd(extensionId), toStd(connectionId), toStd(leaseId));
    const auto bootRef = m_queueIndex >= 0 && m_queueIndex < m_queue.size()
        ? MediaRef::fromUri(m_queue.at(m_queueIndex).path) : std::nullopt;
    if ((!m_bootSource.extensionId.isEmpty() && m_bootSource.extensionId == extensionId
         && (connectionId.isEmpty() || m_bootSource.connectionId == connectionId)
         && (leaseId.isEmpty() || m_bootSource.lease.leaseId == leaseId))
        || (m_bootResolveRequest && leaseId.isEmpty() && bootRef && bootRef->extensionId == extensionId
            && (connectionId.isEmpty() || m_queue.at(m_queueIndex).extensionConnectionId.isEmpty()
                || m_queue.at(m_queueIndex).extensionConnectionId == connectionId))) releaseBootPrefetch();
    const auto matchesTarget = [&](const QString &targetExt, const QString &targetConn) {
        if (targetExt != extensionId) return false;
        return connectionId.isEmpty() || targetConn.isEmpty() || targetConn == connectionId;
    };
    const auto sourceExt = [](const PlayableSource &src) {
        return !src.extensionId.isEmpty() ? src.extensionId : src.lease.extensionId;
    };
    const auto sourceConn = [](const PlayableSource &src) {
        return !src.connectionId.isEmpty() ? src.connectionId : src.lease.connectionId;
    };

    const bool routeInvalidated = reason == QStringLiteral("extension_disabled")
        || reason == QStringLiteral("signed_out")
        || reason == QStringLiteral("connection_removed")
        || reason == QStringLiteral("connection_replaced");
    if ((routeInvalidated || !leaseId.isEmpty())
        && matchesTarget(m_playbackStall.extensionId, m_playbackStall.connectionId)
        && (leaseId.isEmpty() || leaseId == m_playbackStall.leaseId)) {
        clearPlaybackStall();
    }

    // Check prepared next source first.
    const QString prepExt = sourceExt(m_preparedSource);
    const bool preparedMatchesExt = !prepExt.isEmpty()
        ? matchesTarget(prepExt, sourceConn(m_preparedSource))
        : ((m_prepareResolveRequest != 0 || m_preparedRefreshRequest != 0)
           && matchesTarget(m_preparedResolveExtensionId, m_preparedResolveConnectionId));
    const bool preparedMatchesLease = leaseId.isEmpty()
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
    const QString activeExt = sourceExt(m_activeSource);
    const bool activeMatchesExt = !activeExt.isEmpty()
        ? matchesTarget(activeExt, sourceConn(m_activeSource))
        : ((m_resolveRequest != 0 || m_pendingServiceStart || m_pendingServiceResume)
           && matchesTarget(m_activeResolveExtensionId, m_activeResolveConnectionId));
    const bool activeMatchesLease = leaseId.isEmpty()
        || (m_activeSource.lease.valid() && m_activeSource.lease.leaseId == leaseId);
    if (!activeMatchesExt || !activeMatchesLease) return;
    clearServiceArtworkSource();

    if (reason == QStringLiteral("extension_exited")) {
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
        m_sessionTracker->end(reason == QStringLiteral("extension_disabled")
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
        revalidateAndResumeActive(std::max<qint64>(0, m_backend->position()), true);
    } else {
        withdrawPendingServiceSource();
    }
}

void PlayerCore::resumeCurrentAfterOutputSwitch(int index, qint64 positionMs, bool playing)
{
    if (index < 0 || index >= m_queue.size()) return;
    const Track track = m_queue.at(index);
    if (index != m_queueIndex || m_currentTrack.queueOccurrenceId.isEmpty()
        || track.queueOccurrenceId != m_currentTrack.queueOccurrenceId) {
        playAt(index, false, !playing, false, false);
        return;
    }
    if (track.hasServiceSource()) {
        if (!canOpenServiceSource(m_activeSource.url)) {
            recoverServiceSource(std::max<qint64>(0, positionMs), playing);
            return;
        }
        const quint64 generation = m_startGeneration;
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
        m_playInstancePositionMs = std::max<qint64>(0, positionMs);
        if (playing) {
            if (m_playInstanceHasRenderedAudio) {
                transitionPlayInstanceState(muzaiten::PlayInstanceState::Audible);
                publishTimebaseSnapshot(std::max<qint64>(0, positionMs), 1.0);
            }
        } else {
            transitionPlayInstanceState(muzaiten::PlayInstanceState::Paused);
        }
        prepareNext();
        if (generation == m_startGeneration && currentOccurrenceId() == track.queueOccurrenceId)
            outputSwitchResumed(m_currentTrack, std::max<qint64>(0, positionMs), playing);
        return;
    }
    const QString playbackPath = resolvePath(track);
    if (playbackPath.isEmpty()) {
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
    const quint64 generation = m_startGeneration;
    m_inOutputSwitch = true;
    const auto clearOutputSwitch = muzaiten::native::makeScopeGuard([this] { m_inOutputSwitch = false; });
    m_sessionTracker->beginOutputSwitch(positionMs);
    m_backend->setOutputMode(plan.action == PlaybackStartPlan::Action::NativeDsd
                                 ? PlaybackBackend::OutputMode::NativeDsd
                                 : PlaybackBackend::OutputMode::Normal,
                             toStd(plan.device));
    const QString url = localFileUrl(playbackPath);
    m_activeSource = localSource(url);
    m_backend->setSourceIdentity(toStd(track.path), toStd(url));
    if (playing) m_backend->play(toStd(url));
    else m_backend->loadPaused(toStd(url));
    if (positionMs > 0) m_backend->seek(positionMs);
    m_sessionTracker->finishOutputSwitch(positionMs);
    m_inOutputSwitch = false;
    m_playInstancePositionMs = std::max<qint64>(0, positionMs);
    if (playing) {
        if (m_playInstanceHasRenderedAudio) {
            transitionPlayInstanceState(muzaiten::PlayInstanceState::Audible);
            publishTimebaseSnapshot(std::max<qint64>(0, positionMs), 1.0);
        }
    } else {
        transitionPlayInstanceState(muzaiten::PlayInstanceState::Paused);
    }
    prepareNext();
    if (generation == m_startGeneration && currentOccurrenceId() == track.queueOccurrenceId)
        outputSwitchResumed(m_currentTrack, std::max<qint64>(0, positionMs), playing);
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

QString PlayerCore::resolvePath(const Track &track) const
{
    return m_resolvePath ? m_resolvePath(track) : track.path;
}

bool PlayerCore::acceptTrack(const Track &track) const
{
    if (track.path.isEmpty()) return false;
    if (!m_trackGuard || m_trackGuard(track)) return true;
    muzaiten::native::logWarnf("PlayerCore rejected unadmitted track in Core mode: %s", qPrintable(track.path));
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
        && m_queueIndex >= 0 && m_queueIndex + 1 < m_queue.size()
        && !m_preparedNext.radioPick
        && m_preparedNext.radioDecided;
    if (activeRadioMidQueueHandled) {
        return;
    }
    const bool radioGoverns = m_radioActive
        && (m_shuffleMode != ShuffleMode::Off || m_queueIndex < 0 || m_queueIndex + 1 >= m_queue.size());
    const bool ambientRadioGoverns = m_shuffleMode == ShuffleMode::Radio && m_radioShufflePercent > 0;
    if (m_preparedNext.radioPick || radioGoverns || ambientRadioGoverns) {
        m_preparedContext.reset();
    }
}

void PlayerCore::playAt(int index, bool notifyScrobbler, bool startPaused,
                        bool explicitJump, bool userInitiated, ResolvePurpose purpose, quint64 timingAttempt)
{
    startAt(index, {notifyScrobbler, startPaused, false, timingAttempt}, explicitJump, userInitiated, purpose);
}

void PlayerCore::restoreServicePaused(int index, qint64 positionMs)
{
    startAt(index, {false, true, false, 0, std::max<qint64>(0, positionMs)}, false, false, ResolvePurpose::Play);
}

void PlayerCore::startAt(int index, ServiceStart start, bool explicitJump, bool userInitiated, ResolvePurpose purpose)
{
    if (!start.timingAttempt) start.timingAttempt = PlaybackTiming::request(index >= 0 && index < m_queue.size());
    m_bootPrefetchEligible = false;
    m_pendingStagedStartPath.clear();
    if (index < 0 || index >= m_queue.size()) {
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
    const QString targetOccurrence = m_queue.at(m_queueIndex).queueOccurrenceId;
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

QString PlayerCore::playbackStallReason() const
{
    if (m_playbackStall.reason.isEmpty() || m_playbackStall.occurrenceId != m_currentTrack.queueOccurrenceId
        || m_playbackStall.occurrenceId != currentOccurrenceId()) return {};
    return m_playbackStall.reason;
}

QString PlayerCore::playbackErrorCode() const
{
    if (!playbackStallReason().isEmpty()) {
        return m_playbackStall.code;
    }
    if (m_playbackError.code.isEmpty()) return {};
    if (!m_playbackError.occurrenceId.isEmpty()
        && m_playbackError.occurrenceId != m_currentTrack.queueOccurrenceId
        && m_playbackError.occurrenceId != currentOccurrenceId()) {
        return {};
    }
    return m_playbackError.code;
}

QString PlayerCore::playbackErrorMessage() const
{
    if (const QString stall = playbackStallReason(); !stall.isEmpty()) {
        return stall;
    }
    if (m_playbackError.code.isEmpty()) return {};
    if (!m_playbackError.occurrenceId.isEmpty()
        && m_playbackError.occurrenceId != m_currentTrack.queueOccurrenceId
        && m_playbackError.occurrenceId != currentOccurrenceId()) {
        return {};
    }
    return m_playbackError.message;
}

void PlayerCore::clearPlaybackStall()
{
    const bool hadStall = !m_playbackStall.reason.isEmpty();
    const bool hadError = !m_playbackError.code.isEmpty();
    if (!hadStall && !hadError) return;
    m_playbackStall = {};
    m_playbackError = {};
    playbackStallChanged();
}

void PlayerCore::clearPlaybackError()
{
    if (m_playbackError.code.isEmpty()) return;
    m_playbackError = {};
    playbackStallChanged();
}

QString PlayerCore::currentOccurrenceId() const
{
    return m_queueIndex >= 0 && m_queueIndex < m_queue.size()
        ? m_queue.at(m_queueIndex).queueOccurrenceId : QString{};
}

QString PlayerCore::playNextBoundaryOccurrenceId() const
{
    if (m_queueIndex < 0 || m_queueIndex >= m_queue.size()) {
        return {};
    }
    if (m_playNextInsertIndex <= m_queueIndex + 1 || m_playNextInsertIndex > m_queue.size()) {
        return {};
    }
    return m_queue.at(m_playNextInsertIndex - 1).queueOccurrenceId;
}

int PlayerCore::indexOfOccurrence(const QString &occurrenceId) const
{
    if (occurrenceId.isEmpty()) {
        return -1;
    }
    for (int i = 0; i < m_queue.size(); ++i) {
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
    if (route->status == ServiceRouteResult::Status::Routed && wait.isEmpty()) return false;

    const auto occurrenceId = track.queueOccurrenceId;
    int rowIndex = -1;
    for (int i = 0; i < m_queue.size(); ++i) {
        if (m_queue.at(i).queueOccurrenceId == occurrenceId) {
            rowIndex = i;
            break;
        }
    }
    const bool present = currentOccurrenceId() == occurrenceId && m_currentTrack.queueOccurrenceId != occurrenceId;
    stop();
    if (!wait.isEmpty()) {
        m_routeWait = RouteWait{occurrenceId, rowIndex, start, purpose, explicitJump, userInitiated,
                                kind, endSessionAsSkipped};
    } else {
        trackStartBlocked(route->message);
    }
    if (present && currentOccurrenceId() == occurrenceId) presentTrack(m_queue.at(m_queueIndex));
    return true;
}

void PlayerCore::cancelRouteWaitIfRowMovedOrRemoved()
{
    if (!m_routeWait) return;
    if (m_routeWait->rowIndex < 0 || m_routeWait->rowIndex >= m_queue.size()
        || m_queue.at(m_routeWait->rowIndex).queueOccurrenceId != m_routeWait->occurrenceId) {
        m_routeWait.reset();
    }
}

void PlayerCore::playCurrent(ServiceStart start, ResolvePurpose purpose)
{
    if (!start.timingAttempt) start.timingAttempt = PlaybackTiming::request();
    const auto timingAttempt = start.timingAttempt;
    m_firstAudioAttempt = timingAttempt;
    m_currentFirstAudioRendered = false;
    const Track track = m_queue.at(m_queueIndex);
    if (track.path.isEmpty()) {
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
    if (checked.url.isEmpty() && purpose == ResolvePurpose::Play
        && m_bootOccurrenceId == track.queueOccurrenceId && sourceUsable(m_bootSource)
        && sourceMatchesOccurrence(m_bootSource, track)
        && m_bootSource.requestedRendition == m_qualityPolicy.requested
        && m_mediaResolver && m_mediaResolver->sourceIsCurrent(m_bootSource)
        && m_backend->preparedServiceOpeningUsable(toStd(m_bootSource.url),
            makeServiceStreamInfo(track, m_bootSource, false).openingKey)
        && m_mediaResolver->promoteSource(m_bootSource)) {
        checked = std::exchange(m_bootSource, {});
        releaseBootPrefetch(true);
    } else if (!m_bootOccurrenceId.isEmpty()) {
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
    const bool keepPreparedCache = checked.url.isEmpty()
        && m_preparedOccurrenceId == track.queueOccurrenceId
        && m_preparedSource.representation.mode == StreamRepresentation::Mode::Ranged
        && m_preparedSource.requestedRendition == m_qualityPolicy.requested
        && m_mediaResolver && m_mediaResolver->sourceIsCurrent(m_preparedSource)
        && sourceMatchesOccurrence(m_preparedSource, track);
    releasePreparedLease(!checked.url.isEmpty(), keepPreparedCache);
    if (superseded()) return;
    const auto stopPausedFailure = [&] {
        stop();
        if (currentOccurrenceId() == track.queueOccurrenceId
            && m_currentTrack.queueOccurrenceId != track.queueOccurrenceId) {
            presentTrack(m_queue.at(m_queueIndex));
        }
    };
    const bool keepPausedOnFailure = start.restoredPositionMs >= 0 || start.startPaused || start.stagedStart;
    if (track.hasServiceSource()) {
        if (!m_mediaResolver) {
            transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused,
                                        QStringLiteral("unresolvable"),
                                        QStringLiteral("No media resolver available"));
            trackUnresolvable(track);
            if (keepPausedOnFailure) stopPausedFailure();
            else skipCurrentTrack();
            return;
        }
        const auto preResolveSourceKey = serviceSourceKey(track);
        const bool sourceOpenBeforeResolve = checked.url.isEmpty() && preResolveSourceKey
            && m_sourceBreaker.isOpen(*preResolveSourceKey, monotonicNowMs());
        if (sourceOpenBeforeResolve && !m_startUserInitiated && start.restoredPositionMs < 0) {
            if (m_failureStreakAnchorOccurrenceId.isEmpty()) {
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
        if (!checked.url.isEmpty()) {
            checked.timingAttempt = timingAttempt;
            stopPrevious();
            if (superseded()) return;
            admitResolvedTrack(track, std::move(checked), start, generation);
            return;
        }
        QString routedExtensionId;
        QString routedConnectionId = track.extensionConnectionId;
        QString routedMediaPath = track.path;
        if (const auto route = m_mediaResolver->trackRoute(track)) {
            routedExtensionId = route->extensionId;
            routedConnectionId = m_mediaResolver->routedConnection(*route);
            if (!route->uri.isEmpty()) routedMediaPath = route->uri;
        } else if (const auto ref = MediaRef::fromUri(track.path)) {
            routedExtensionId = ref->extensionId;
        }
        const PlaybackSourceKey resolvedSourceKey{routedExtensionId, routedConnectionId};
        m_activeResolveExtensionId = routedExtensionId;
        m_activeResolveConnectionId = routedConnectionId;
        const PlayerCoreGuard guard{this, m_alive.token()};
        // Dispatch the new resolve before entering synchronous GStreamer teardown.
        // A resolver may reply inline, in which case it owns that teardown.
        const auto dispatching = std::make_shared<bool>(true);
        const auto request = m_mediaResolver->resolve(track, purpose, m_qualityPolicy,
            [guard, resolver, dispatching, stopPrevious, generation, timingAttempt, occurrenceId = track.queueOccurrenceId, track,
             routedConnectionId, routedMediaPath, resolvedSourceKey, halfOpenProbe, start, purpose]
            (Async::Result<PlayableSource> result) {
                const bool inlineReply = std::exchange(*dispatching, false);
                if (!guard || generation != guard->m_startGeneration
                    || guard->currentOccurrenceId() != occurrenceId) {
                    if (result.ok() && result.value->lease.valid() && resolver)
                        resolver->releaseLease(result.value->lease);
                    return;
                }
                if (inlineReply) {
                    stopPrevious();
                    if (generation != guard->m_startGeneration) {
                        if (result.ok() && result.value->lease.valid()) resolver->releaseLease(result.value->lease);
                        return;
                    }
                }
                guard->m_resolveRequest = 0;
                guard->m_activeResolveExtensionId.clear();
                guard->m_activeResolveConnectionId.clear();
                if (!result.ok() || !guard->sourceUsable(*result.value) || !resolver->sourceIsCurrent(*result.value)
                    || !guard->sourceMatchesOccurrence(*result.value, guard->m_queue.at(guard->m_queueIndex))) {
                    PlaybackTiming::mark(timingAttempt, "handle-accepted", false);
                    if (result.ok() && result.value->lease.valid() && resolver)
                        resolver->releaseLease(result.value->lease);
                    const bool effectiveStartPaused = guard->m_pendingServiceStart
                        ? guard->m_pendingServiceStart->startPaused
                        : start.startPaused;
                    const auto presentFailedIfNeeded = [&] {
                        if (guard->currentOccurrenceId() == occurrenceId
                            && guard->m_currentTrack.queueOccurrenceId != occurrenceId) {
                            guard->presentTrack(guard->m_queue.at(guard->m_queueIndex));
                        }
                    };
                    guard->m_pendingServiceStart.reset();
                    const auto &selected = guard->m_queue.at(guard->m_queueIndex);
                    ServiceStart retryStart = start;
                    retryStart.startPaused = effectiveStartPaused;
                    if (guard->blockServiceStart(selected, retryStart, purpose,
                                                 false, guard->m_startUserInitiated,
                                                 start.stagedStart ? RouteWait::Kind::StagedAutoNext
                                                             : RouteWait::Kind::PlayCurrent))
                        return;
                    const QString code = !result.ok() && !result.error.code.isEmpty()
                        ? result.error.code : QStringLiteral("resolve_failed");
                    const QString reason = !result.ok() ? result.error.reason : QString{};
                    const QString message = !result.ok() && !result.error.message.isEmpty()
                        ? result.error.message
                        : QStringLiteral("Extension media is unavailable or its stream handle has expired");
                    if (!result.ok() && result.error.code == QStringLiteral("storage_unavailable")) {
                        if (resolvedSourceKey.valid()) {
                            guard->m_sourceBreaker.recordFailure(
                                resolvedSourceKey, code, reason, message, result.error.retryAfterMs,
                                guard->monotonicNowMs(), halfOpenProbe);
                        }
                        guard->m_failureStreakAnchorOccurrenceId.clear();
                        guard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused, code, message);
                        guard->stop();
                        if (effectiveStartPaused) presentFailedIfNeeded();
                        guard->trackStartSkipped(track, result.error.message.isEmpty()
                            ? QStringLiteral("Extension report storage is unavailable") : result.error.message, {});
                        return;
                    }
                    if (!result.ok() && (result.error.code == QStringLiteral("needs_sign_in")
                                         || result.error.code == QStringLiteral("auth_expired")
                                         || result.error.code == QStringLiteral("choose_account")
                                         || result.error.code == QStringLiteral("extension_disabled"))) {
                        if (resolvedSourceKey.valid()) {
                            guard->m_sourceBreaker.recordFailure(
                                resolvedSourceKey, code, reason, message, result.error.retryAfterMs,
                                guard->monotonicNowMs(), halfOpenProbe);
                        }
                        guard->m_failureStreakAnchorOccurrenceId.clear();
                        guard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused, code, message);
                        guard->stop();
                        if (effectiveStartPaused) presentFailedIfNeeded();
                        guard->m_playbackError = {track.queueOccurrenceId, code, message};
                        guard->playbackStallChanged();
                        guard->trackStartBlocked(message);
                        return;
                    }
                    if (start.restoredPositionMs >= 0) {
                        guard->m_failureStreakAnchorOccurrenceId.clear();
                        guard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused, code, message);
                        guard->stop();
                        presentFailedIfNeeded();
                        guard->trackStartSkipped(track, result.error.message.isEmpty()
                            ? QStringLiteral("Could not restore the service track") : result.error.message, {});
                        return;
                    }
                    if (result.status != Async::Status::Canceled && result.status != Async::Status::Superseded) {
                        guard->m_sessionTracker->recordResolveFailed(track, code, guard->m_qualityPolicy.requested,
                            routedConnectionId, 0, guard->m_startUserInitiated, ++guard->m_playbackSessionGeneration,
                            routedMediaPath);
                        if (resolvedSourceKey.valid()) {
                            if (!halfOpenProbe && guard->m_failureStreakAnchorOccurrenceId.isEmpty()) {
                                guard->m_failureStreakAnchorOccurrenceId = track.queueOccurrenceId;
                            }
                            const auto outcome = guard->m_sourceBreaker.recordFailure(
                                resolvedSourceKey, code, reason, message, result.error.retryAfterMs,
                                guard->monotonicNowMs(), halfOpenProbe);
                            if (halfOpenProbe) {
                                guard->stopForTrippedSource(
                                    resolvedSourceKey, track, code, reason, message, /*preserveExactTrack=*/true);
                                if (effectiveStartPaused) presentFailedIfNeeded();
                                return;
                            }
                            if (outcome.trippedNow || outcome.open) {
                                if (!effectiveStartPaused && guard->hasReachableHealthyTrackFrom(guard->m_queueIndex)) {
                                    guard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused, code, message);
                                    guard->trackStartSkipped(track, message, code);
                                    guard->m_pendingTrippedSourceKey = resolvedSourceKey;
                                    guard->m_pendingTrippedTrack = track;
                                    guard->skipCurrentTrack();
                                    return;
                                }
                                guard->stopForTrippedSource(
                                    resolvedSourceKey, track, code, reason, message,
                                    /*preserveExactTrack=*/effectiveStartPaused);
                                if (effectiveStartPaused) presentFailedIfNeeded();
                                return;
                            }
                        }
                    }
                    guard->transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused, code, message);
                    guard->trackStartSkipped(track, message, result.error.code);
                    if (effectiveStartPaused) {
                        guard->m_failureStreakAnchorOccurrenceId.clear();
                        guard->stop();
                        presentFailedIfNeeded();
                        return;
                    }
                    if (++guard->m_resolutionFailures >= guard->m_queue.size()) {
                        guard->m_failureStreakAnchorOccurrenceId.clear();
                        guard->stop();
                        return;
                    }
                    guard->skipCurrentTrack();
                    return;
                }
                result.value->timingAttempt = timingAttempt;
                ServiceStart effectiveStart = start;
                if (guard->m_pendingServiceStart) {
                    effectiveStart.startPaused = guard->m_pendingServiceStart->startPaused;
                    if (!effectiveStart.startPaused && effectiveStart.stagedStart) {
                        effectiveStart.stagedStart = false;
                        effectiveStart.notifyScrobbler = true;
                    }
                }
                guard->admitResolvedTrack(guard->m_queue.at(guard->m_queueIndex), std::move(*result.value),
                                          effectiveStart, generation);
            }, timingAttempt);
        if (std::exchange(*dispatching, false) && generation == m_startGeneration) {
            m_resolveRequest = request;
            stopPrevious();
        }
        return;
    }
    const QString playbackPath = resolvePath(track);
    if (playbackPath.isEmpty()) {
        transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused,
                                    QStringLiteral("unresolvable"),
                                    QStringLiteral("Track path could not be resolved"));
        trackUnresolvable(track);
        if (keepPausedOnFailure) stopPausedFailure();
        else skipCurrentTrack();
        return;
    }

    if (isDsdTrack(track) && m_skipDsdTakeoverBlock) {
        transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused,
                                    QStringLiteral("dsd-takeover-declined"),
                                    QStringLiteral("DSD device takeover was declined for this queue block"));
        trackStartSkipped(track, QStringLiteral("DSD device takeover was declined for this queue block"), {});
        if (keepPausedOnFailure) stopPausedFailure();
        else skipCurrentTrack();
        return;
    }

    const PlaybackStartPlan plan = m_playbackStartPlanner
        ? m_playbackStartPlanner(track) : PlaybackStartPlan{};
    if (plan.action == PlaybackStartPlan::Action::Skip) {
        transitionPlayInstanceState(muzaiten::PlayInstanceState::Refused,
                                    QStringLiteral("start-skipped"), plan.reason);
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

    startTrack(track, playbackPath, start.notifyScrobbler, start.startPaused, plan, timingAttempt);
}

void PlayerCore::startTrack(Track track, const QString &playbackPath, bool notifyScrobbler,
                            bool startPaused, const PlaybackStartPlan &plan, quint64 timingAttempt)
{
    auto source = localSource(localFileUrl(playbackPath));
    source.timingAttempt = timingAttempt;
    startResolvedTrack(std::move(track), std::move(source),
                       notifyScrobbler, startPaused, plan);
}

void PlayerCore::admitResolvedTrack(Track track, PlayableSource source, ServiceStart start, quint64 generation,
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
                                    start, resume](bool ok, QString problem) {
        PlaybackTiming::mark(source.timingAttempt, "durable-start-committed", ok);
        if (!guard) return;
        const bool sameResolver = guard->m_mediaResolver == resolver;
        const bool current = sameResolver
            && generation == guard->m_startGeneration
            && guard->currentOccurrenceId() == track.queueOccurrenceId;
        if (!current || !ok || !problem.isEmpty() || !guard->sourceUsable(source)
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
                                                              QStringLiteral("lease_unavailable"));
            const QString failCode = !ok ? QStringLiteral("storage_unavailable") : QStringLiteral("lease_unavailable");
            const QString failMsg = !problem.isEmpty() ? problem
                : !ok ? QStringLiteral("Extension report storage is unavailable")
                      : QStringLiteral("Extension stream source is unavailable");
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
        const QString supplierExt = !source.extensionId.isEmpty()
            ? source.extensionId
            : (owner ? owner->extension : QString{});
        if (track.title.isEmpty() && !meta.title.isEmpty()) {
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

    if (track.extensionListingId.isEmpty() && !source.listingId.isEmpty()) {
        track.extensionListingId = source.listingId;
    }
    const bool pinEligibleListing = track.extensionListing && track.extensionListing->accountScoped
        && (track.extensionListing->ownerAccount == QLatin1String("media")
            || track.extensionListing->ownerAccount == ExtensionCatalogue::extensionOwnerAccountToken
            || track.extensionListing->instance.endsWith(QLatin1String("/media/recording/recording")));
    if ((!track.extensionListing && track.extensionListingId.isEmpty()
         && track.extensionConnectionId.isEmpty() && !source.connectionId.isEmpty())
        || (pinEligibleListing && track.extensionConnectionId.isEmpty() && !source.connectionId.isEmpty())) {
        track.extensionConnectionId = source.connectionId;
        result.rowChanged = true;
        if (!pinEligibleListing && source.metadata.likeStatus.isEmpty()) track.extensionLikeStatus.clear();
    }
    if (!source.sourceAttribution.isEmpty()) track.sourceAttribution = source.sourceAttribution;
    if (const auto replyOwner = sourceReplyOwnerKey(source, track);
        !source.artwork.ref.isEmpty() && replyOwner && replyOwner == playerTrackOwnerKey(track, m_mediaResolver)
        && (source.metadata.albumKey.isEmpty() || track.extensionAlbumKey.isEmpty()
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
        if (track.title.isEmpty() && !meta.title.isEmpty()) {
            track.title = meta.title;
            markBackfill();
        }
        if (track.artistName.isEmpty() && !meta.artist.isEmpty()) {
            track.artistName = meta.artist;
            markBackfill();
        }
        if (track.albumTitle.isEmpty() && !meta.album.isEmpty()) {
            track.albumTitle = meta.album;
            markBackfill();
        }
        if (track.albumArtistName.isEmpty() && !meta.albumArtist.isEmpty()) {
            track.albumArtistName = meta.albumArtist;
            markBackfill();
        }
        if (!meta.date.isEmpty()
            && (track.date.isEmpty()
                || (meta.date.size() > track.date.size() && meta.date.startsWith(track.date)))) {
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
        if (!meta.likeStatus.isEmpty() && track.extensionLikeStatus != meta.likeStatus) {
            track.extensionLikeStatus = meta.likeStatus;
            markBackfill();
        }
        if (!meta.albumKey.isEmpty() && track.extensionAlbumKey.isEmpty()) {
            track.extensionAlbumKey = meta.albumKey;
            markBackfill();
        }
        if (!meta.artistKey.isEmpty() && track.extensionArtistKey.isEmpty()) {
            track.extensionArtistKey = meta.artistKey;
            markBackfill();
        }
        if (!meta.isrc.isEmpty() && track.isrc != meta.isrc) {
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
    QVector<int> updatedRows;
    for (int i = 0; i < m_queue.size(); ++i) {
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
            if (!row.extensionListingId.isEmpty() && !source.listingId.isEmpty()
                && row.extensionListingId != source.listingId) {
                continue;
            }
        }
        if (applySourceMetadata(row, source, /*isPlayingRow=*/sameOccurrence).rowChanged) {
            updatedRows.append(i);
        }
    }
    if (!updatedRows.isEmpty()) {
        queueTracksChanged(updatedRows);
    }
    return currentUpdate;
}

void PlayerCore::startResolvedTrack(Track track, PlayableSource source, bool notifyScrobbler,
                                   bool startPaused, const PlaybackStartPlan &plan, bool stagedStart,
                                   const PlaybackSessionEvent *durableStart, qint64 restoredPositionMs)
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
        if (!m_activeSource.extensionId.isEmpty()) {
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
                                    QStringLiteral("dsd-takeover-declined"),
                                    QStringLiteral("DSD device takeover was declined"));
        trackStartSkipped(pending.track, QStringLiteral("DSD device takeover was declined"), {});
        skipCurrentTrack(pending.injectTrack ? pending.track.path : QString());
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
        const QString livePath = resolvePath(pending.track);
        if (livePath.isEmpty()) {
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
        if (m_queueIndex < 0 || m_queueIndex >= m_queue.size()
            || m_queue.at(m_queueIndex).queueOccurrenceId != pending.track.queueOccurrenceId) {
            return;
        }
        const Track liveTrack = m_queue.at(m_queueIndex);
        const QString livePath = resolvePath(liveTrack);
        if (livePath.isEmpty()) {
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
    if (pending.seekOnResolve && pending.resumePositionMs > 0) {
        const quint64 transportRequests = m_backend->transportRequests();
        m_loop->scheduleAfter(std::chrono::milliseconds(250),
                              [this, alive = m_alive.token(), pending, transportRequests]() {
            if (!alive) return;
            if (m_currentTrack.path == pending.track.path
                && m_backend->transportRequests() == transportRequests) {
                seekTo(pending.resumePositionMs);
            }
        });
    }
}

std::optional<PlayerCore::DsdTakeoverRequest> PlayerCore::pendingDsdTakeoverRequest() const
{
    if (!m_pendingDsdTakeover.active) return std::nullopt;
    return DsdTakeoverRequest{m_pendingDsdTakeover.track, m_pendingDsdTakeover.device,
                              m_pendingDsdTakeover.resumePositionMs};
}

bool PlayerCore::setPendingDsdResumePosition(qint64 positionMs, bool seekOnResolve)
{
    if (!m_pendingDsdTakeover.active) return false;
    m_pendingDsdTakeover.resumePositionMs = std::max<qint64>(0, positionMs);
    m_pendingDsdTakeover.seekOnResolve = seekOnResolve;
    return true;
}

void PlayerCore::skipCurrentTrack(const QString &excludePath)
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
    if (!excludePath.isEmpty()) {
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
        const AutoNext target = validatedRadioAutoNext(decideAutoNext());
        if (!target.injected.path.isEmpty()) {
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
        } else if (target.index >= 0 && target.index < m_queue.size()) {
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
                if (!m_shuffleForward.isEmpty()
                    && std::clamp(m_shuffleForward.last(), 0, static_cast<int>(m_queue.size()) - 1) == target.index) {
                    m_shuffleForward.removeLast();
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
                                     /*preserveExactTrack=*/m_failureStreakAnchorOccurrenceId.isEmpty());
                break;
            }
            disarmStopAfter(/*restoreGaplessPreparation=*/false);
            m_pendingStagedStartPath.clear();
            m_backend->stop();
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
    disarmServiceHandoff("skip");
    const auto attempt = PlaybackTiming::request(!m_queue.isEmpty());
    m_routeWait.reset();
    if (m_queue.isEmpty()) {
        return;
    }
    // Shuffle, repeat-all and radio change what "next" means; a manual skip
    // honours the same policy as auto-advance (library shuffle can still
    // pull the track prepared for this boundary, shuffle re-picks the row, and
    // radio extends past the queue end). Repeat-one is intentionally excluded:
    // an explicit Next moves on rather than re-looping the current track.
    if (m_shuffleMode != ShuffleMode::Off || m_repeatMode == RepeatMode::All || m_radioActive) {
        const AutoNext target = boundaryAutoNext();
        if (target.index >= 0 || !target.injected.path.isEmpty()) {
            applyAutoNext(target, /*userInitiated=*/true, ResolvePurpose::Play,
                          /*endSessionAsSkipped=*/true, attempt);
            return;
        }
        // Shuffle cycle exhausted with no repeat: nothing left to advance to.
        return;
    }
    if (m_queueIndex + 1 < m_queue.size()) {
        const int nextIndex = m_queueIndex + 1;
        if (blockServiceStart(m_queue.at(nextIndex), {true, false, false, attempt}, ResolvePurpose::Play,
                              false, true, RouteWait::Kind::NextLinear))
            return;
        m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
        playAt(nextIndex, true, false, false, true, ResolvePurpose::Play, attempt);
    }
}

void PlayerCore::previous()
{
    disarmServiceHandoff("skip");
    const auto attempt = PlaybackTiming::request(!m_queue.isEmpty());
    m_routeWait.reset();
    if (m_queue.isEmpty()) {
        return;
    }
    if (m_shuffleMode != ShuffleMode::Off && !m_shuffleHistory.isEmpty()) {
        const int previousIndex = std::clamp(m_shuffleHistory.last(), 0, static_cast<int>(m_queue.size()) - 1);
        if (blockServiceStart(m_queue.at(previousIndex), {true, false, false, attempt}, ResolvePurpose::Play,
                              false, true, RouteWait::Kind::PreviousShuffle))
            return;
        m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
        aboutToNavigateWithoutRejecting();
        m_shuffleHistory.removeLast();
        // Remember the row we're leaving so a subsequent Next/auto-advance replays
        // it forward (linear retrace) instead of re-rolling a fresh shuffle pick.
        if (m_queueIndex >= 0 && m_queueIndex < m_queue.size()) {
            m_shuffleForward.push_back(m_queueIndex);
        }
        playShuffleJump(previousIndex, attempt);
        return;
    }
    // Stepping back must not leave the old boundary behind: the play-next
    // region is [queueIndex+1, insertIndex), so a stale insertIndex from the
    // row we're leaving would spuriously badge that row as "play next".
    // Collapse it exactly like playShuffleJump does for the retrace path.
    const int index = std::max(0, m_queueIndex - 1);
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
    if (m_backend->state() == PlaybackBackend::State::Error) {
        if (m_queueIndex >= 0 && m_queueIndex < m_queue.size()) {
            playAt(m_queueIndex);
        }
        return;
    }
    if (!m_backend->hasSource()) {
        play();
        return;
    }

    if (m_resumeAfterAdmission.value_or(false)) {
        pause();
        return;
    }

    // Buffering holds an intent to play (the output may be waiting to come
    // back), so it toggles to a pause like audible playback does.
    if (m_backend->state() == PlaybackBackend::State::Playing
        || m_backend->state() == PlaybackBackend::State::Buffering) {
        pause();
    } else {
        play();
    }
}

void PlayerCore::consumePendingStagedStart()
{
    if (m_pendingStagedStartPath.isEmpty() || m_pendingStagedStartPath != m_currentTrack.path) {
        return;
    }
    m_pendingStagedStartPath.clear();
    currentTrackChanged(m_currentTrack, /*notifyScrobbler=*/true);
}

bool PlayerCore::needsResumeAdmission() const
{
    return m_mediaResolver && m_currentTrack.hasServiceSource() && m_sessionTracker->hasSession()
        && m_sessionTracker->currentSessionId().isEmpty() && m_mediaResolver->requiresPlaybackAdmission(m_currentTrack);
}

void PlayerCore::pause()
{
    if (m_resumeAfterAdmission) m_resumeAfterAdmission = false;
    if (m_pendingServiceResume) m_pendingServiceResume->playing = false;
    if (m_pendingServiceStart) m_pendingServiceStart->startPaused = true;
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
    m_backend->resume();
}

void PlayerCore::play()
{
    if (m_resumeAfterAdmission && m_sessionTracker->isAdmitting()) {
        m_resumeAfterAdmission = true;
        return;
    }
    m_routeWait.reset();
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
        if (m_queueIndex >= 0 && m_queueIndex < m_queue.size()) {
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
                    const quint64 generation = m_startGeneration;
                    const QString occurrenceId = m_currentTrack.queueOccurrenceId;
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
    if (!m_queue.isEmpty()) {
        playAt(m_queueIndex >= 0 ? m_queueIndex : 0);
    }
}

void PlayerCore::stop()
{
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
}

PlayerCore::StopAfterStatus PlayerCore::stopAfterStatus() const
{
    StopAfterStatus status;
    status.mode = m_stopAfterMode;
    if (m_stopAfterMode == StopAfterMode::Deadline) {
        status.remainingMs = std::max<qint64>(0, m_stopAfterDeadline.remainingTimeMs());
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

void PlayerCore::cancelStopAfter()
{
    disarmStopAfter(/*restoreGaplessPreparation=*/false);
    m_backend->stabilizeGaplessHandoff();
    prepareNext();
}

qint64 PlayerCore::seekPosition() const
{
    return m_withdrawnServicePosition.value_or(std::max<qint64>(0, m_backend->resumePosition()));
}

void PlayerCore::seekRelative(qint64 offsetMs)
{
    const qint64 duration = std::max<qint64>(0, m_backend->duration());
    const qint64 requested = seekPosition() + offsetMs;
    seekTo(duration > 0 ? std::clamp<qint64>(requested, 0, duration) : std::max<qint64>(0, requested));
}

void PlayerCore::seekTo(qint64 positionMs)
{
    disarmServiceHandoff("seek");
    positionMs = std::max<qint64>(0, positionMs);
    const qint64 serviceDuration = m_currentTrack.hasServiceSource()
        ? std::max(m_currentTrack.durationMs, m_activeSource.metadata.durationMs)
        : 0;
    const qint64 duration = m_currentTrack.hasServiceSource()
        ? (serviceDuration > 0 ? std::max<qint64>(m_backend->duration(), serviceDuration) : 0)
        : std::max<qint64>(m_backend->duration(), m_currentTrack.durationMs);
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
        positionMs = std::max<qint64>(0, duration - 250);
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
    if (duration > 0 && positionMs >= std::max<qint64>(0, duration - 10000)) prepareNext();
}

void PlayerCore::setVolume(double volume0To1)
{
    m_volume = std::clamp(volume0To1, 0.0, 1.0);
    m_backend->setVolume(m_volume);
    volumeChanged(m_volume);
}

void PlayerCore::appendAndPlay(const Track &track, const QString &actorId, int insertRow, quint64 timingAttempt)
{
    if (!acceptTrack(track)) {
        if (timingAttempt) PlaybackTiming::mark(timingAttempt, "play-rejected", false);
        return;
    }
    m_routeWait.reset();

    for (int index = 0; index < m_queue.size(); ++index) {
        auto &queued = m_queue[index];
        if (queued.path != track.path) continue;
        if (track.localFile) {
            if (!queued.localFile || queued.localFile->id != track.localFile->id) continue;
            if (queued.localCatalogue && track.localCatalogue
                && queued.selectionKey() != track.selectionKey()) continue;
            if (!track.localCatalogue && !queued.queueOccurrenceBody.isEmpty()
                && (queued.localFile != track.localFile || resolvePath(queued) != track.path)) continue;
            if (queued.queueOccurrenceBody.isEmpty() && queued.localFile != track.localFile) {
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

    if (insertRow >= 0 && insertRow < m_queue.size()) {
        insertTracksAt(insertRow, {track}, actorId);
        playAt(insertRow, true, false, /*explicitJump=*/true, true, ResolvePurpose::Play, timingAttempt);
        return;
    }

    const QString prevAnchor = m_queue.isEmpty() ? QString{} : m_queue.last().queueOccurrenceId;
    const QString playNextBefore = playNextBoundaryOccurrenceId();
    cancelPendingInjectedServiceStart();
    aboutToAddTracks(QVector<Track>{track});
    const Track added = queueOccurrence(track, m_queue);
    m_queue.push_back(added);
    const quint64 seq = nextQueueOpSeq();
    const QStringList touchedIds{added.queueOccurrenceId};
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
        recordQueueHistory(actorId, QStringLiteral("append"), touchedIds);
    }
    m_queueRevision->advance();
    queueChanged();
    playAt(static_cast<int>(m_queue.size() - 1), true, false, /*explicitJump=*/true, true, ResolvePurpose::Play, timingAttempt);
}

void PlayerCore::playTracksNext(const QVector<Track> &tracks, const QString &actorId)
{
    QVector<Track> accepted;
    accepted.reserve(tracks.size());
    for (const Track &track : tracks) {
        if (acceptTrack(track)) accepted.push_back(track);
    }
    if (accepted.isEmpty()) {
        return;
    }
    cancelPendingInjectedServiceStart();
    m_backend->stabilizeGaplessHandoff();
    aboutToAddTracks(accepted);

    QVector<QString> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);
    const QString playNextBefore = playNextBoundaryOccurrenceId();

    if (m_queueIndex < 0 || m_queue.isEmpty()) {
        const QString prevAnchor = m_queue.isEmpty() ? QString{} : m_queue.last().queueOccurrenceId;
        const int start = static_cast<int>(m_queue.size());
        QVector<Track> insertedTracks;
        QStringList ids;
        insertedTracks.reserve(accepted.size());
        for (const Track &track : accepted) {
            const Track occ = queueOccurrence(track, m_queue);
            m_queue.push_back(occ);
            insertedTracks.push_back(occ);
            ids.push_back(occ.queueOccurrenceId);
        }
        const quint64 seq = nextQueueOpSeq();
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
            recordQueueHistory(actorId, QStringLiteral("play-next"), ids);
        }
        playNextAdded(ids);
        m_queueRevision->advance();
        if (m_queueIndex < 0 && start < m_queue.size()) {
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
    if (insertAt <= m_queueIndex || insertAt > m_queue.size()) {
        insertAt = m_queueIndex + 1;
    }
    const QString prevAnchor = insertAt > 0 ? m_queue.at(insertAt - 1).queueOccurrenceId : QString{};
    const QString nextAnchor = insertAt < m_queue.size() ? m_queue.at(insertAt).queueOccurrenceId : QString{};

    int inserted = 0;
    QVector<Track> insertedTracks;
    QStringList ids;
    insertedTracks.reserve(accepted.size());
    for (const Track &track : accepted) {
        const Track occ = queueOccurrence(track, m_queue);
        m_queue.insert(insertAt + inserted, occ);
        insertedTracks.push_back(occ);
        ids.push_back(occ.queueOccurrenceId);
        ++inserted;
    }

    m_playNextInsertIndex = insertAt + inserted;
    const quint64 seq = nextQueueOpSeq();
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
        recordQueueHistory(actorId, QStringLiteral("play-next"), ids);
    }
    playNextAdded(ids);
    cancelRouteWaitIfRowMovedOrRemoved();
    remapShuffleStateByOccurrence(oldOrder);
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
}

void PlayerCore::appendTracks(const QVector<Track> &tracks, const QString &actorId)
{
    QVector<Track> accepted;
    accepted.reserve(tracks.size());
    for (const Track &track : tracks) {
        if (acceptTrack(track)) accepted.push_back(track);
    }
    if (accepted.isEmpty()) {
        return;
    }
    cancelPendingInjectedServiceStart();
    // Keep an armed in-queue successor across a tail append, and publish
    // a successor already claimed by the pipeline before editing the queue.
    if (m_preparedOccurrenceId.isEmpty() || m_queueIndex < 0) {
        m_backend->stabilizeGaplessHandoff();
    } else {
        m_backend->commitClaimedServiceHandoff();
    }
    aboutToAddTracks(accepted);
    const QString prevAnchor = m_queue.isEmpty() ? QString{} : m_queue.last().queueOccurrenceId;
    const QString playNextBefore = playNextBoundaryOccurrenceId();
    QVector<Track> insertedTracks;
    QStringList ids;
    insertedTracks.reserve(accepted.size());
    for (const Track &track : accepted) {
        const Track occ = queueOccurrence(track, m_queue);
        m_queue.push_back(occ);
        insertedTracks.push_back(occ);
        ids.push_back(occ.queueOccurrenceId);
    }
    collapsePlayNextIfStale();
    const quint64 seq = nextQueueOpSeq();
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
        recordQueueHistory(actorId, QStringLiteral("append"), ids);
    }
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
}

void PlayerCore::restoreEnqueuedTracks(const QVector<std::pair<qsizetype, Track>> &placements)
{
    cancelPendingInjectedServiceStart();
    m_backend->stabilizeGaplessHandoff();
    QVector<QString> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);
    for (const auto &[place, track] : placements) {
        if (!acceptTrack(track)) continue;
        const auto index = std::clamp(place, qsizetype{0}, m_queue.size());
        m_queue.insert(index, track);
        if (index <= m_queueIndex) ++m_queueIndex;
        if (index < m_playNextInsertIndex) ++m_playNextInsertIndex;
    }
    cancelRouteWaitIfRowMovedOrRemoved();
    remapShuffleStateByOccurrence(oldOrder);
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
}

void PlayerCore::injectTracks(const QVector<Track> &tracks)
{
    // Runtime-internal injections append at the tail and never push undo entries.
    const bool mayChangeSuccessor = m_preparedOccurrenceId.isEmpty() || m_queueIndex < 0;
    if (mayChangeSuccessor) {
        m_backend->stabilizeGaplessHandoff();
    }
    QStringList ids;
    for (const Track &track : tracks) {
        if (!acceptTrack(track)) {
            continue;
        }
        const Track occ = queueOccurrence(track, m_queue);
        aboutToInjectLibraryTrack(occ);
        m_queue.push_back(occ);
        m_runtimeInjectedOccurrences.insert(occ.queueOccurrenceId);
        ids.append(occ.queueOccurrenceId);
    }
    if (ids.isEmpty()) {
        return;
    }
    cancelPendingInjectedServiceStart();
    collapsePlayNextIfStale();
    m_queueRevision->advance();
    prepareNext();
    recommendationsAdded(ids);
    queueChanged();
}

QStringList PlayerCore::insertContinuationTracksAt(int destinationRow, const QVector<Track> &tracks)
{
    QVector<Track> accepted;
    accepted.reserve(tracks.size());
    for (const Track &track : tracks) {
        if (acceptTrack(track)) accepted.push_back(track);
    }
    if (accepted.isEmpty()) {
        return {};
    }
    cancelPendingInjectedServiceStart();
    const int insertAt = std::clamp(destinationRow, 0, static_cast<int>(m_queue.size()));
    const bool touchesActiveOrSuccessor = m_preparedOccurrenceId.isEmpty()
        || m_queueIndex < 0
        || insertAt <= m_queueIndex + 1
        || (m_preparedNext.index >= 0 && insertAt <= m_preparedNext.index);
    if (touchesActiveOrSuccessor) {
        m_backend->stabilizeGaplessHandoff();
    } else {
        m_backend->commitClaimedServiceHandoff();
    }

    QVector<QString> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);

    const int oldQueueIndex = m_queueIndex;
    const int oldPlayNextInsertIndex = m_playNextInsertIndex;
    int inserted = 0;
    QStringList ids;
    ids.reserve(accepted.size());
    for (const Track &track : accepted) {
        const Track occ = queueOccurrence(track, m_queue);
        m_queue.insert(insertAt + inserted, occ);
        m_runtimeInjectedOccurrences.insert(occ.queueOccurrenceId);
        ids.push_back(occ.queueOccurrenceId);
        ++inserted;
    }
    if (oldQueueIndex >= insertAt) {
        m_queueIndex = oldQueueIndex + inserted;
    }
    if (oldPlayNextInsertIndex > oldQueueIndex && oldPlayNextInsertIndex > insertAt) {
        m_playNextInsertIndex = oldPlayNextInsertIndex + inserted;
    } else if (oldQueueIndex >= insertAt && oldPlayNextInsertIndex == oldQueueIndex + 1) {
        m_playNextInsertIndex = m_queueIndex + 1;
    }
    collapsePlayNextIfStale();
    cancelRouteWaitIfRowMovedOrRemoved();
    remapShuffleStateByOccurrence(oldOrder);
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
    playNextRangeChanged();
    return ids;
}

void PlayerCore::insertTracksAt(int destinationRow, const QVector<Track> &tracks, const QString &actorId)
{
    QVector<Track> accepted;
    accepted.reserve(tracks.size());
    for (const Track &track : tracks) {
        if (acceptTrack(track)) accepted.push_back(track);
    }
    if (accepted.isEmpty()) {
        return;
    }
    cancelPendingInjectedServiceStart();
    const int clampedDest = std::clamp(destinationRow, 0, static_cast<int>(m_queue.size()));
    const bool touchesActiveOrSuccessor = m_preparedOccurrenceId.isEmpty()
        || m_queueIndex < 0
        || clampedDest <= m_queueIndex + 1
        || (m_preparedNext.index >= 0 && clampedDest <= m_preparedNext.index);
    if (touchesActiveOrSuccessor) {
        m_backend->stabilizeGaplessHandoff();
    } else {
        m_backend->commitClaimedServiceHandoff();
    }
    aboutToAddTracks(accepted);

    QVector<QString> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);
    const QString playNextBefore = playNextBoundaryOccurrenceId();

    const int insertAt = std::clamp(destinationRow, 0, static_cast<int>(m_queue.size()));
    const QString prevAnchor = insertAt > 0 ? m_queue.at(insertAt - 1).queueOccurrenceId : QString{};
    const QString nextAnchor = insertAt < m_queue.size() ? m_queue.at(insertAt).queueOccurrenceId : QString{};
    const int oldQueueIndex = m_queueIndex;
    const int oldPlayNextInsertIndex = m_playNextInsertIndex;
    int inserted = 0;
    QVector<Track> insertedTracks;
    QStringList ids;
    insertedTracks.reserve(accepted.size());
    for (const Track &track : accepted) {
        const Track occ = queueOccurrence(track, m_queue);
        m_queue.insert(insertAt + inserted, occ);
        insertedTracks.push_back(occ);
        ids.push_back(occ.queueOccurrenceId);
        ++inserted;
    }
    if (oldQueueIndex >= insertAt) {
        m_queueIndex = oldQueueIndex + inserted;
    }
    if (oldPlayNextInsertIndex > oldQueueIndex && oldPlayNextInsertIndex > insertAt) {
        m_playNextInsertIndex = oldPlayNextInsertIndex + inserted;
    } else if (oldQueueIndex >= insertAt && oldPlayNextInsertIndex == oldQueueIndex + 1) {
        m_playNextInsertIndex = m_queueIndex + 1;
    }
    collapsePlayNextIfStale();
    const quint64 seq = nextQueueOpSeq();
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
        recordQueueHistory(actorId, QStringLiteral("insert"), ids);
    }
    cancelRouteWaitIfRowMovedOrRemoved();
    remapShuffleStateByOccurrence(oldOrder);
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
    playNextRangeChanged();
}

void PlayerCore::moveRows(const QVector<int> &rows, int destinationRow, const QString &actorId)
{
    if (rows.isEmpty() || m_queue.isEmpty()) {
        return;
    }

    QVector<int> sortedRows = rows;
    std::sort(sortedRows.begin(), sortedRows.end());
    sortedRows.erase(std::unique(sortedRows.begin(), sortedRows.end()), sortedRows.end());
    sortedRows.erase(std::remove_if(sortedRows.begin(), sortedRows.end(), [this](int row) {
                         return row < 0 || row >= m_queue.size();
                     }),
                     sortedRows.end());
    if (sortedRows.isEmpty()) {
        return;
    }
    // Allow dropping anywhere, including above the current track: newQueueIndex
    // below tracks where the playing track lands, so playback stays correct.
    destinationRow = std::clamp(destinationRow, 0, static_cast<int>(m_queue.size()));
    const int minProtected = std::max(m_queueIndex, m_preparedNext.index);
    const bool tailOnlyReorder = !m_preparedOccurrenceId.isEmpty()
        && m_queueIndex >= 0
        && minProtected >= 0
        && destinationRow > minProtected + 1
        && sortedRows.first() > minProtected;
    if (!tailOnlyReorder) {
        m_backend->stabilizeGaplessHandoff();
        // Re-validate indices if stabilizeGaplessHandoff committed a gapless advance.
        sortedRows.erase(std::remove_if(sortedRows.begin(), sortedRows.end(), [this](int row) {
                             return row < 0 || row >= m_queue.size();
                         }),
                         sortedRows.end());
        if (sortedRows.isEmpty()) {
            return;
        }
        destinationRow = std::clamp(destinationRow, 0, static_cast<int>(m_queue.size()));
    }

    QSet<int> movedSet;
    movedSet.reserve(sortedRows.size());
    for (int row : sortedRows) movedSet.insert(row);

    QVector<QString> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);
    const QString playNextBefore = playNextBoundaryOccurrenceId();

    QVector<Track> moving;
    moving.reserve(sortedRows.size());
    int removedBeforeDestination = 0;
    for (int row : sortedRows) {
        moving.push_back(m_queue.at(row));
        if (row < destinationRow) {
            ++removedBeforeDestination;
        }
    }
    const int adjustedDestination = destinationRow - removedBeforeDestination;

    QVector<Track> remaining;
    remaining.reserve(m_queue.size() - moving.size());
    int removeCursor = 0;
    for (int row = 0; row < m_queue.size(); ++row) {
        if (removeCursor < sortedRows.size() && sortedRows.at(removeCursor) == row) {
            ++removeCursor;
            continue;
        }
        remaining.push_back(m_queue.at(row));
    }

    QVector<Track> reordered = remaining;
    for (int offset = 0; offset < moving.size(); ++offset) {
        reordered.insert(adjustedDestination + offset, moving.at(offset));
    }
    bool orderChanged = reordered.size() != m_queue.size();
    for (int i = 0; !orderChanged && i < reordered.size(); ++i) {
        if (reordered.at(i).queueOccurrenceId != m_queue.at(i).queueOccurrenceId
            || reordered.at(i).path != m_queue.at(i).path) {
            orderChanged = true;
        }
    }
    if (!orderChanged) {
        return;
    }

    QVector<QueueUndoOp::MovedOccurrence> movedUndoItems;
    movedUndoItems.reserve(sortedRows.size());
    QStringList movedIds;
    for (int row : sortedRows) {
        QString prevSurviving;
        for (int p = row - 1; p >= 0; --p) {
            if (!movedSet.contains(p)) { prevSurviving = m_queue.at(p).queueOccurrenceId; break; }
        }
        QString nextSurviving;
        for (int n = row + 1; n < m_queue.size(); ++n) {
            if (!movedSet.contains(n)) { nextSurviving = m_queue.at(n).queueOccurrenceId; break; }
        }
        const QString prevOriginal = row > 0 ? m_queue.at(row - 1).queueOccurrenceId : QString{};
        const QString occId = m_queue.at(row).queueOccurrenceId;
        movedUndoItems.push_back({occId, prevOriginal, prevSurviving, nextSurviving});
        movedIds.push_back(occId);
    }
    const bool newBeforeStart = adjustedDestination == 0;
    const QString newAfterAnchor = adjustedDestination > 0
        ? remaining.at(adjustedDestination - 1).queueOccurrenceId
        : QString{};

    m_queue = std::move(reordered);

    int newQueueIndex = -1;
    if (m_queueIndex >= 0) {
        const auto movedCurrent = std::find(sortedRows.cbegin(), sortedRows.cend(), m_queueIndex);
        if (movedCurrent != sortedRows.cend()) {
            newQueueIndex = adjustedDestination + static_cast<int>(std::distance(sortedRows.cbegin(), movedCurrent));
        } else {
            const int removedBeforeCurrent = static_cast<int>(std::count_if(sortedRows.cbegin(), sortedRows.cend(), [this](int row) {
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
    const quint64 seq = nextQueueOpSeq();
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
        recordQueueHistory(actorId, QStringLiteral("move"), movedIds);
    }
    cancelPendingInjectedServiceStart();
    cancelRouteWaitIfRowMovedOrRemoved();
    remapShuffleStateByOccurrence(oldOrder);
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
}

void PlayerCore::removeRows(const QVector<int> &rows, const QString &actorId)
{
    if (rows.isEmpty() || m_queue.isEmpty()) {
        return;
    }
    m_backend->stabilizeGaplessHandoff();

    // Capture playback state before mutating: if the current track is among the
    // removed rows we advance the backend onto its successor instead of leaving
    // the (now-removed) audio playing. Only attribute playback when the removed
    // row actually owns active playback, never from a stale prior-queue source.
    const bool hadActiveCurrent = hasActivePlayback();
    const bool wasPlaying = hadActiveCurrent && m_backend->state() == PlaybackBackend::State::Playing;
    const bool hadSource = hadActiveCurrent && m_backend->hasSource();

    QVector<int> sortedRows = rows;
    std::sort(sortedRows.begin(), sortedRows.end());
    sortedRows.erase(std::unique(sortedRows.begin(), sortedRows.end()), sortedRows.end());
    sortedRows.erase(std::remove_if(sortedRows.begin(), sortedRows.end(), [this](int row) {
                         return row < 0 || row >= m_queue.size();
                     }),
                     sortedRows.end());
    if (sortedRows.isEmpty()) {
        return;
    }

    QSet<int> removedSet;
    removedSet.reserve(sortedRows.size());
    for (int row : sortedRows) removedSet.insert(row);

    QVector<QString> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);
    const QString playNextBefore = playNextBoundaryOccurrenceId();

    QVector<QueueUndoOp::AnchoredTrack> removedUndoItems;
    removedUndoItems.reserve(sortedRows.size());
    QStringList removedIds;
    for (int row : sortedRows) {
        QString prevSurviving;
        for (int p = row - 1; p >= 0; --p) {
            if (!removedSet.contains(p)) { prevSurviving = m_queue.at(p).queueOccurrenceId; break; }
        }
        QString nextSurviving;
        for (int n = row + 1; n < m_queue.size(); ++n) {
            if (!removedSet.contains(n)) { nextSurviving = m_queue.at(n).queueOccurrenceId; break; }
        }
        const QString prevOriginal = row > 0 ? m_queue.at(row - 1).queueOccurrenceId : QString{};
        removedUndoItems.push_back({m_queue.at(row), prevOriginal, prevSurviving, nextSurviving, row == m_queueIndex});
        removedIds.push_back(m_queue.at(row).queueOccurrenceId);
    }

    // The play-next region is [m_queueIndex+1, m_playNextInsertIndex). Removing
    // rows shifts its end left by the number of removed rows that sat before it,
    // preserving the order/size of the surviving play-next tracks (instead of
    // collapsing the region). It only empties when every play-next track is gone.
    const int oldPlayNextInsertIndex = m_playNextInsertIndex;
    QVector<Track> remaining;
    remaining.reserve(m_queue.size());
    int newQueueIndex = -1;
    int removedBeforeCurrent = 0;
    int removedBeforePlayNextEnd = 0;
    bool removedCurrent = false;
    int removeCursor = 0;
    for (int row = 0; row < m_queue.size(); ++row) {
        const bool remove = removeCursor < sortedRows.size() && sortedRows.at(removeCursor) == row;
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
    } else if (!remaining.isEmpty()) {
        newQueueIndex = std::min(m_queueIndex - removedBeforeCurrent, static_cast<int>(remaining.size()) - 1);
    }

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
    const quint64 seq = nextQueueOpSeq();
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
        recordQueueHistory(actorId, QStringLiteral("remove"), removedIds);
    }
    cancelPendingInjectedServiceStart();
    cancelRouteWaitIfRowMovedOrRemoved();
    remapShuffleStateByOccurrence(oldOrder);
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
    if (m_queueIndex >= 0 && m_queueIndex < m_queue.size()) {
        if (removedCurrent) {
            // The track playing/loaded was removed; m_queueIndex now points at the
            // one that shifted into its slot — the next in queue order (even under
            // shuffle, since this is a direct advance, not an auto-next decision).
            // Match the prior transport state: keep playing, or stay paused on the
            // new track so the backend's source doesn't lag behind the queue.
            currentIndexChanged(m_queueIndex, /*userInitiated=*/false);
            if (wasPlaying) {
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

void PlayerCore::clearKeepingCurrent(const QString &actorId)
{
    m_backend->stabilizeGaplessHandoff();
    const bool keepCurrent = m_queueIndex >= 0 && m_queueIndex < m_queue.size();
    if (!keepCurrent) {
        clearAll(actorId);
        return;
    }
    const QString playNextBefore = playNextBoundaryOccurrenceId();
    QVector<QueueUndoOp::AnchoredTrack> removedUndoItems;
    QStringList removedIds;
    if (m_queue.size() > 1) {
        const QString currentOcc = m_queue.at(m_queueIndex).queueOccurrenceId;
        for (int row = 0; row < m_queue.size(); ++row) {
            if (row == m_queueIndex) continue;
            const QString prevOriginal = row > 0 ? m_queue.at(row - 1).queueOccurrenceId : QString{};
            const QString prevSurviving = row > m_queueIndex ? currentOcc : QString{};
            const QString nextSurviving = row < m_queueIndex ? currentOcc : QString{};
            removedUndoItems.push_back({m_queue.at(row), prevOriginal, prevSurviving, nextSurviving, false});
            removedIds.push_back(m_queue.at(row).queueOccurrenceId);
        }
    }
    const Track current = m_queue.at(m_queueIndex);
    const bool preservePendingStagedStart = m_backend->hasSource()
        && !m_pendingStagedStartPath.isEmpty()
        && m_pendingStagedStartPath == m_currentTrack.path
        && m_currentTrack.queueOccurrenceId == current.queueOccurrenceId;
    if (!preservePendingStagedStart) {
        m_pendingStagedStartPath.clear();
    }
    m_queue.clear();
    m_queue.push_back(current);
    m_queueIndex = 0;
    m_playNextInsertIndex = 1;
    if (!removedUndoItems.isEmpty()) {
        const quint64 seq = nextQueueOpSeq();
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
            recordQueueHistory(actorId, QStringLiteral("clear-keeping-current"), removedIds);
        }
    }
    m_routeWait.reset();
    cancelPendingInjectedServiceStart();
    resetShuffleState();
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
    if (m_currentTrack.queueOccurrenceId != current.queueOccurrenceId) {
        presentTrack(current);
    }
}

void PlayerCore::clearAll(const QString &actorId)
{
    const QVector<Track> beforeQueue = m_queue;
    const QString beforeCurOcc = currentOccurrenceId();
    const int beforeCurIndex = m_queueIndex;
    const QString playNextBefore = playNextBoundaryOccurrenceId();
    m_failureStreakAnchorOccurrenceId.clear();
    m_pendingTrippedSourceKey.reset();
    QStringList removedIds;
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
    if (!beforeQueue.isEmpty()) {
        const quint64 seq = nextQueueOpSeq();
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
            recordQueueHistory(actorId, QStringLiteral("clear-all"), removedIds);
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

int PlayerCore::deduplicateQueue(const QString &actorId)
{
    if (m_queue.size() <= 1) {
        return 0;
    }
    m_backend->stabilizeGaplessHandoff();

    QHash<QString, int> keeperForKey;
    keeperForKey.reserve(m_queue.size());
    if (m_queueIndex >= 0 && m_queueIndex < m_queue.size()) {
        keeperForKey.insert(canonicalTrackKey(m_queue.at(m_queueIndex), m_mediaResolver), m_queueIndex);
    }
    for (int row = 0; row < m_queue.size(); ++row) {
        const QString key = canonicalTrackKey(m_queue.at(row), m_mediaResolver);
        if (!keeperForKey.contains(key)) {
            keeperForKey.insert(key, row);
        }
    }

    QVector<int> duplicateRows;
    for (int row = 0; row < m_queue.size(); ++row) {
        const QString key = canonicalTrackKey(m_queue.at(row), m_mediaResolver);
        if (keeperForKey.value(key, row) != row) {
            duplicateRows.push_back(row);
        }
    }
    if (duplicateRows.isEmpty()) {
        return 0;
    }
    removeRows(duplicateRows, actorId);
    return static_cast<int>(duplicateRows.size());
}

QString PlayerCore::normalizeActorId(const QString &actorId)
{
    return actorId.isEmpty() ? defaultActorId() : actorId;
}

quint64 PlayerCore::topOccurrenceTouchSeq(const QString &occurrenceId) const
{
    if (occurrenceId.isEmpty()) {
        return 0;
    }
    const auto it = m_occurrenceTouchStacks.constFind(occurrenceId);
    return (it != m_occurrenceTouchStacks.cend() && !it->isEmpty()) ? it->last() : 0;
}

void PlayerCore::pushOccurrenceTouch(const QStringList &occurrenceIds, quint64 opSeq)
{
    for (const QString &id : occurrenceIds) {
        if (id.isEmpty()) {
            continue;
        }
        auto &stack = m_occurrenceTouchStacks[id];
        if (stack.isEmpty() || stack.last() != opSeq) {
            stack.push_back(opSeq);
        }
    }
    if (m_occurrenceTouchStacks.size() > m_touchPruneThreshold) {
        pruneOccurrenceTouchStacks();
    }
}

void PlayerCore::popOccurrenceTouch(const QStringList &occurrenceIds, quint64 expectedSeq)
{
    for (const QString &id : occurrenceIds) {
        if (id.isEmpty()) {
            continue;
        }
        const auto it = m_occurrenceTouchStacks.find(id);
        if (it != m_occurrenceTouchStacks.end() && !it->isEmpty() && it->last() == expectedSeq) {
            it->removeLast();
            if (it->isEmpty()) {
                m_occurrenceTouchStacks.erase(it);
            }
        }
    }
}

bool PlayerCore::checkCausalTopTouch(const QString &occurrenceId, const QueueUndoOp &op, bool isRedo) const
{
    if (!isRedo) {
        return topOccurrenceTouchSeq(occurrenceId) == op.opSeq;
    }
    return topOccurrenceTouchSeq(occurrenceId) == op.expectedTopTouchByOccurrence.value(occurrenceId, 0);
}

void PlayerCore::pruneOccurrenceTouchStacks()
{
    if (m_occurrenceTouchStacks.isEmpty()) {
        m_touchPruneThreshold = 256;
        return;
    }
    QSet<quint64> activeUndoSeqs;
    QSet<QString> liveOccurrences;
    liveOccurrences.reserve(m_queue.size() + 64);
    for (const Track &t : m_queue) {
        if (!t.queueOccurrenceId.isEmpty()) {
            liveOccurrences.insert(t.queueOccurrenceId);
        }
    }
    const auto markOpOccurrences = [&liveOccurrences](const QueueUndoOp &op) {
        for (const QString &id : op.touchedOccurrenceIds) {
            if (!id.isEmpty()) liveOccurrences.insert(id);
        }
        for (const Track &t : op.insertedTracks) {
            if (!t.queueOccurrenceId.isEmpty()) liveOccurrences.insert(t.queueOccurrenceId);
        }
        for (const auto &item : op.removedItems) {
            if (!item.track.queueOccurrenceId.isEmpty()) liveOccurrences.insert(item.track.queueOccurrenceId);
        }
        for (const auto &item : op.movedItems) {
            if (!item.occurrenceId.isEmpty()) liveOccurrences.insert(item.occurrenceId);
        }
        for (const Track &t : op.beforeQueue) {
            if (!t.queueOccurrenceId.isEmpty()) liveOccurrences.insert(t.queueOccurrenceId);
        }
        for (const Track &t : op.afterQueue) {
            if (!t.queueOccurrenceId.isEmpty()) liveOccurrences.insert(t.queueOccurrenceId);
        }
        for (const QString &id : op.afterOccurrenceIds) {
            if (!id.isEmpty()) liveOccurrences.insert(id);
        }
        for (auto expIt = op.expectedTopTouchByOccurrence.cbegin();
             expIt != op.expectedTopTouchByOccurrence.cend(); ++expIt) {
            if (!expIt.key().isEmpty()) liveOccurrences.insert(expIt.key());
        }
    };
    for (auto it = m_actorUndoStacks.cbegin(); it != m_actorUndoStacks.cend(); ++it) {
        for (const QueueUndoOp &op : it->undoStack) {
            activeUndoSeqs.insert(op.opSeq);
            markOpOccurrences(op);
        }
        for (const QueueUndoOp &op : it->redoStack) {
            markOpOccurrences(op);
        }
    }
    for (auto it = m_occurrenceTouchStacks.begin(); it != m_occurrenceTouchStacks.end();) {
        if (!liveOccurrences.contains(it.key()) || it->isEmpty()) {
            it = m_occurrenceTouchStacks.erase(it);
            continue;
        }
        // Any entry strictly below the highest non-undoable sequence number can
        // never be exposed as the stack top again.
        auto &stack = it.value();
        qsizetype keepFrom = 0;
        for (qsizetype i = stack.size() - 1; i >= 0; --i) {
            if (!activeUndoSeqs.contains(stack.at(i))) {
                keepFrom = i;
                break;
            }
        }
        if (keepFrom > 0) {
            stack.remove(0, keepFrom);
        }
        ++it;
    }
    m_touchPruneThreshold = std::max<qsizetype>(256, m_occurrenceTouchStacks.size() * 2);
}

void PlayerCore::pushActorUndoOp(const QString &actorId, QueueUndoOp op)
{
    if (m_suppressQueueUndo) {
        return;
    }
    constexpr int kMaxQueueUndo = 64;
    const QString key = normalizeActorId(actorId);
    op.actorId = key;
    auto &stacks = m_actorUndoStacks[key];
    stacks.undoStack.push_back(std::move(op));
    bool evictedOrCleared = false;
    if (stacks.undoStack.size() > kMaxQueueUndo) {
        stacks.undoStack.removeFirst();
        evictedOrCleared = true;
    }
    if (!stacks.redoStack.isEmpty()) {
        stacks.redoStack.clear();
        evictedOrCleared = true;
    }
    if (evictedOrCleared) {
        pruneOccurrenceTouchStacks();
    }
    queueUndoStateChanged();
}

void PlayerCore::recordQueueHistory(const QString &actorId, const QString &operation, const QStringList &occurrenceIds)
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
        m_queueOperationHistory.removeFirst();
    }
}

void PlayerCore::restorePlayNextBoundaryByOccurrence(const QString &boundaryOccurrenceId)
{
    if (m_queueIndex < 0 || m_queue.isEmpty()) {
        m_playNextInsertIndex = -1;
        return;
    }
    if (boundaryOccurrenceId.isEmpty()) {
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
    const QString curOcc = currentOccurrenceId();
    if (curOcc.isEmpty()) {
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

bool PlayerCore::canUndoQueueEdit(const QString &actorId) const
{
    const auto it = m_actorUndoStacks.constFind(normalizeActorId(actorId));
    return it != m_actorUndoStacks.cend() && !it->undoStack.isEmpty();
}

bool PlayerCore::canRedoQueueEdit(const QString &actorId) const
{
    const auto it = m_actorUndoStacks.constFind(normalizeActorId(actorId));
    return it != m_actorUndoStacks.cend() && !it->redoStack.isEmpty();
}

int PlayerCore::undoDepthForActor(const QString &actorId) const
{
    const auto it = m_actorUndoStacks.constFind(normalizeActorId(actorId));
    return it == m_actorUndoStacks.cend() ? 0 : static_cast<int>(it->undoStack.size());
}

int PlayerCore::redoDepthForActor(const QString &actorId) const
{
    const auto it = m_actorUndoStacks.constFind(normalizeActorId(actorId));
    return it == m_actorUndoStacks.cend() ? 0 : static_cast<int>(it->redoStack.size());
}

PlayerCore::UndoOutcome PlayerCore::applyUndoOp(const QString &actorId, QueueUndoOp &op, bool isRedo,
                                                UndoPolicy policy, QueueUndoOp &inverseOut)
{
    m_backend->stabilizeGaplessHandoff();
    const QString key = normalizeActorId(actorId);
    const QString curOccBefore = currentOccurrenceId();
    const int curIdxBefore = m_queueIndex;
    const bool activePlayback = hasActivePlayback();
    const QString playNextBefore = playNextBoundaryOccurrenceId();

    QVector<QString> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);

    const auto conflict = [this](const QString &msg) -> UndoOutcome {
        prepareNext();
        return {UndoStatus::Conflict, QStringLiteral("undo-conflict"), msg};
    };

    if (op.kind == QueueUndoOp::Kind::Insert) {
        // Inverse of Insert: remove only the occurrences introduced by this op.
        QVector<int> indices;
        indices.reserve(op.insertedTracks.size());
        QStringList touchedIds;
        for (const Track &t : op.insertedTracks) {
            const int idx = indexOfOccurrence(t.queueOccurrenceId);
            if (idx < 0) {
                return conflict(QStringLiteral("Inserted queue item was already removed"));
            }
            if (!checkCausalTopTouch(t.queueOccurrenceId, op, isRedo)) {
                return conflict(QStringLiteral("Inserted queue item was modified by a later edit"));
            }
            if (activePlayback && t.queueOccurrenceId == curOccBefore) {
                return conflict(QStringLiteral("Undoing this insertion would disrupt active playback"));
            }
            indices.push_back(idx);
            touchedIds.push_back(t.queueOccurrenceId);
        }
        std::sort(indices.begin(), indices.end());
        QSet<int> removeSet(indices.cbegin(), indices.cend());
        QVector<QueueUndoOp::AnchoredTrack> removedForInverse;
        removedForInverse.reserve(indices.size());
        for (int row : indices) {
            QString prevSurviving;
            for (int p = row - 1; p >= 0; --p) {
                if (!removeSet.contains(p)) { prevSurviving = m_queue.at(p).queueOccurrenceId; break; }
            }
            QString nextSurviving;
            for (int n = row + 1; n < m_queue.size(); ++n) {
                if (!removeSet.contains(n)) { nextSurviving = m_queue.at(n).queueOccurrenceId; break; }
            }
            const QString prevOriginal = row > 0 ? m_queue.at(row - 1).queueOccurrenceId : QString{};
            removedForInverse.push_back({m_queue.at(row), prevOriginal, prevSurviving, nextSurviving, false});
        }
        QVector<Track> nextQueue;
        nextQueue.reserve(m_queue.size() - indices.size());
        for (int row = 0; row < m_queue.size(); ++row) {
            if (!removeSet.contains(row)) nextQueue.push_back(m_queue.at(row));
        }
        m_queue = std::move(nextQueue);
        m_queueIndex = curOccBefore.isEmpty() ? -1 : indexOfOccurrence(curOccBefore);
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
            for (const QString &occ : touchedIds) {
                inverseOut.expectedTopTouchByOccurrence.insert(occ, topOccurrenceTouchSeq(occ));
            }
        }

        m_routeWait.reset();
        cancelPendingInjectedServiceStart();
        remapShuffleStateByOccurrence(oldOrder);
        m_queueRevision->advance();
        prepareNext();
        queueChanged();
        playNextRangeChanged();
        if (m_queueIndex >= 0 && m_queueIndex < m_queue.size()) {
            if (m_queueIndex != curIdxBefore) {
                currentIndexChanged(m_queueIndex, /*userInitiated=*/false);
            }
        } else if (!activePlayback && !curOccBefore.isEmpty()) {
            m_currentTrack = {};
            m_pendingStagedStartPath.clear();
            playbackCleared();
        }
        recordQueueHistory(key, isRedo ? QStringLiteral("redo") : QStringLiteral("undo"), touchedIds);
        return {UndoStatus::Applied, {}, {}};
    }

    if (op.kind == QueueUndoOp::Kind::Remove) {
        // Inverse of Remove: re-insert each removed track at its recorded neighbor anchor.
        QStringList touchedIds;
        for (const auto &item : op.removedItems) {
            if (indexOfOccurrence(item.track.queueOccurrenceId) >= 0) {
                return conflict(QStringLiteral("Removed queue item already exists in queue"));
            }
            if (!checkCausalTopTouch(item.track.queueOccurrenceId, op, isRedo)) {
                return conflict(QStringLiteral("Removed queue item was modified by a later edit"));
            }
            if (!item.prevSurvivingOccId.isEmpty() && !item.nextSurvivingOccId.isEmpty()
                && indexOfOccurrence(item.prevSurvivingOccId) < 0
                && indexOfOccurrence(item.nextSurvivingOccId) < 0) {
                return conflict(QStringLiteral("Original anchor occurrences are no longer present"));
            }
            touchedIds.push_back(item.track.queueOccurrenceId);
        }
        QVector<Track> reinserted;
        reinserted.reserve(op.removedItems.size());
        for (const auto &item : op.removedItems) {
            int insertPos = static_cast<int>(m_queue.size());
            if (const int pOrig = indexOfOccurrence(item.prevOriginalOccId); pOrig >= 0) {
                insertPos = pOrig + 1;
            } else if (const int pSurv = indexOfOccurrence(item.prevSurvivingOccId); pSurv >= 0) {
                insertPos = pSurv + 1;
            } else if (const int nSurv = indexOfOccurrence(item.nextSurvivingOccId); nSurv >= 0) {
                insertPos = nSurv;
            } else if (item.prevSurvivingOccId.isEmpty()) {
                insertPos = 0;
            }
            insertPos = std::clamp(insertPos, 0, static_cast<int>(m_queue.size()));
            m_queue.insert(insertPos, item.track);
            reinserted.push_back(item.track);
        }
        if (!curOccBefore.isEmpty()) {
            m_queueIndex = indexOfOccurrence(curOccBefore);
        } else if (!activePlayback) {
            for (const auto &item : op.removedItems) {
                if (item.wasCurrent) {
                    m_queueIndex = indexOfOccurrence(item.track.queueOccurrenceId);
                    break;
                }
            }
        }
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
            for (const QString &occ : touchedIds) {
                inverseOut.expectedTopTouchByOccurrence.insert(occ, topOccurrenceTouchSeq(occ));
            }
        }

        m_routeWait.reset();
        cancelPendingInjectedServiceStart();
        remapShuffleStateByOccurrence(oldOrder);
        m_queueRevision->advance();
        prepareNext();
        queueChanged();
        playNextRangeChanged();
        if (m_queueIndex >= 0 && m_queueIndex < m_queue.size()) {
            if (m_queueIndex != curIdxBefore) {
                currentIndexChanged(m_queueIndex, /*userInitiated=*/false);
            }
        }
        recordQueueHistory(key, isRedo ? QStringLiteral("redo") : QStringLiteral("undo"), touchedIds);
        return {UndoStatus::Applied, {}, {}};
    }

    if (op.kind == QueueUndoOp::Kind::Move) {
        // Inverse of Move: verify every moved occurrence is still present and untouched by later edits.
        QSet<QString> movedIdSet;
        QStringList movedIds;
        movedIdSet.reserve(op.movedItems.size());
        for (const auto &item : op.movedItems) {
            if (indexOfOccurrence(item.occurrenceId) < 0) {
                return conflict(QStringLiteral("Moved occurrence is no longer in the queue"));
            }
            if (!checkCausalTopTouch(item.occurrenceId, op, isRedo)) {
                return conflict(QStringLiteral("Moved occurrence was edited by another actor"));
            }
            if (!item.prevSurvivingOccId.isEmpty() && !item.nextSurvivingOccId.isEmpty()
                && indexOfOccurrence(item.prevSurvivingOccId) < 0
                && indexOfOccurrence(item.nextSurvivingOccId) < 0) {
                return conflict(QStringLiteral("Move anchors were removed by another edit"));
            }
            movedIdSet.insert(item.occurrenceId);
            movedIds.push_back(item.occurrenceId);
        }

        // Capture current anchors before moving back so redo is exact.
        QVector<QueueUndoOp::MovedOccurrence> inverseMoved;
        inverseMoved.reserve(op.movedItems.size());
        QHash<QString, Track> extracted;
        extracted.reserve(op.movedItems.size());
        for (int row = 0; row < m_queue.size(); ++row) {
            const QString &occ = m_queue.at(row).queueOccurrenceId;
            if (!movedIdSet.contains(occ)) continue;
            QString prevSurv;
            for (int p = row - 1; p >= 0; --p) {
                if (!movedIdSet.contains(m_queue.at(p).queueOccurrenceId)) {
                    prevSurv = m_queue.at(p).queueOccurrenceId;
                    break;
                }
            }
            QString nextSurv;
            for (int n = row + 1; n < m_queue.size(); ++n) {
                if (!movedIdSet.contains(m_queue.at(n).queueOccurrenceId)) {
                    nextSurv = m_queue.at(n).queueOccurrenceId;
                    break;
                }
            }
            const QString prevOrig = row > 0 ? m_queue.at(row - 1).queueOccurrenceId : QString{};
            inverseMoved.push_back({occ, prevOrig, prevSurv, nextSurv});
            extracted.insert(occ, m_queue.at(row));
        }

        QVector<Track> working;
        working.reserve(m_queue.size());
        for (const Track &t : m_queue) {
            if (!movedIdSet.contains(t.queueOccurrenceId)) {
                working.push_back(t);
            }
        }
        const auto indexInWorking = [&working](const QString &occId) -> int {
            if (occId.isEmpty()) return -1;
            for (int i = 0; i < working.size(); ++i) {
                if (working.at(i).queueOccurrenceId == occId) return i;
            }
            return -1;
        };
        for (const auto &item : op.movedItems) {
            int insertPos = static_cast<int>(working.size());
            if (const int pOrig = indexInWorking(item.prevOriginalOccId); pOrig >= 0) {
                insertPos = pOrig + 1;
            } else if (const int pSurv = indexInWorking(item.prevSurvivingOccId); pSurv >= 0) {
                insertPos = pSurv + 1;
            } else if (const int nSurv = indexInWorking(item.nextSurvivingOccId); nSurv >= 0) {
                insertPos = nSurv;
            } else if (item.prevSurvivingOccId.isEmpty()) {
                insertPos = 0;
            }
            insertPos = std::clamp(insertPos, 0, static_cast<int>(working.size()));
            working.insert(insertPos, extracted.value(item.occurrenceId));
        }

        m_queue = std::move(working);
        m_queueIndex = curOccBefore.isEmpty() ? -1 : indexOfOccurrence(curOccBefore);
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
            for (const QString &occ : movedIds) {
                inverseOut.expectedTopTouchByOccurrence.insert(occ, topOccurrenceTouchSeq(occ));
            }
        }

        m_routeWait.reset();
        cancelPendingInjectedServiceStart();
        remapShuffleStateByOccurrence(oldOrder);
        m_queueRevision->advance();
        prepareNext();
        queueChanged();
        playNextRangeChanged();
        if (m_queueIndex >= 0 && m_queueIndex != curIdxBefore) {
            currentIndexChanged(m_queueIndex, /*userInitiated=*/false);
        }
        recordQueueHistory(key, isRedo ? QStringLiteral("redo") : QStringLiteral("undo"), movedIds);
        return {UndoStatus::Applied, {}, {}};
    }

    // QueueUndoOp::Kind::Replace (actor-scoped undoable queue replacement)
    QSet<QString> currentIds;
    currentIds.reserve(m_queue.size());
    for (const Track &t : m_queue) {
        currentIds.insert(t.queueOccurrenceId);
    }
    // Any non-runtime-injected occurrence touched above the causal ceiling conflicts.
    const quint64 causalCeiling = (isRedo && op.hasRedoWatermark) ? op.redoWatermark : op.opSeq;
    for (const Track &t : m_queue) {
        if (m_runtimeInjectedOccurrences.contains(t.queueOccurrenceId)) {
            continue;
        }
        if (topOccurrenceTouchSeq(t.queueOccurrenceId) > causalCeiling) {
            return conflict(QStringLiteral("Queue was modified by an intervening edit after replacement"));
        }
    }
    for (const QString &afterId : op.afterOccurrenceIds) {
        if (!currentIds.contains(afterId)) {
            return conflict(QStringLiteral("Replaced queue rows were modified or removed by another edit"));
        }
    }

    // Collect runtime-injected tracks added after the replacement so user undo never drops them.
    QSet<QString> afterIdSet(op.afterOccurrenceIds.cbegin(), op.afterOccurrenceIds.cend());
    QVector<Track> preservedInjections;
    for (const Track &t : m_queue) {
        if (m_runtimeInjectedOccurrences.contains(t.queueOccurrenceId) && !afterIdSet.contains(t.queueOccurrenceId)) {
            preservedInjections.push_back(t);
        }
    }

    const QVector<Track> currentQueueSnapshot = m_queue;
    const QString currentOccSnapshot = curOccBefore;
    const int currentIdxSnapshot = curIdxBefore;

    QVector<Track> restored = op.beforeQueue;
    QSet<QString> restoredIds;
    restoredIds.reserve(restored.size() + preservedInjections.size() + 1);
    for (const Track &t : restored) restoredIds.insert(t.queueOccurrenceId);

    int newIndex = -1;
    if (activePlayback) {
        int activePos = -1;
        for (int i = 0; i < restored.size(); ++i) {
            if (restored.at(i).queueOccurrenceId == curOccBefore) {
                activePos = i;
                break;
            }
        }
        if (activePos >= 0) {
            newIndex = activePos;
        } else {
            // Active playing occurrence is not in the prior queue.
            const bool activeChangedExternally = !op.afterCurrentOccurrenceId.isEmpty()
                && curOccBefore != op.afterCurrentOccurrenceId;
            if (policy == UndoPolicy::RefuseIfWouldRemoveActive || activeChangedExternally) {
                return conflict(QStringLiteral("Undoing replacement conflicts with active playback policy"));
            }
            // Default policy: restore prior queue order/intent around active playback
            // without stopping, seeking, restarting audio, or creating a new listen.
            const Track activeTrack = m_queue.at(curIdxBefore);
            const int insertAt = op.beforeCurrentIndex >= 0
                ? std::clamp(op.beforeCurrentIndex, 0, static_cast<int>(restored.size()))
                : 0;
            restored.insert(insertAt, activeTrack);
            restoredIds.insert(activeTrack.queueOccurrenceId);
            newIndex = insertAt;
        }
    } else if (!op.beforeCurrentOccurrenceId.isEmpty()) {
        for (int i = 0; i < restored.size(); ++i) {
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

    QStringList restoredIdList;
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

    m_routeWait.reset();
    cancelPendingInjectedServiceStart();
    remapShuffleStateByOccurrence(oldOrder);
    m_queueRevision->advance();
    prepareNext();
    queueChanged();
    playNextRangeChanged();
    if (m_queueIndex >= 0 && m_queueIndex != curIdxBefore) {
        currentIndexChanged(m_queueIndex, /*userInitiated=*/false);
    }
    recordQueueHistory(key, isRedo ? QStringLiteral("redo") : QStringLiteral("undo"), restoredIdList);
    return {UndoStatus::Applied, {}, {}};
}

PlayerCore::UndoOutcome PlayerCore::undoQueueEditForActor(const QString &actorId, UndoPolicy policy)
{
    const QString key = normalizeActorId(actorId);
    auto it = m_actorUndoStacks.find(key);
    if (it == m_actorUndoStacks.end() || it->undoStack.isEmpty()) {
        return {UndoStatus::Empty, QStringLiteral("undo-empty"), QStringLiteral("Nothing to undo")};
    }
    QueueUndoOp top = it->undoStack.last();
    QueueUndoOp inverse;
    const UndoOutcome outcome = applyUndoOp(key, top, /*isRedo=*/false, policy, inverse);
    if (outcome.status != UndoStatus::Applied) {
        // Conflict preserves the actor's stack intact (never silently pops or skips).
        return outcome;
    }
    it = m_actorUndoStacks.find(key);
    if (it == m_actorUndoStacks.end() || it->undoStack.isEmpty()) {
        return outcome;
    }
    constexpr int kMaxQueueUndo = 64;
    it->undoStack.removeLast();
    it->redoStack.push_back(std::move(inverse));
    if (it->redoStack.size() > kMaxQueueUndo) {
        it->redoStack.removeFirst();
        pruneOccurrenceTouchStacks();
    }
    queueUndoStateChanged();
    return outcome;
}

PlayerCore::UndoOutcome PlayerCore::redoQueueEditForActor(const QString &actorId, UndoPolicy policy)
{
    const QString key = normalizeActorId(actorId);
    auto it = m_actorUndoStacks.find(key);
    if (it == m_actorUndoStacks.end() || it->redoStack.isEmpty()) {
        return {UndoStatus::Empty, QStringLiteral("redo-empty"), QStringLiteral("Nothing to redo")};
    }
    QueueUndoOp top = it->redoStack.last();
    QueueUndoOp inverse;
    const UndoOutcome outcome = applyUndoOp(key, top, /*isRedo=*/true, policy, inverse);
    if (outcome.status != UndoStatus::Applied) {
        return outcome;
    }
    it = m_actorUndoStacks.find(key);
    if (it == m_actorUndoStacks.end() || it->redoStack.isEmpty()) {
        return outcome;
    }
    constexpr int kMaxQueueUndo = 64;
    it->redoStack.removeLast();
    it->undoStack.push_back(std::move(inverse));
    if (it->undoStack.size() > kMaxQueueUndo) {
        it->undoStack.removeFirst();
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
    const bool hadState = !m_actorUndoStacks.isEmpty()
        || !m_occurrenceTouchStacks.isEmpty()
        || !m_runtimeInjectedOccurrences.isEmpty()
        || !m_queueOperationHistory.isEmpty();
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

void PlayerCore::patchTracksFromMetadata(const QVector<Track> &tracks)
{
    if (tracks.isEmpty() || m_queue.isEmpty()) {
        return;
    }

    QHash<QString, Track> byPath;
    byPath.reserve(tracks.size());
    for (const Track &track : tracks) {
        if (!track.path.isEmpty() && !track.hasServiceSource()) {
            byPath.insert(track.path, track);
        }
    }
    if (byPath.isEmpty()) {
        return;
    }

    QVector<int> changedRows;
    bool currentTrackChangedAny = false;
    for (int row = 0; row < m_queue.size(); ++row) {
        Track &queuedTrack = m_queue[row];
        if (queuedTrack.hasServiceSource()) {
            continue;
        }
        const auto it = byPath.constFind(queuedTrack.path);
        if (it == byPath.cend() || queuedTrack.localCatalogue) {
            continue;
        }
        const QString occurrenceId = queuedTrack.queueOccurrenceId;
        auto body = std::move(queuedTrack.queueOccurrenceBody);
        queuedTrack = it.value();
        queuedTrack.queueOccurrenceId = occurrenceId;
        queuedTrack.queueOccurrenceBody = std::move(body);
        changedRows.push_back(row);
        const bool currentOccurrence = !occurrenceId.isEmpty()
            && m_currentTrack.queueOccurrenceId == occurrenceId;
        const bool currentWithoutOccurrence = m_currentTrack.queueOccurrenceId.isEmpty()
            && row == m_queueIndex && m_currentTrack.path == queuedTrack.path;
        if (!m_currentTrack.localCatalogue && (currentOccurrence || currentWithoutOccurrence)) {
            m_currentTrack = queuedTrack;
            currentTrackChangedAny = true;
        }
    }

    if (changedRows.isEmpty()) {
        return;
    }
    // Paths are unchanged, so the prepared gapless "next" stays valid; only the
    // displayed metadata refreshes.
    queueTracksChanged(changedRows);
    if (currentTrackChangedAny) {
        currentTrackUpdated(m_currentTrack);
    }
}

bool PlayerCore::updateExtensionArtwork(const ExtensionTrackOwnerKey &owner, const ExtensionArtworkUpdate &update)
{
    if (!owner.valid()) return false;
    return patchExtensionRows([&](Track &row) {
        if (row.path != owner.uri || (!update.albumKey.isEmpty() && !row.extensionAlbumKey.isEmpty()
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

bool PlayerCore::mergeExtensionTrackMetadata(const QVector<Track> &updates, bool fresherLive)
{
    if (updates.isEmpty() || (m_queue.isEmpty() && m_currentTrack.path.isEmpty())) return false;

    QHash<ExtensionTrackOwnerKey, const Track *> byOwner;
    byOwner.reserve(updates.size());
    for (const Track &update : updates) {
        if (const auto key = playerTrackOwnerKey(update, m_mediaResolver); key && key->valid())
            byOwner.insert(*key, &update);
    }
    if (byOwner.isEmpty()) return false;

    const auto mergeArt = [fresherLive](Track &dst, const Track &src, bool fallback) {
        if (dst.path != src.path || (!dst.extensionAlbumKey.isEmpty() && !src.extensionAlbumKey.isEmpty()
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
        if ((dst.title.isEmpty() || (dst.extensionAccountDisplayMask & Track::AccountDisplayTitle))
            && !srcDisplay.title.isEmpty()) {
            dst.title = srcDisplay.title;
            dst.clearAccountDisplayField(Track::AccountDisplayTitle);
            changed = true;
        }
        if (dst.artistName.isEmpty() && !srcDisplay.artistName.isEmpty()) {
            dst.artistName = srcDisplay.artistName;
            changed = true;
        }
        if (dst.albumTitle.isEmpty() && !srcDisplay.albumTitle.isEmpty()) {
            dst.albumTitle = srcDisplay.albumTitle;
            changed = true;
        }
        if (!src.date.isEmpty()
            && (dst.date.isEmpty()
                || (src.date.size() > dst.date.size() && src.date.startsWith(dst.date)))) {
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
        if (dst.extensionAlbumKey.isEmpty() && !src.extensionAlbumKey.isEmpty()) {
            dst.extensionAlbumKey = src.extensionAlbumKey;
            changed = true;
        }
        if (dst.extensionArtistKey.isEmpty() && !src.extensionArtistKey.isEmpty()) {
            dst.extensionArtistKey = src.extensionArtistKey;
            changed = true;
        }
        if (dst.isrc.isEmpty() && !src.isrc.isEmpty()) {
            dst.isrc = src.isrc;
            changed = true;
        }
        if (!src.extensionLikeStatus.isEmpty() && dst.extensionLikeStatus != src.extensionLikeStatus) {
            dst.extensionLikeStatus = src.extensionLikeStatus;
            changed = true;
        }
        if (src.hasCorePreference
            && (!dst.hasCorePreference || dst.corePreference != src.corePreference)) {
            dst.hasCorePreference = true;
            dst.corePreference = src.corePreference;
            changed = true;
        }
        if (dst.extensionListingId.isEmpty() && !src.extensionListingId.isEmpty()) {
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
        if (const auto *update = byOwner.value(*key)) changed = mergeOne(dst, *update, *key);
        if (!key->isPublic() && dst.path == key->uri) {
            const ExtensionTrackOwnerKey pub{key->uri, ExtensionCatalogue::ObservationScope::Public, key->extension, {}};
            if (const auto *update = byOwner.value(pub)) changed = mergeArt(dst, *update, true) || changed;
        }
        return changed;
    });
}

bool PlayerCore::patchHydratedExtensionQueueRows(const QVector<Track> &hydrated)
{
    if (hydrated.isEmpty() || (m_queue.isEmpty() && m_currentTrack.path.isEmpty())) return false;

    QHash<QString, const Track *> byOccurrence;
    byOccurrence.reserve(hydrated.size());
    for (const Track &track : hydrated) {
        if (!track.queueOccurrenceId.isEmpty()) {
            byOccurrence.insert(track.queueOccurrenceId, &track);
        }
    }
    if (byOccurrence.isEmpty()) return false;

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
        if (dst.queueOccurrenceId.isEmpty()) return false;
        if (!dst.hasServiceSource() && dst.extensionListingId.isEmpty()) return false;
        const Track *src = byOccurrence.value(dst.queueOccurrenceId, nullptr);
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
        if (dst.extensionListingId.isEmpty() && !src->extensionListingId.isEmpty()) {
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
        if (dst.title.isEmpty() && !src->title.isEmpty()) {
            dst.title = src->title;
            changed = true;
        }
        if (dst.artistName.isEmpty() && !src->artistName.isEmpty()) {
            dst.artistName = src->artistName;
            changed = true;
        }
        if (dst.albumTitle.isEmpty() && !src->albumTitle.isEmpty()) {
            dst.albumTitle = src->albumTitle;
            changed = true;
        }
        if (dst.durationMs <= 0 && src->durationMs > 0) {
            dst.durationMs = src->durationMs;
            changed = true;
        }
        if (dst.extensionAlbumKey.isEmpty() && !src->extensionAlbumKey.isEmpty()) {
            dst.extensionAlbumKey = src->extensionAlbumKey;
            changed = true;
        }
        if (dst.extensionArtistKey.isEmpty() && !src->extensionArtistKey.isEmpty()) {
            dst.extensionArtistKey = src->extensionArtistKey;
            changed = true;
        }
        if (dst.path == src->path && !src->extensionArtworkRef.isEmpty()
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
    QVector<int> changedRows;
    for (int row = 0; row < m_queue.size(); ++row) {
        if (mergeRow(m_queue[row])) {
            changedRows.append(row);
        }
    }

    const bool currentChanged = mergeRow(m_currentTrack);

    if (changedRows.isEmpty() && !currentChanged) {
        return false;
    }
    if (!changedRows.isEmpty()) {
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
        QVector<int> changed;
        for (int i = 0; i < m_queue.size(); ++i) {
            const auto &row = m_queue.at(i);
            if (row.localFile || !row.extensionListing || row.extensionListing->accountScoped
                || !row.extensionListingError.isEmpty()) continue;
            const auto route = routing->routeTrack(row);
            if (route.uri.isEmpty() || route.uri == row.path) continue;
            if (row.queueOccurrenceId == m_currentTrack.queueOccurrenceId)
                applyPublicListingRoute(m_currentTrack, route);
            applyPublicListingRoute(m_queue[i], route);
            changed.append(i);
        }
        if (!changed.isEmpty()) queueTracksChanged(changed);
    }
    if (m_currentTrack.hasServiceSource()) currentTrackUpdated(m_currentTrack);
    if (m_routeWait) {
        const auto pending = *m_routeWait;
        if (pending.rowIndex < 0 || pending.rowIndex >= m_queue.size()
            || m_queue.at(pending.rowIndex).queueOccurrenceId != pending.occurrenceId) {
            m_routeWait.reset();
            return;
        }
        const int index = pending.rowIndex;
        const auto &track = m_queue.at(index);
        const auto route = m_mediaResolver->trackRoute(track);
        if (route && !m_mediaResolver->playbackWaitReason(track, *route).isEmpty()) return;
        m_routeWait.reset();
        switch (pending.kind) {
        case RouteWait::Kind::StagedAutoNext:
            stageExistingAutoNext({index, {}});
            break;
        case RouteWait::Kind::AutoNext:
            applyAutoNext({index, {}}, pending.userInitiated, pending.purpose, pending.endSessionAsSkipped, pending.start.timingAttempt);
            break;
        case RouteWait::Kind::PreviousShuffle:
            if (m_shuffleMode != ShuffleMode::Off && !m_shuffleHistory.isEmpty()
                && std::clamp(m_shuffleHistory.last(), 0, static_cast<int>(m_queue.size()) - 1) == index) {
                if (blockServiceStart(m_queue.at(index), pending.start, pending.purpose,
                                      false, pending.userInitiated, RouteWait::Kind::PreviousShuffle))
                    return;
                m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
                aboutToNavigateWithoutRejecting();
                m_shuffleHistory.removeLast();
                if (m_queueIndex >= 0 && m_queueIndex < m_queue.size()) {
                    m_shuffleForward.push_back(m_queueIndex);
                }
            }
            playShuffleJump(index, pending.start.timingAttempt);
            break;
        case RouteWait::Kind::PreviousLinear:
            if (blockServiceStart(m_queue.at(index), pending.start, pending.purpose,
                                  false, pending.userInitiated, RouteWait::Kind::PreviousLinear))
                return;
            m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
            aboutToNavigateWithoutRejecting();
            m_playNextInsertIndex = -1;
            playAt(index, true, false, false, true, ResolvePurpose::Play, pending.start.timingAttempt);
            break;
        case RouteWait::Kind::NextLinear:
            if (blockServiceStart(m_queue.at(index), pending.start, pending.purpose,
                                  false, pending.userInitiated, RouteWait::Kind::NextLinear))
                return;
            m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
            playAt(index, true, false, false, true, ResolvePurpose::Play, pending.start.timingAttempt);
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
    if (m_preparedNext.index >= 0 && m_preparedNext.index < m_queue.size()
        && m_queue.at(m_preparedNext.index).hasServiceSource()) {
        releasePreparedLease();
        prepareNext();
    }
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] { maybeBootPrefetch(); });
}

void PlayerCore::markTracksMissing(const QStringList &paths)
{
    setTracksMissing(paths, true);
}

void PlayerCore::markTracksPresent(const QStringList &paths)
{
    setTracksMissing(paths, false);
}

void PlayerCore::setTracksMissing(const QStringList &paths, bool missing)
{
    if (paths.isEmpty() || m_queue.isEmpty()) {
        return;
    }

    const QSet<QString> changedPaths(paths.cbegin(), paths.cend());
    if (missing && changedPaths.contains(m_preparedNext.injected.path)) {
        m_preparedContext.reset();
    }
    QVector<int> changedRows;
    bool currentUpdated = false;
    for (int row = 0; row < m_queue.size(); ++row) {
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

    if (changedRows.isEmpty()) {
        return;
    }
    queueTracksChanged(changedRows);
    if (currentUpdated) {
        currentTrackUpdated(m_currentTrack);
    }
}

void PlayerCore::updateTrackRating(const QString &path, int rating0To100, bool hasUserRating,
                                   bool useFileFallback, const QString &recordingSubject,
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
                && (!track.localCatalogue->recording.isEmpty()
                    || !track.localCatalogue->canonicalRecording.isEmpty()
                    || !track.localCatalogue->observedRecording.isEmpty());
            if (hasBoundRecording) {
                if (!recordingSubject.isEmpty()) return matchesRecording(track);
                if (ownerKey && ownerKey->valid()) {
                    const auto rowOwner = playerTrackOwnerKey(track, m_mediaResolver);
                    return rowOwner && *rowOwner == *ownerKey;
                }
                return !path.isEmpty() && track.path == path;
            }
            if (ownerKey && ownerKey->valid()) {
                const auto rowOwner = playerTrackOwnerKey(track, m_mediaResolver);
                return rowOwner && *rowOwner == *ownerKey;
            }
            if (!recordingSubject.isEmpty()) return false;
            return !path.isEmpty() && track.path == path;
        }
        if (!path.isEmpty() && track.path == path) return true;
        return !recordingSubject.isEmpty() && matchesRecording(track);
    };
    QVector<int> changedRows;
    for (int row = 0; row < m_queue.size(); ++row) {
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
    if (!changedRows.isEmpty()) {
        queueTracksChanged(changedRows);
    }
    if (currentUpdated) {
        currentTrackUpdated(m_currentTrack);
    }
}

void PlayerCore::updateTrackPreference(const QString &path, const QString &preference,
                                       const QString &recordingSubject,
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
                && (!track.localCatalogue->recording.isEmpty()
                    || !track.localCatalogue->canonicalRecording.isEmpty()
                    || !track.localCatalogue->observedRecording.isEmpty());
            if (hasBoundRecording) {
                if (!recordingSubject.isEmpty()) return matchesRecording(track);
                if (ownerKey && ownerKey->valid()) {
                    const auto rowOwner = playerTrackOwnerKey(track, m_mediaResolver);
                    return rowOwner && *rowOwner == *ownerKey;
                }
                return !path.isEmpty() && track.path == path;
            }
            if (ownerKey && ownerKey->valid()) {
                const auto rowOwner = playerTrackOwnerKey(track, m_mediaResolver);
                return rowOwner && *rowOwner == *ownerKey;
            }
            if (!recordingSubject.isEmpty()) return false;
            return !path.isEmpty() && track.path == path;
        }
        if (!path.isEmpty() && track.path == path) return true;
        return !recordingSubject.isEmpty() && matchesRecording(track);
    };
    const QString normalized = (preference == QLatin1String("like") || preference == QLatin1String("dislike"))
        ? preference
        : QString{};
    QVector<int> changedRows;
    for (int row = 0; row < m_queue.size(); ++row) {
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
    if (!changedRows.isEmpty()) {
        queueTracksChanged(changedRows);
    }
    if (currentUpdated) {
        currentTrackUpdated(m_currentTrack);
    }
}

bool PlayerCore::applyRatingSync(const QString &path, int effectiveRating0To100)
{
    const bool hasUserRating = effectiveRating0To100 >= 0;
    QVector<int> changedRows;
    for (int row = 0; row < m_queue.size(); ++row) {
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
    if (!changedRows.isEmpty()) {
        queueTracksChanged(changedRows);
    }
    if (currentUpdated) {
        currentTrackUpdated(m_currentTrack);
    }
    return currentUpdated;
}

void PlayerCore::resetQueue(const QVector<Track> &tracks, int index, int playNextInsertIndex,
                            QueueResetIntent intent, const QString &actorId, bool recordUndo)
{
    const QVector<Track> beforeQueue = m_queue;
    const QString beforeCurOcc = currentOccurrenceId();
    const int beforeCurIndex = m_queueIndex;
    const QString playNextBefore = playNextBoundaryOccurrenceId();
    m_failureStreakAnchorOccurrenceId.clear();
    m_pendingTrippedSourceKey.reset();

    QVector<QString> oldOrder;
    oldOrder.reserve(m_queue.size());
    for (const Track &t : m_queue) oldOrder.push_back(t.queueOccurrenceId);

    QVector<Track> replacement;
    replacement.reserve(tracks.size());
    QVector<bool> hadExplicitOccurrenceId;
    hadExplicitOccurrenceId.reserve(tracks.size());
    QSet<QString> usedIds;
    usedIds.reserve(tracks.size());
    for (const Track &track : tracks) {
        if (!acceptTrack(track)) continue;
        const bool hadExplicitId = !track.queueOccurrenceId.isEmpty();
        Track &row = replacement.emplaceBack(track);
        while (row.queueOccurrenceId.isEmpty() || usedIds.contains(row.queueOccurrenceId))
            row.queueOccurrenceId = QString::fromStdString(muzaiten::musicdata::TypeId::mint("occurrence").format());
        usedIds.insert(row.queueOccurrenceId);
        hadExplicitOccurrenceId.push_back(hadExplicitId);
    }

    int targetIndex = -1;
    if (intent == QueueResetIntent::DerivedEdit && !beforeCurOcc.isEmpty()) {
        if (index >= 0 && index < replacement.size()
            && replacement.at(index).queueOccurrenceId == beforeCurOcc) {
            targetIndex = index;
        } else {
            for (int i = 0; i < replacement.size(); ++i) {
                if (replacement.at(i).queueOccurrenceId == beforeCurOcc) {
                    targetIndex = i;
                    break;
                }
            }
        }
    } else {
        targetIndex = std::clamp(index, -1, static_cast<int>(replacement.size()) - 1);
    }

    const bool activeOccurrenceRetained = !beforeCurOcc.isEmpty()
        && targetIndex >= 0 && targetIndex < replacement.size()
        && replacement.at(targetIndex).queueOccurrenceId == beforeCurOcc;
    const bool preserveActive = intent == QueueResetIntent::DerivedEdit && activeOccurrenceRetained;

    // Determine whether the prepared successor also survives untouched so we can
    // keep active resolution, boot prefetch, prepared lease, and gapless handoff intact.
    int preservedPreparedIndex = -1;
    bool preservePrepared = false;
    if (preserveActive && m_preparedContext) {
        if (!m_preparedOccurrenceId.isEmpty()) {
            for (int i = 0; i < replacement.size(); ++i) {
                if (replacement.at(i).queueOccurrenceId == m_preparedOccurrenceId) {
                    preservedPreparedIndex = i;
                    break;
                }
            }
            if (preservedPreparedIndex >= 0 && preservedPreparedIndex != targetIndex) {
                if (m_shuffleMode == ShuffleMode::Off || (m_radioActive && m_radioTracks)) {
                    const int expectedNext = (targetIndex + 1 < replacement.size())
                        ? targetIndex + 1
                        : (m_repeatMode == RepeatMode::All && !replacement.isEmpty() ? 0 : -1);
                    preservePrepared = (preservedPreparedIndex == expectedNext);
                } else {
                    preservePrepared = true;
                }
            }
        } else if (!m_preparedNext.injected.path.isEmpty()) {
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
        m_playNextInsertIndex = m_queue.isEmpty() || m_queueIndex < 0
            ? -1
            : std::clamp(playNextInsertIndex, m_queueIndex + 1, static_cast<int>(m_queue.size()));
    } else if (preserveActive) {
        restorePlayNextBoundaryByOccurrence(playNextBefore);
    } else {
        m_playNextInsertIndex = m_queue.isEmpty() || m_queueIndex < 0
            ? -1
            : std::clamp(playNextInsertIndex, m_queueIndex + 1, static_cast<int>(m_queue.size()));
    }

    if (preservePrepared) {
        if (!m_preparedOccurrenceId.isEmpty()) {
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
            && m_queueIndex >= 0 && m_queueIndex < m_queue.size()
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

    QStringList afterIds;
    afterIds.reserve(m_queue.size());
    for (const Track &t : m_queue) afterIds.push_back(t.queueOccurrenceId);
    const quint64 seq = nextQueueOpSeq();
    pushOccurrenceTouch(afterIds, seq);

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
                           intent == QueueResetIntent::DerivedEdit ? QStringLiteral("replace-derived")
                                                                   : QStringLiteral("replace"),
                           afterIds);
    }
    queueReset();
}

void PlayerCore::patchExtensionIdentity(const ExtensionTrackOwnerKey &ownerKey,
                                        const LocalCatalogueIdentity &catalogue,
                                        const QString &listingId)
{
    if (!ownerKey.valid()) return;
    const auto matchesRow = [&](const Track &track) -> bool {
        if (!track.hasServiceSource()) return false;
        if (!track.extensionListingId.isEmpty() && !listingId.isEmpty() && track.extensionListingId != listingId)
            return false;
        const auto rowOwner = playerTrackOwnerKey(track, m_mediaResolver);
        return rowOwner && *rowOwner == ownerKey;
    };
    bool queueTouched = false;
    bool preparedRowMatched = false;
    for (Track &row : m_queue) {
        if (!matchesRow(row)) continue;
        row.localCatalogue = catalogue;
        if (!listingId.isEmpty()) row.extensionListingId = listingId;
        if (!m_preparedOccurrenceId.isEmpty() && row.queueOccurrenceId == m_preparedOccurrenceId) {
            preparedRowMatched = true;
        }
        queueTouched = true;
    }
    const bool currentRowMatched = matchesRow(m_currentTrack);
    if (currentRowMatched) {
        m_currentTrack.localCatalogue = catalogue;
        if (!listingId.isEmpty()) m_currentTrack.extensionListingId = listingId;
    }
    if (!listingId.isEmpty()) {
        if (currentRowMatched && m_activeSource.listingId.isEmpty() && m_activeSource.mediaPath == ownerKey.uri
            && (m_activeSource.queueOccurrenceId.isEmpty()
                || m_activeSource.queueOccurrenceId == m_currentTrack.queueOccurrenceId)) {
            m_activeSource.listingId = listingId;
        }
        if (preparedRowMatched && m_preparedSource.listingId.isEmpty() && m_preparedSource.mediaPath == ownerKey.uri) {
            m_preparedSource.listingId = listingId;
        }
    }
    if (queueTouched) {
        queueChanged();
    }
}

void PlayerCore::patchExtensionIdentity(const QString &path, const LocalCatalogueIdentity &catalogue,
                                        const QString &listingId, const ExtensionIdentityScope &scope)
{
    const auto ref = MediaRef::fromUri(path);
    if (!ref || ref->extensionId.isEmpty() || ref->item.isEmpty()) return;
    ExtensionTrackOwnerKey key;
    key.uri = ref->toUri();
    key.extension = ref->extensionId;
    if (scope.publicScope) {
        key.scope = ExtensionCatalogue::ObservationScope::Public;
    } else {
        key.scope = ExtensionCatalogue::ObservationScope::Account;
        key.account = scope.connectionId.isEmpty()
            ? QString(ExtensionCatalogue::extensionOwnerAccountToken)
            : scope.connectionId;
    }
    patchExtensionIdentity(key, catalogue, listingId);
}

void PlayerCore::backfillCurrentTrackDuration(qint64 durationMs)
{
    if (durationMs <= 0 || m_queueIndex < 0 || m_queueIndex >= m_queue.size()) return;
    if (!m_currentTrack.hasServiceSource()) return;
    const auto currentOwner = playerTrackOwnerKey(m_currentTrack, m_mediaResolver);
    const bool currentIsPublic = currentOwner && currentOwner->isPublic();
    const bool markAccountDuration = currentIsPublic && !m_activeSource.connectionId.isEmpty();
    const QString supplierExt = !m_activeSource.extensionId.isEmpty()
        ? m_activeSource.extensionId
        : (currentOwner ? currentOwner->extension : QString{});
    QVector<int> updatedRows;
    for (int i = 0; i < m_queue.size(); ++i) {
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
            updatedRows.append(i);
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
    if (!updatedRows.isEmpty()) {
        queueTracksChanged(updatedRows);
    }
    if (currentUpdated) {
        currentTrackUpdated(m_currentTrack);
        extensionTrackMetadataBackfilled(m_currentTrack);
    }
}

void PlayerCore::presentTrack(const Track &track)
{
    if (!track.path.isEmpty() && !acceptTrack(track)) return;
    m_pendingStagedStartPath.clear();
    m_currentTrack = track;
    currentTrackChanged(m_currentTrack, /*notifyScrobbler=*/false);
}

void PlayerCore::armBootPrefetchForRestoredCurrent()
{
    m_bootPrefetchEligible = m_queueIndex >= 0 && m_queueIndex < m_queue.size()
        && m_queue.at(m_queueIndex).queueOccurrenceId == m_currentTrack.queueOccurrenceId
        && m_currentTrack.hasServiceSource();
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] { maybeBootPrefetch(); });
}

void PlayerCore::prepareNext()
{
    const bool stopGapless = m_stopAfterMode == StopAfterMode::NaturalCompletions
        && m_stopAfterRemainingCompletions == 1;
    if (stopGapless && m_preservePreparedNextForStopAfter) {
        const auto pending = std::exchange(m_prepareResolveRequest, 0);
        if (m_mediaResolver && pending) m_mediaResolver->cancel(pending);
        const quint64 generation = ++m_prepareNextGeneration;
        m_preparedSourceGeneration = generation;
        m_backendGaplessCleared = true;
        m_backend->setGaplessStopPending(true);
        if (generation != m_prepareNextGeneration) {
            return;
        }
        m_backend->prepareNext({});
        return;
    }
    if (m_queueIndex < 0 || m_queueIndex >= m_queue.size() || m_repeatMode == RepeatMode::One) {
        const auto pending = std::exchange(m_prepareResolveRequest, 0);
        if (m_mediaResolver && pending) m_mediaResolver->cancel(pending);
        releasePreparedLease();
        const quint64 generation = ++m_prepareNextGeneration;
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
        if (!m_preparedNext.injected.path.isEmpty()) {
            if (isInjectedPullPlayable(m_preparedNext)) {
                return;
            }
            // The prepared pull candidate became unplayable or was duplicated in
            // the queue: preserve the positive pull roll outcome and pick a fresh
            // candidate via ShufflePull::ForcePull without re-rolling.
            const quint64 beforeRepick = m_prepareNextGeneration;
            const AutoNext repicked = decideAutoNext(ShufflePull::ForcePull);
            if (m_prepareNextGeneration != beforeRepick) {
                return;
            }
            reusedTarget = repicked;
        } else if (m_preparedNext.index >= 0 && m_preparedNext.index < m_queue.size()
                   && !m_preparedOccurrenceId.isEmpty()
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
                const QString nextPath = resolvePath(candidate);
                const QString expectedUrl = localFileUrl(nextPath);
                if (m_preparedSource.url == expectedUrl) {
                    if (m_backendGaplessCleared && !expectedUrl.isEmpty()) {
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

    const quint64 beforeDecide = m_prepareNextGeneration;
    const AutoNext target = reusedTarget ? *reusedTarget : decideAutoNext();
    if (m_prepareNextGeneration != beforeDecide) {
        return;
    }
    const bool gapless = target.index >= 0 && target.index < m_queue.size()
        && target.injected.path.isEmpty();
    const Track candidate = gapless ? m_queue.at(target.index) : Track{};
    // Preserve an existing valid prepared lease when an unrelated queue edit did not
    // change which occurrence is next.
    if (!stopGapless && gapless && candidate.hasServiceSource()
        && !isDsdTrack(m_currentTrack) && !isDsdTrack(candidate)
        && !m_preparedOccurrenceId.isEmpty() && m_preparedOccurrenceId == candidate.queueOccurrenceId
        && !m_preparedLeaseInvalidated && sourceUsable(m_preparedSource) && !m_prepareResolveRequest) {
        m_preparedNext = target;
        m_preparedContext = decisionContext();
        return;
    }
    const auto pending = std::exchange(m_prepareResolveRequest, 0);
    if (m_mediaResolver && pending) m_mediaResolver->cancel(pending);
    releasePreparedLease();
    const quint64 generation = ++m_prepareNextGeneration;
    m_preparedNext = target;
    m_preparedOccurrenceId.clear();
    m_preparedSource = {};
    // Only an in-queue follow-up can be gaplessly preloaded; injections (and
    // end-of-queue) preload nothing and are handled in onFinished. A radio pick
    // stays a proposal the owner may still decline at the boundary, which a
    // backend already playing it could not honour.
    if (!gapless || isDsdTrack(m_currentTrack) || isDsdTrack(candidate)) {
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
    const QString nextPath = candidate.hasServiceSource() ? QString() : resolvePath(candidate);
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
                || !m_mediaResolver->playbackWaitReason(candidate, *route).isEmpty()) {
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
                guard->m_preparedOpeningKey = toQStr(info.openingKey);
                guard->m_preparedReadReservation = *reservation;
                guard->m_activeReadReservations.insert(*reservation, toQStr(info.extensionId));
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
    const QString preparedUrl = stopGapless || nextPath.isEmpty()
        ? QString()
        : localFileUrl(nextPath);
    m_backendGaplessCleared = preparedUrl.isEmpty();
    m_backend->prepareNext(toStd(preparedUrl));
}

void PlayerCore::collapsePlayNextIfStale()
{
    if (m_queueIndex < 0) {
        m_playNextInsertIndex = -1;
    } else if (m_playNextInsertIndex <= m_queueIndex || m_playNextInsertIndex > m_queue.size()) {
        m_playNextInsertIndex = m_queueIndex + 1;
    }
}

void PlayerCore::scheduleStopAfterDeadlineWakeup()
{
    if (m_stopAfterMode != StopAfterMode::Deadline) {
        return;
    }
    const qint64 remaining = m_stopAfterDeadline.remainingTimeMs();
    if (remaining <= 0) {
        m_stopAfterTimer.start(0);
        return;
    }
    const qint64 wakeupMs = std::min<qint64>(remaining, 1000);
    m_stopAfterTimer.start(static_cast<int>(wakeupMs));
}

void PlayerCore::handleStopAfterDeadlineWakeup()
{
    if (m_stopAfterMode != StopAfterMode::Deadline) {
        return;
    }
    const qint64 remaining = m_stopAfterDeadline.remainingTimeMs();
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

QString PlayerCore::effectiveNextOccurrenceId() const
{
    if (m_queueIndex < 0 || m_queueIndex >= m_queue.size()) {
        return {};
    }
    if (m_shuffleMode != ShuffleMode::Off && !m_shuffleForward.isEmpty()) {
        const int idx = std::clamp(m_shuffleForward.last(), 0, static_cast<int>(m_queue.size()) - 1);
        return m_queue.at(idx).queueOccurrenceId;
    }
    if ((m_radioActive && m_radioTracks) || m_shuffleMode == ShuffleMode::Off) {
        if (m_queueIndex + 1 < m_queue.size()) {
            return m_queue.at(m_queueIndex + 1).queueOccurrenceId;
        }
        if (!(m_radioActive && m_radioTracks) && m_repeatMode == RepeatMode::All && !m_queue.isEmpty()) {
            return m_queue.at(0).queueOccurrenceId;
        }
        return {};
    }
    if (!m_preparedOccurrenceId.isEmpty()) {
        if (m_preparedNext.index >= 0 && m_preparedNext.index < m_queue.size()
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
        && (m_shuffleMode != ShuffleMode::Off || m_queueIndex < 0 || m_queueIndex + 1 >= m_queue.size());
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
        !m_shuffleForward.isEmpty(),
        m_repeatMode,
    };
}

bool PlayerCore::isInjectedPullPlayable(const AutoNext &prepared) const
{
    if (prepared.injected.path.isEmpty()) {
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
        : !resolvePath(prepared.injected).isEmpty();
    return resolvable && std::ranges::none_of(m_queue, [&prepared](const Track &track) {
        return track.path == prepared.injected.path;
    });
}

PlayerCore::AutoNext PlayerCore::decideAutoNext(ShufflePull pull)
{
    if (m_queue.isEmpty() || m_queueIndex < 0) {
        return {};
    }
    // A remembered forward trail (built by Previous) wins over any re-roll or
    // library injection: Next/auto-advance must retrace the exact order the user
    // already heard until the trail is spent, then resume fresh randomness.
    if (m_shuffleMode != ShuffleMode::Off && !m_shuffleForward.isEmpty()) {
        return {std::clamp(m_shuffleForward.last(), 0, static_cast<int>(m_queue.size()) - 1), {}};
    }
    // Radio session: a scored auto-queue. Queued rows still win — a mid-queue
    // advance plays the plain next row (play-next / user appends keep priority) —
    // but past the queue's end we extend with a fresh recommendation pick. This
    // deliberately precedes the library-shuffle percent roll below: a radio
    // session must not be diluted by random library pulls. If the provider yields
    // nothing, fall through to the normal shuffle/end-of-queue/repeat handling.
    if (m_radioActive && m_radioTracks) {
        if (m_queueIndex + 1 < m_queue.size()) {
            return {m_queueIndex + 1, {}, /*radioPick=*/false, /*radioDecided=*/true};
        }
        QSet<QString> exclude = m_transientExcludePaths;
        exclude.reserve(m_queue.size() + m_transientExcludePaths.size());
        for (const Track &track : m_queue) {
            exclude.insert(track.path);
        }
        const QVector<Track> picks = m_radioTracks(1, exclude);
        if (!picks.isEmpty() && !picks.first().path.isEmpty()) {
            return {-1, picks.first(), /*radioPick=*/true, /*radioDecided=*/true};
        }
    }
    // Library-wide shuffle: with the configured probability (or ForcePull when
    // re-picking a candidate after a positive roll), pull a fresh track from
    // the whole library instead of advancing within the queue.
    if (pull != ShufflePull::Skip && m_shuffleMode == ShuffleMode::Library && m_randomTracks
        && m_libraryShufflePercent > 0) {
        if (pull == ShufflePull::ForcePull
            || std::uniform_int_distribution<int>(0, 99)(m_random) < m_libraryShufflePercent) {
            QSet<QString> exclude = m_transientExcludePaths;
            exclude.reserve(m_queue.size() + m_transientExcludePaths.size());
            for (const Track &track : m_queue) {
                exclude.insert(track.path);
            }
            const QVector<Track> picks = m_randomTracks(1, exclude);
            if (!picks.isEmpty() && !picks.first().path.isEmpty()) {
                return {-1, picks.first()};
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
            QSet<QString> exclude = m_transientExcludePaths;
            exclude.reserve(m_queue.size() + m_transientExcludePaths.size());
            for (const Track &track : m_queue) {
                exclude.insert(track.path);
            }
            const QVector<Track> picks = m_radioTracks(1, exclude);
            if (!picks.isEmpty() && !picks.first().path.isEmpty()) {
                return {-1, picks.first(), /*radioPick=*/true};
            }
        }
    }
    if (m_shuffleMode != ShuffleMode::Off) {
        return {pickShuffleIndex(), {}};
    }
    if (m_queueIndex + 1 < m_queue.size()) {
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
    if (prepared.injected.path.isEmpty()) {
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

    QVector<int> candidates;
    candidates.reserve(size);
    for (int index = 0; index < size; ++index) {
        if (index != m_queueIndex && !m_shuffleVisited.contains(index)) {
            candidates.push_back(index);
        }
    }
    if (candidates.isEmpty()) {
        // Every other track has played this cycle. Repeat-all reshuffles from a
        // clean slate; otherwise the shuffle is exhausted.
        if (m_repeatMode != RepeatMode::All) {
            return -1;
        }
        m_shuffleVisited.clear();
        m_shuffleVisited.insert(m_queueIndex);
        for (int index = 0; index < size; ++index) {
            if (index != m_queueIndex) {
                candidates.push_back(index);
            }
        }
    }
    const int pick = std::uniform_int_distribution<int>(0, static_cast<int>(candidates.size()) - 1)(m_random);
    return candidates.at(pick);
}

void PlayerCore::commitInjectedLocalTrack(const Track &track, const QString &playbackPath,
                                          bool notifyScrobbler, bool startPaused, bool userInitiated,
                                          bool recordHistory, const PlaybackStartPlan &plan, quint64 timingAttempt)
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
    const quint64 commandGen = m_playbackCommandGeneration;
    currentIndexChanged(m_queueIndex, userInitiated);
    playNextRangeChanged();
    if (m_playbackCommandGeneration != commandGen
        || m_queueIndex < 0 || m_queueIndex >= m_queue.size()
        || m_queue.at(m_queueIndex).queueOccurrenceId != occurrence.queueOccurrenceId) {
        return;
    }
    ++m_playbackCommandGeneration;
    releaseActiveLease();
    releasePreparedLease();
    mintPlayInstance(occurrence.queueOccurrenceId, muzaiten::PlayInstanceState::Pending, 0);
    startTrack(m_queue.at(m_queueIndex), playbackPath, notifyScrobbler, startPaused, plan, timingAttempt);
}

bool PlayerCore::isPendingInjectedServiceCurrent(quint64 generation, const QString &occurrenceId) const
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

void PlayerCore::clearMatchingPendingInjectedServiceStart(quint64 generation, const QString &occurrenceId)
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
    const Track &track, bool radioPick, bool userInitiated, bool recordHistory, bool endSessionAsSkipped, quint64 timingAttempt)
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
    QString routedExtensionId;
    QString routedConnectionId = pending.occurrence.extensionConnectionId;
    QString routedMediaPath = pending.occurrence.path;
    if (const auto route = m_mediaResolver->trackRoute(pending.occurrence)) {
        if (!m_mediaResolver->playbackWaitReason(pending.occurrence, *route).isEmpty()) {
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
        if (!route->uri.isEmpty()) routedMediaPath = route->uri;
    } else if (const auto ref = MediaRef::fromUri(pending.occurrence.path)) {
        routedExtensionId = ref->extensionId;
    }
    const PlaybackSourceKey resolvedSourceKey{routedExtensionId, routedConnectionId};
    const bool sourceOpenBeforeResolve = resolvedSourceKey.valid()
        && m_sourceBreaker.isOpen(resolvedSourceKey, monotonicNowMs());
    if (sourceOpenBeforeResolve && !pending.userInitiated) {
        m_pendingInjectedServiceStart.reset();
        m_transientExcludePaths.unite(pending.excludePaths);
        m_transientExcludePaths.insert(pending.occurrence.path);
        m_pendingTrippedSourceKey = resolvedSourceKey;
        m_pendingTrippedTrack = pending.occurrence;
        if (m_skipInProgress) {
            if (syncOutcome) *syncOutcome = InjectedAdmission::Skipped;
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
    const quint64 generation = pending.startGeneration;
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
                    if (!resolver->playbackWaitReason(occurrence, *liveRoute).isEmpty()) {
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
                if (!result.ok() && result.error.code == QStringLiteral("connections_loading")) {
                    guard->m_waitingInjectedStart = true;
                    if (liveOutcome) *liveOutcome = InjectedAdmission::Deferred;
                    return;
                }
                const PendingInjectedServiceStart failed = *std::exchange(guard->m_pendingInjectedServiceStart, std::nullopt);
                const QString code = !result.ok() && !result.error.code.isEmpty()
                    ? result.error.code : QStringLiteral("resolve_failed");
                const QString reason = !result.ok() ? result.error.reason : QString{};
                const QString message = !result.ok() && !result.error.message.isEmpty()
                    ? result.error.message
                    : QStringLiteral("Extension media is unavailable or its stream handle has expired");
                if (!result.ok() && result.error.code == QStringLiteral("storage_unavailable")) {
                    if (resolvedSourceKey.valid()) {
                        guard->m_sourceBreaker.recordFailure(
                            resolvedSourceKey, code, reason, message, result.error.retryAfterMs,
                            guard->monotonicNowMs(), halfOpenProbe);
                    }
                    guard->trackStartSkipped(occurrence, result.error.message.isEmpty()
                        ? QStringLiteral("Extension report storage is unavailable") : result.error.message, {});
                    if (liveOutcome) *liveOutcome = InjectedAdmission::Declined;
                    guard->stop();
                    return;
                }
                if (!result.ok() && (result.error.code == QStringLiteral("needs_sign_in")
                                     || result.error.code == QStringLiteral("auth_expired")
                                     || result.error.code == QStringLiteral("choose_account")
                                     || result.error.code == QStringLiteral("extension_disabled"))) {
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
                guard->m_transientExcludePaths.unite(failed.excludePaths);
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
                guard->m_transientExcludePaths.unite(current.excludePaths);
                if (liveOutcome && guard->m_skipInProgress) {
                    *liveOutcome = InjectedAdmission::Skipped;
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
    m_sessionTracker->stage(pending.occurrence, source, m_startUserInitiated, ++m_playbackSessionGeneration);
    const auto event = m_sessionTracker->prepareDurableStart();
    const PlayerCoreGuard guard{this, m_alive.token()};
    auto *resolver = m_mediaResolver;
    const quint64 generation = pending.startGeneration;
    const Track occurrence = pending.occurrence;
    const auto inAdmitCall = std::make_shared<bool>(true);
    PlaybackTiming::mark(source.timingAttempt, "durable-start-submitted");
    resolver->admitPlayback(event, [guard, resolver, inAdmitCall, syncOutcome, event, generation, occurrence,
                                    source = std::move(source)](bool ok, QString problem) {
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
        if (!ok || !problem.isEmpty() || !guard->sourceUsable(source)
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
                                                             QStringLiteral("lease_unavailable"));
            }
            guard->trackStartSkipped(occurrence, !problem.isEmpty() ? problem
                : !ok ? QStringLiteral("Extension report storage is unavailable")
                      : QStringLiteral("Extension stream source is unavailable"), {});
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
    const quint64 expectedStartGeneration = pending.startGeneration;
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
            m_transientExcludePaths.unite(pending.excludePaths);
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
    const quint64 commandGen = m_playbackCommandGeneration;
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
        || m_queueIndex < 0 || m_queueIndex >= m_queue.size()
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
                       /*startPaused=*/false, {}, /*stagedStart=*/false, durableStart);
    return InjectedAdmission::Started;
}

PlayerCore::InjectedAdmission PlayerCore::applyInjectedAutoNext(
    AutoNext next, bool userInitiated, bool recordHistory, bool endSessionAsSkipped,
    bool enterSkipCascade, quint64 timingAttempt)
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
        if (track.path.isEmpty()) {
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
                if (replacement.injected.path.isEmpty()) {
                    if (replacement.index >= 0 && replacement.index < m_queue.size()) {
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

        const QString playbackPath = resolvePath(track);
        if (playbackPath.isEmpty()) {
            trackUnresolvable(track);
            return failSkipped(track);
        }

        if (isDsdTrack(track) && m_skipDsdTakeoverBlock) {
            trackStartSkipped(track, QStringLiteral("DSD device takeover was declined for this queue block"), {});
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
            if (replacement.injected.path.isEmpty()) {
                if (replacement.index >= 0 && replacement.index < m_queue.size()) {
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
                               bool endSessionAsSkipped, quint64 timingAttempt)
{
    if (!next.injected.path.isEmpty()) {
        // Library-wide or radio injection: run admission checks before
        // committing radio state or appending the track to the queue.
        return applyInjectedAutoNext(next, userInitiated, /*recordHistory=*/true,
                                     endSessionAsSkipped, /*enterSkipCascade=*/true, timingAttempt)
            != InjectedAdmission::Declined;
    }
    if (next.index >= 0 && next.index < m_queue.size()) {
        if (blockServiceStart(m_queue.at(next.index), {true, false, false, timingAttempt}, purpose,
                              false, userInitiated, RouteWait::Kind::AutoNext, endSessionAsSkipped)) return true;
        if (endSessionAsSkipped) {
            m_sessionTracker->end(PlaybackSessionEvent::EndReason::Skipped);
        }
        // A plain non-shuffle step to the very next row consumes the play-next
        // region in order; every other move (shuffle pick, remembered retrace,
        // repeat-all wrap) is a jump that must collapse the region so the rows it
        // skips over aren't spuriously badged as "play next".
        const bool linearConsume = m_shuffleMode == ShuffleMode::Off && next.index == m_queueIndex + 1;
        recordForwardStep(m_queueIndex, next.index);
        if (!linearConsume) {
            m_playNextInsertIndex = -1;
        }
        playAt(next.index, true, false, false, userInitiated, purpose, timingAttempt);
        return true;
    }
    return false;
}

void PlayerCore::markVisited(int index)
{
    if (index >= 0 && index < m_queue.size()) {
        m_shuffleVisited.insert(index);
    }
}

void PlayerCore::pushHistory(int index)
{
    if (index >= 0 && index < m_queue.size()) {
        m_shuffleHistory.push_back(index);
    }
}

void PlayerCore::recordForwardStep(int fromIndex, int toIndex)
{
    pushHistory(fromIndex);
    // If the move matches the trail's top, it's a remembered Next: consume it.
    // Otherwise it's a fresh pick that diverges from the trail, which is no longer
    // valid forward navigation, so discard it.
    if (!m_shuffleForward.isEmpty()
        && std::clamp(m_shuffleForward.last(), 0, static_cast<int>(m_queue.size()) - 1) == toIndex) {
        m_shuffleForward.removeLast();
    } else {
        m_shuffleForward.clear();
    }
}

void PlayerCore::playShuffleJump(int index, quint64 timingAttempt)
{
    // An internal shuffle jump is never a linear consume: force the play-next
    // region to collapse to the new current+1 (playAt's stale-collapse will turn
    // the -1 sentinel into queueIndex+1) so the rows between the old and new
    // positions aren't badged. The forward trail is intentionally preserved.
    if (blockServiceStart(m_queue.at(index), {true, false, false, timingAttempt}, ResolvePurpose::Play,
                          false, true)) return;
    m_playNextInsertIndex = -1;
    playAt(index, true, false, false, true, ResolvePurpose::Play, timingAttempt);
}

void PlayerCore::refreshShuffleForManualPick(int previousIndex, int selectedIndex)
{
    if (m_shuffleMode == ShuffleMode::Off) {
        m_shuffleForward.clear();
        return;
    }
    if (previousIndex >= 0 && previousIndex < m_queue.size() && previousIndex != selectedIndex) {
        m_shuffleHistory.push_back(previousIndex);
    }
    m_shuffleForward.clear();
    m_shuffleVisited.clear();
    if (selectedIndex >= 0 && selectedIndex < m_queue.size()) {
        m_shuffleVisited.insert(selectedIndex);
    }
}

void PlayerCore::resetShuffleState()
{
    m_shuffleHistory.clear();
    m_shuffleForward.clear();
    m_shuffleVisited.clear();
    ++m_shufflePoolVersion;
    if (m_queueIndex >= 0 && m_queueIndex < m_queue.size()) {
        m_shuffleVisited.insert(m_queueIndex);
    }
}

void PlayerCore::remapShuffleStateByOccurrence(const QVector<QString> &oldOrder)
{
    QHash<QString, int> newIndexByOcc;
    newIndexByOcc.reserve(m_queue.size());
    for (int i = 0; i < m_queue.size(); ++i) {
        newIndexByOcc.insert(m_queue.at(i).queueOccurrenceId, i);
    }
    if (!m_preparedOccurrenceId.isEmpty()) {
        m_preparedNext.index = newIndexByOcc.value(m_preparedOccurrenceId, -1);
    }
    QSet<int> remappedVisited;
    for (int oldIdx : m_shuffleVisited) {
        if (oldIdx >= 0 && oldIdx < oldOrder.size()) {
            const auto it = newIndexByOcc.constFind(oldOrder.at(oldIdx));
            if (it != newIndexByOcc.cend()) remappedVisited.insert(it.value());
        }
    }
    if (m_queueIndex >= 0 && m_queueIndex < m_queue.size()) {
        remappedVisited.insert(m_queueIndex);
    }
    m_shuffleVisited = std::move(remappedVisited);

    QVector<int> remappedHistory;
    remappedHistory.reserve(m_shuffleHistory.size());
    for (int oldIdx : m_shuffleHistory) {
        if (oldIdx >= 0 && oldIdx < oldOrder.size()) {
            const auto it = newIndexByOcc.constFind(oldOrder.at(oldIdx));
            if (it != newIndexByOcc.cend()) remappedHistory.push_back(it.value());
        }
    }
    m_shuffleHistory = std::move(remappedHistory);

    QVector<int> remappedForward;
    remappedForward.reserve(m_shuffleForward.size());
    for (int oldIdx : m_shuffleForward) {
        if (oldIdx >= 0 && oldIdx < oldOrder.size()) {
            const auto it = newIndexByOcc.constFind(oldOrder.at(oldIdx));
            if (it != newIndexByOcc.cend()) remappedForward.push_back(it.value());
        }
    }
    m_shuffleForward = std::move(remappedForward);
}

void PlayerCore::stageExistingAutoNext(const AutoNext &next)
{
    if (next.injected.path.isEmpty() && next.index >= 0 && next.index < m_queue.size()) {
        const Track candidate = m_queue.at(next.index);
        if (blockServiceStart(candidate, {false, true, true}, ResolvePurpose::Play,
                              false, false, RouteWait::Kind::StagedAutoNext)) return;
        const bool extension = candidate.hasServiceSource();
        const QString candidatePath = extension ? candidate.path : resolvePath(candidate);
        const PlaybackStartPlan plan = m_playbackStartPlanner
            ? m_playbackStartPlanner(candidate) : PlaybackStartPlan{};
        if (candidatePath.isEmpty()
            || isDsdTrack(m_currentTrack)
            || isDsdTrack(candidate)
            || plan.action != PlaybackStartPlan::Action::Normal) {
            m_pendingStagedStartPath.clear();
            m_backend->stop();
            return;
        }

        m_backend->setOutputMode(PlaybackBackend::OutputMode::Normal);
        const bool linearConsume = m_shuffleMode == ShuffleMode::Off
            && next.index == m_queueIndex + 1;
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
            m_activePlaybackDetachedByReset = false;
            m_sessionTracker->stage(candidate, m_activeSource, false, ++m_playbackSessionGeneration);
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
    const bool occurrenceUsable = target >= 0 && target < m_queue.size()
        && !m_preparedOccurrenceId.isEmpty()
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
        && m_repeatMode != RepeatMode::One && !stopAfterThisTrack) {
        // When mode or provider state changed after preloading, reconcile the
        // effective successor once: keep the armed gapless handoff if the exact
        // same usable occurrence still governs, otherwise bind the fallback to
        // the current queue/mode/provider state so synchronous completion
        // callbacks cannot make it apply stale picks.
        m_preparedContext.reset();
        const AutoNext resolved = decideAutoNext();
        if (resolved.injected.path.isEmpty() && resolved.index == target) {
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
    const quint64 playbackGenBefore = m_playbackCommandGeneration;
    const quint64 queueResetGenBefore = m_queueResetGeneration;
    const QString expectedOccurrenceId = m_preparedOccurrenceId;
    const quint64 providerRevBefore = m_providerRevision;
    if (!m_currentTrack.path.isEmpty()) {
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
    const bool stillArmed = committedTarget >= 0 && committedTarget < m_queue.size()
        && !expectedOccurrenceId.isEmpty()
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
    // Mirror applyAutoNext: only a plain non-shuffle step to the next row consumes
    // the play-next region; a shuffle pick, remembered retrace or repeat-all wrap
    // is a jump that collapses it (so skipped rows aren't badged "play next").
    const bool linearConsume = m_shuffleMode == ShuffleMode::Off && committedTarget == m_queueIndex + 1;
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
    if (!service) prepareNext();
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
    if (m_queue.isEmpty() || m_queueIndex < 0) {
        releasePreparedLease();
        disarmStopAfter(/*restoreGaplessPreparation=*/false);
        m_pendingStagedStartPath.clear();
        m_backend->stop();
        return;
    }
    // The backend reported the current track played out to its natural end.
    const quint64 playbackGenBefore = m_playbackCommandGeneration;
    const quint64 queueResetGenBefore = m_queueResetGeneration;
    if (emitFinishedSignal && !m_currentTrack.path.isEmpty()) {
        trackFinished(m_currentTrack);
    }
    if (m_playbackCommandGeneration != playbackGenBefore) {
        return;
    }
    if (m_queueResetGeneration != queueResetGenBefore || m_queue.isEmpty() || m_queueIndex < 0) {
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
        if (m_repeatMode == RepeatMode::One) {
            next = {m_queueIndex, {}};
        }
        disarmStopAfter(/*restoreGaplessPreparation=*/false);
        if (next.injected.path.isEmpty() && next.index >= 0 && next.index < m_queue.size()) {
            stageExistingAutoNext(next);
        } else {
            m_pendingStagedStartPath.clear();
            m_backend->stop();
        }
        stopAfterTriggered();
        return;
    }
    if (m_repeatMode == RepeatMode::One) {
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
        && (preResolved->target.injected.path.isEmpty()
            ? (preResolved->target.index < 0 || preResolved->target.index < m_queue.size())
            : ((preResolved->target.injected.hasServiceSource()
                    ? (m_mediaResolver != nullptr
                       && (m_mediaResolver->trackRoute(preResolved->target.injected).has_value()
                           || MediaRef::fromUri(preResolved->target.injected.path).has_value()))
                    : !resolvePath(preResolved->target.injected).isEmpty())
                && std::ranges::none_of(m_queue, [&preResolved](const Track &track) {
                       return track.path == preResolved->target.injected.path;
                   })));
    const AutoNext target = preResolvedCurrent
        ? validatedRadioAutoNext(std::move(preResolved->target))
        : boundaryAutoNext();
    if (target.index >= 0 || !target.injected.path.isEmpty()) {
        const bool service = target.injected.path.isEmpty() && target.index >= 0 && target.index < m_queue.size()
            && m_queue.at(target.index).hasServiceSource();
        if (applyAutoNext(target, /*userInitiated=*/false,
                          service ? ResolvePurpose::Revalidate : ResolvePurpose::Play)) {
            return;
        }
    }
    // End of queue: tear the pipeline down so hasSource() is false and
    // the output device is freed. A later Play will restart cleanly.
    releasePreparedLease();
    disarmStopAfter(/*restoreGaplessPreparation=*/false);
    m_pendingStagedStartPath.clear();
    transitionPlayInstanceState(muzaiten::PlayInstanceState::Ended);
    m_backend->stop();
}
