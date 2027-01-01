#include "player/PlaybackSessionTracker.h"

#include "native/Crypto.h"

#include <algorithm>
#include <cassert>
#include <chrono>

namespace {
// A position report can reach the tracker this far ahead of its clock.
constexpr std::int64_t kReportToleranceMs = 50;
// Playing time that one late report leaves for the reports after it.
constexpr std::int64_t kMaxUnclaimedMs = 2000;
// How long a report from the outgoing track can trail a gapless change.
constexpr std::int64_t kGaplessTrailMs = 1500;

std::string kindName(PlaybackSessionEvent::Kind kind)
{
    using Kind = PlaybackSessionEvent::Kind;
    switch (kind) {
    case Kind::Started: return "started";
    case Kind::Paused: return "paused";
    case Kind::Resumed: return "resumed";
    case Kind::Seeked: return "seeked";
    case Kind::StallStarted: return "stall_started";
    case Kind::StallEnded: return "stall_ended";
    case Kind::Progress: return "progress";
    case Kind::Ended: return "ended";
    }
    return {};
}
std::string reasonName(PlaybackSessionEvent::EndReason reason)
{
    using Reason = PlaybackSessionEvent::EndReason;
    switch (reason) {
    case Reason::None: return {};
    case Reason::Natural: return "natural";
    case Reason::Skipped: return "skipped";
    case Reason::Stopped: return "stopped";
    case Reason::Replaced: return "replaced";
    case Reason::Error: return "error";
    case Reason::Shutdown: return "shutdown";
    case Reason::Interrupted: return "interrupted";
    case Reason::ResolveFailed: return "resolve_failed";
    case Reason::Disabled: return "disabled";
    }
    return {};
}
}

muzaiten::native::Json PlaybackSessionEvent::toJson() const
{
    using muzaiten::native::Json;
    Json result{
        {"session", sessionId},
        {"event_seq", static_cast<std::int64_t>(eventSeq)},
        {"kind", kindName(kind)},
        {"media_uri", trackPath},
        {"report_context", reportContext.is_object() ? reportContext : Json::object()},
        {"at_ms", atMs},
        {"position_ms", positionMs},
        {"audible_ms", audibleMs},
        {"accounting_method", accountingMethod},
        {"recovered", recovered},
    };
    if (!occurrenceId.empty()) {
        result["occurrence"] = occurrenceId;
        result["occurrence_id"] = occurrenceId;
    }
    if (sessionGeneration) result["session_generation"] = static_cast<std::int64_t>(sessionGeneration);
    if (!connectionId.empty()) {
        result["connection"] = connectionId;
        if (connectionGeneration > 0)
            result["generation"] = connectionGeneration;
    }
    if (!leaseCorrelation.empty()) result["lease"] = leaseCorrelation;
    if (!listingId.empty()) result["listing"] = listingId;
    if (!requestedRendition.isEmpty() || !actualRendition.isEmpty()) {
        Json rendition = Json::object();
        if (!requestedRendition.isEmpty()) rendition["requested"] = requestedRendition.toJson();
        if (!actualRendition.isEmpty()) rendition["actual"] = actualRendition.toJson();
        result["rendition"] = std::move(rendition);
    }
    if (!listenId.empty()) result["listen_id"] = listenId;
    if (kind == Kind::Started) {
        result["user_initiated"] = userInitiated;
        if (!gaplessFrom.empty()) result["gapless_from"] = gaplessFrom;
        if (prospectiveStart) result["prospective"] = true;
    }
    if (kind == Kind::Seeked) result["from_ms"] = seekFromMs;
    if (kind == Kind::Ended) result["reason"] = reasonName(endReason);
    if (!error.empty()) result["error"] = error;
    return result;
}

PlaybackSessionTracker::PlaybackSessionTracker() = default;

void PlaybackSessionTracker::setClock(Clock monotonicClock, Clock wallClock)
{
    m_monotonicClock = std::move(monotonicClock);
    m_wallClock = std::move(wallClock);
    m_monotonicValid = false;
    m_gaplessValid = false;
    m_clock.invalidate();
    m_gaplessElapsed.invalidate();
}

std::int64_t PlaybackSessionTracker::wallNowMs() const
{
    if (m_wallClock) return m_wallClock();
    if (m_monotonicClock) return m_monotonicClock();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

void PlaybackSessionTracker::startMonotonicClock()
{
    m_unclaimedMs = 0;
    if (m_monotonicClock) {
        m_monotonicStartMs = m_monotonicClock();
        m_monotonicValid = true;
    } else {
        m_clock.start();
    }
}

std::int64_t PlaybackSessionTracker::restartMonotonicClock()
{
    if (m_monotonicClock) {
        const std::int64_t now = m_monotonicClock();
        const std::int64_t elapsed = m_monotonicValid ? std::max<std::int64_t>(0, now - m_monotonicStartMs) : 0;
        m_monotonicStartMs = now;
        m_monotonicValid = true;
        return elapsed;
    }
    return m_clock.isValid() ? m_clock.restart() : 0;
}

void PlaybackSessionTracker::startGaplessClock()
{
    if (m_monotonicClock) {
        m_gaplessStartMs = m_monotonicClock();
        m_gaplessValid = true;
    } else {
        m_gaplessElapsed.start();
    }
}

std::optional<std::int64_t> PlaybackSessionTracker::gaplessElapsedMs() const
{
    if (m_monotonicClock) {
        if (!m_gaplessValid) return std::nullopt;
        return std::max<std::int64_t>(0, m_monotonicClock() - m_gaplessStartMs);
    }
    if (!m_gaplessElapsed.isValid()) return std::nullopt;
    return m_gaplessElapsed.elapsedMs();
}

void PlaybackSessionTracker::applySource(const PlayableSource &source)
{
    m_event.reportContext = source.reportContext;
    m_event.connectionId = !source.connectionId.empty() ? source.connectionId : source.lease.connectionId;
    m_event.connectionGeneration = source.connectionGeneration > 0 ? source.connectionGeneration : source.lease.connectionGeneration;
    if (source.lease.valid() && m_event.leaseCorrelation.empty())
        m_event.leaseCorrelation = muzaiten::native::randomUuidV4();
    if (!source.listingId.empty()) m_event.listingId = source.listingId;
    m_event.requestedRendition = source.requestedRendition;
    m_event.actualRendition = source.actualRendition;
}

void PlaybackSessionTracker::stage(const Track &track, const muzaiten::native::Json &context, bool userInitiated, std::uint64_t sessionGeneration)
{
    PlayableSource source;
    source.reportContext = context;
    source.listingId = track.extensionListingId;
    source.connectionId = track.extensionConnectionId;
    stage(track, source, userInitiated, sessionGeneration);
}

void PlaybackSessionTracker::stage(const Track &track, const PlayableSource &source, bool userInitiated, std::uint64_t sessionGeneration)
{
    end(PlaybackSessionEvent::EndReason::Replaced);
    m_event = {};
    m_stagedTrackPath = track.path;
    m_event.trackPath = source.mediaPath.empty() ? track.path : source.mediaPath;
    m_event.occurrenceId = track.queueOccurrenceId;
    m_event.listingId = track.extensionListingId;
    m_event.sessionGeneration = sessionGeneration;
    m_event.userInitiated = userInitiated;
    applySource(source);
    m_lastPosition = -1;
    m_lastProgress = 0;
    m_gaplessPrevPositionMs = -1;
    m_staged = true;
    m_pendingSeek = false;
    m_awaitingGaplessBaseline = false;
    m_outputSwitch = false;
    startMonotonicClock();
}

void PlaybackSessionTracker::begin(const std::string &gaplessFrom)
{
    if (!m_staged || m_started) return;
    m_event.sessionId = muzaiten::native::randomUuidV4();
    m_event.gaplessFrom = gaplessFrom;
    m_started = true;
    emitEvent(PlaybackSessionEvent::Kind::Started);
}

PlaybackSessionEvent PlaybackSessionTracker::prepareDurableStart(bool userResume)
{
    assert(m_staged && !m_started);
    if (userResume) m_event.userInitiated = true;
    m_admitting = true;
    m_started = true;
    m_event.sessionId = muzaiten::native::randomUuidV4();
    m_event.kind = PlaybackSessionEvent::Kind::Started;
    m_event.atMs = wallNowMs();
    ++m_event.eventSeq;
    return m_event;
}

void PlaybackSessionTracker::publishDurableStart(const PlaybackSessionEvent &event)
{
    m_admitting = false;
    m_admittedConnection = event.connectionId;
    auto published = event;
    published.alreadyDurable = true;
    eventReady(published);
}

std::optional<PlaybackReportScope> PlaybackSessionTracker::admittedReportScope(
    const Track &track, const std::string &routedPath) const
{
    if (!m_admittedConnection || !m_started || m_event.occurrenceId != track.queueOccurrenceId)
        return std::nullopt;
    const bool pathMatches = m_event.trackPath == track.path
        || (!m_stagedTrackPath.empty() && m_stagedTrackPath == track.path)
        || (!routedPath.empty() && m_event.trackPath == routedPath);
    if (!pathMatches) return std::nullopt;
    return PlaybackReportScope{m_event.sessionId, *m_admittedConnection};
}

void PlaybackSessionTracker::discardDurableStart(const std::string &sessionId)
{
    if (!sessionId.empty() && (!m_admitting || m_event.sessionId != sessionId)) {
        return;
    }
    m_started = false;
    end(PlaybackSessionEvent::EndReason::Error);
}

void PlaybackSessionTracker::settleAdmittedStart(const PlaybackSessionEvent &started,
                                                 PlaybackSessionEvent::EndReason reason,
                                                 const std::string &error)
{
    PlaybackSessionEvent terminal;
    if (m_admitting && m_event.sessionId == started.sessionId) {
        m_event.endReason = reason;
        m_event.error = error;
        m_event.kind = PlaybackSessionEvent::Kind::Ended;
        m_event.atMs = wallNowMs();
        ++m_event.eventSeq;
        terminal = m_event;
        terminal.alreadyDurable = false;
        m_started = false;
        m_stagedTrackPath.clear();
        m_admittedConnection.reset();
        m_admitting = false;
        m_staged = false;
        m_awaitingGaplessBaseline = false;
        m_outputSwitch = false;
    } else {
        terminal = started;
        terminal.kind = PlaybackSessionEvent::Kind::Ended;
        terminal.endReason = reason;
        terminal.error = error;
        terminal.alreadyDurable = false;
        terminal.positionMs = 0;
        terminal.audibleMs = 0;
        terminal.atMs = wallNowMs();
        terminal.eventSeq = started.eventSeq + 1;
    }
    eventReady(terminal);
}

void PlaybackSessionTracker::gapless(const Track &track, const muzaiten::native::Json &context, std::uint64_t sessionGeneration)
{
    PlayableSource source;
    source.reportContext = context;
    source.listingId = track.extensionListingId;
    source.connectionId = track.extensionConnectionId;
    gapless(track, source, sessionGeneration);
}

PlaybackSessionEvent PlaybackSessionTracker::prepareGaplessStart(
    const Track &track, const PlayableSource &source, std::uint64_t generation) const
{
    PlaybackSessionTracker successor;
    successor.setClock(m_monotonicClock, m_wallClock);
    successor.stage(track, source, false, generation);
    successor.m_event.prospectiveStart = true;
    successor.m_event.gaplessFrom = currentSessionId();
    return successor.prepareDurableStart();
}

void PlaybackSessionTracker::gapless(const Track &track, const PlayableSource &source, std::uint64_t sessionGeneration,
                                     const PlaybackSessionEvent *admitted)
{
    const std::string previous = m_started ? m_event.sessionId : std::string();
    const std::int64_t prevPosition = std::max(m_lastPosition, m_event.positionMs);
    end(PlaybackSessionEvent::EndReason::Natural);
    stage(track, source, false, sessionGeneration);
    m_gaplessPrevPositionMs = prevPosition;
    m_awaitingGaplessBaseline = true;
    startGaplessClock();
    m_lastPosition = -1;
    if (admitted) {
        m_event = *admitted;
        m_started = true;
        publishDurableStart(*admitted);
    } else {
        begin(previous);
    }
}

void PlaybackSessionTracker::recordResolveFailed(const Track &track, const std::string &errorCode,
                                                 const MediaRendition &requestedRendition,
                                                 const std::string &connectionId, std::int64_t connectionGeneration,
                                                 bool userInitiated, std::uint64_t sessionGeneration,
                                                 const std::string &mediaPath)
{
    PlaybackSessionEvent terminal;
    terminal.sessionId = muzaiten::native::randomUuidV4();
    terminal.eventSeq = 1;
    terminal.kind = PlaybackSessionEvent::Kind::Ended;
    terminal.trackPath = mediaPath.empty() ? track.path : mediaPath;
    terminal.occurrenceId = track.queueOccurrenceId;
    terminal.listingId = track.extensionListingId;
    terminal.sessionGeneration = sessionGeneration;
    terminal.connectionId = connectionId;
    terminal.connectionGeneration = connectionGeneration;
    terminal.requestedRendition = requestedRendition;
    terminal.userInitiated = userInitiated;
    terminal.endReason = PlaybackSessionEvent::EndReason::ResolveFailed;
    terminal.error = errorCode.empty() ? "resolve_failed" : errorCode;
    terminal.atMs = wallNowMs();
    terminal.positionMs = 0;
    terminal.audibleMs = 0;
    eventReady(terminal);
}

void PlaybackSessionTracker::beginOutputSwitch(std::int64_t positionMs)
{
    if (!m_staged) return;
    m_outputSwitch = true;
    m_pendingSeek = true;
    if (positionMs >= 0) {
        m_lastPosition = positionMs;
        m_event.positionMs = positionMs;
    }
    startMonotonicClock();
}

void PlaybackSessionTracker::updateSource(const PlayableSource &source)
{
    if (!m_staged) return;
    applySource(source);
}

void PlaybackSessionTracker::finishOutputSwitch(std::int64_t positionMs)
{
    if (!m_staged) return;
    m_outputSwitch = false;
    m_pendingSeek = true;
    if (positionMs >= 0) {
        m_lastPosition = positionMs;
        m_event.positionMs = positionMs;
    }
    startMonotonicClock();
}

bool PlaybackSessionTracker::attachListenId(const std::string &sessionId, const std::string &listenId)
{
    if (!m_started || sessionId.empty() || listenId.empty() || m_event.sessionId != sessionId)
        return false;
    if (!m_event.listenId.empty()) return m_event.listenId == listenId;
    m_event.listenId = listenId;
    return true;
}

void PlaybackSessionTracker::stateChanged(PlaybackBackend::State state)
{
    const auto previous = m_state;
    m_state = state;
    startMonotonicClock();
    if (m_outputSwitch || m_admitting || !m_started || previous == state) return;
    if (state == PlaybackBackend::State::Paused) emitEvent(PlaybackSessionEvent::Kind::Paused);
    else if (state == PlaybackBackend::State::Buffering) emitEvent(PlaybackSessionEvent::Kind::StallStarted);
    else if (state == PlaybackBackend::State::Playing) {
        emitEvent(previous == PlaybackBackend::State::Buffering
                      ? PlaybackSessionEvent::Kind::StallEnded : PlaybackSessionEvent::Kind::Resumed);
    }
}

void PlaybackSessionTracker::sample(std::int64_t positionMs)
{
    if (!m_staged || m_admitting || m_outputSwitch || positionMs < 0) return;
    const std::int64_t elapsed = restartMonotonicClock();
    if (m_awaitingGaplessBaseline) {
        // Ignore a trailing position poll left over from the outgoing track at
        // the gapless boundary, and accept the successor's initial position
        // without emitting a spurious seek. A trailing poll sits near the end
        // of the outgoing track and ahead of what the successor can have played.
        const std::int64_t sinceBoundary = gaplessElapsedMs().value_or(elapsed);
        const std::int64_t trailStart = std::max(m_gaplessPrevPositionMs - kGaplessTrailMs, m_gaplessPrevPositionMs / 2);
        if (sinceBoundary < kGaplessTrailMs && m_gaplessPrevPositionMs > 0 && positionMs >= trailStart
            && positionMs > sinceBoundary + kReportToleranceMs) {
            return;
        }
        // Keep the baseline window open across a synthetic 0 ms timeline reset
        // emitted right after gapless(), until the successor's clock produces
        // its first non-zero position sample.
        if (positionMs == 0) {
            m_lastPosition = 0;
            m_event.positionMs = 0;
            return;
        }
        m_awaitingGaplessBaseline = false;
        m_unclaimedMs = std::clamp<std::int64_t>(sinceBoundary - positionMs, 0, kMaxUnclaimedMs);
        m_lastPosition = positionMs;
        m_event.positionMs = positionMs;
        if (m_state == PlaybackBackend::State::Playing && positionMs > 0
            && positionMs <= sinceBoundary + kGaplessTrailMs) {
            m_event.audibleMs += std::min(positionMs, sinceBoundary + kReportToleranceMs);
            if (m_event.audibleMs - m_lastProgress >= 15000) {
                m_lastProgress = m_event.audibleMs;
                emitEvent(PlaybackSessionEvent::Kind::Progress);
            }
        }
        return;
    }
    const std::int64_t delta = m_lastPosition >= 0 ? positionMs - m_lastPosition : 0;
    const std::int64_t previous = m_lastPosition;
    m_lastPosition = positionMs;
    m_event.positionMs = positionMs;
    if (m_pendingSeek) { m_pendingSeek = false; return; }
    if (m_state != PlaybackBackend::State::Playing || previous < 0) return;
    // A late report leaves playing time unclaimed. The next one can arrive on
    // time and then covers more of the track than the clock since the late one.
    const std::int64_t playedMs = elapsed + m_unclaimedMs;
    if (delta < 0 || delta > playedMs + kReportToleranceMs) {
        m_unclaimedMs = 0;
        if (m_started) {
            m_event.seekFromMs = previous;
            emitEvent(PlaybackSessionEvent::Kind::Seeked);
        }
        return;
    }
    m_unclaimedMs = std::clamp<std::int64_t>(playedMs - delta, 0, kMaxUnclaimedMs);
    if (delta == 0) return;
    begin();
    m_event.audibleMs += delta;
    if (m_event.audibleMs - m_lastProgress >= 15000) {
        m_lastProgress = m_event.audibleMs;
        emitEvent(PlaybackSessionEvent::Kind::Progress);
    }
}

void PlaybackSessionTracker::seek(std::int64_t fromMs, std::int64_t toMs)
{
    m_awaitingGaplessBaseline = false;
    m_pendingSeek = true;
    m_event.seekFromMs = fromMs;
    m_event.positionMs = toMs;
    m_lastPosition = toMs;
    startMonotonicClock();
    if (m_started && !m_admitting && !m_outputSwitch) emitEvent(PlaybackSessionEvent::Kind::Seeked);
}

void PlaybackSessionTracker::end(PlaybackSessionEvent::EndReason reason, const std::string &error)
{
    std::optional<PlaybackSessionEvent> terminal;
    if (m_started && !m_admitting) ending();
    if (m_started && !m_admitting) {
        m_event.endReason = reason;
        m_event.error = error;
        m_event.kind = PlaybackSessionEvent::Kind::Ended;
        m_event.atMs = wallNowMs();
        ++m_event.eventSeq;
        terminal = m_event;
    }
    m_started = false;
    m_stagedTrackPath.clear();
    m_admittedConnection.reset();
    m_admitting = false;
    m_staged = false;
    m_awaitingGaplessBaseline = false;
    m_outputSwitch = false;
    if (terminal) {
        eventReady(*terminal);
    }
}

void PlaybackSessionTracker::emitEvent(PlaybackSessionEvent::Kind kind)
{
    m_event.kind = kind;
    m_event.atMs = wallNowMs();
    ++m_event.eventSeq;
    eventReady(m_event);
}
