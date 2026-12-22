#include "player/PlaybackSessionTracker.h"

#include "native/Crypto.h"

#include <algorithm>
#include <chrono>

namespace {
QString kindName(PlaybackSessionEvent::Kind kind)
{
    using Kind = PlaybackSessionEvent::Kind;
    switch (kind) {
    case Kind::Started: return QStringLiteral("started");
    case Kind::Paused: return QStringLiteral("paused");
    case Kind::Resumed: return QStringLiteral("resumed");
    case Kind::Seeked: return QStringLiteral("seeked");
    case Kind::StallStarted: return QStringLiteral("stall_started");
    case Kind::StallEnded: return QStringLiteral("stall_ended");
    case Kind::Progress: return QStringLiteral("progress");
    case Kind::Ended: return QStringLiteral("ended");
    }
    return {};
}
QString reasonName(PlaybackSessionEvent::EndReason reason)
{
    using Reason = PlaybackSessionEvent::EndReason;
    switch (reason) {
    case Reason::None: return {};
    case Reason::Natural: return QStringLiteral("natural");
    case Reason::Skipped: return QStringLiteral("skipped");
    case Reason::Stopped: return QStringLiteral("stopped");
    case Reason::Replaced: return QStringLiteral("replaced");
    case Reason::Error: return QStringLiteral("error");
    case Reason::Shutdown: return QStringLiteral("shutdown");
    case Reason::Interrupted: return QStringLiteral("interrupted");
    case Reason::ResolveFailed: return QStringLiteral("resolve_failed");
    case Reason::Disabled: return QStringLiteral("disabled");
    }
    return {};
}
}

QJsonObject PlaybackSessionEvent::toJson() const
{
    QJsonObject result{{QStringLiteral("session"), sessionId},
                       {QStringLiteral("event_seq"), static_cast<qint64>(eventSeq)},
                       {QStringLiteral("kind"), kindName(kind)},
                       {QStringLiteral("media_uri"), trackPath},
                       {QStringLiteral("report_context"), reportContext},
                       {QStringLiteral("at_ms"), atMs},
                       {QStringLiteral("position_ms"), positionMs},
                       {QStringLiteral("audible_ms"), audibleMs},
                       {QStringLiteral("accounting_method"), accountingMethod},
                       {QStringLiteral("recovered"), recovered}};
    if (!occurrenceId.isEmpty()) {
        result.insert(QStringLiteral("occurrence"), occurrenceId);
        result.insert(QStringLiteral("occurrence_id"), occurrenceId);
    }
    if (sessionGeneration) result.insert(QStringLiteral("session_generation"), static_cast<qint64>(sessionGeneration));
    if (!connectionId.isEmpty()) {
        result.insert(QStringLiteral("connection"), connectionId);
        if (connectionGeneration > 0)
            result.insert(QStringLiteral("generation"), connectionGeneration);
    }
    if (!leaseCorrelation.isEmpty()) result.insert(QStringLiteral("lease"), leaseCorrelation);
    if (!listingId.isEmpty()) result.insert(QStringLiteral("listing"), listingId);
    if (!requestedRendition.isEmpty() || !actualRendition.isEmpty()) {
        QJsonObject rendition;
        if (!requestedRendition.isEmpty()) rendition.insert(QStringLiteral("requested"), requestedRendition.toJson());
        if (!actualRendition.isEmpty()) rendition.insert(QStringLiteral("actual"), actualRendition.toJson());
        result.insert(QStringLiteral("rendition"), rendition);
    }
    if (!listenId.isEmpty()) result.insert(QStringLiteral("listen_id"), listenId);
    if (kind == Kind::Started) {
        result.insert(QStringLiteral("user_initiated"), userInitiated);
        if (!gaplessFrom.isEmpty()) result.insert(QStringLiteral("gapless_from"), gaplessFrom);
        if (prospectiveStart) result.insert(QStringLiteral("prospective"), true);
    }
    if (kind == Kind::Seeked) result.insert(QStringLiteral("from_ms"), seekFromMs);
    if (kind == Kind::Ended) result.insert(QStringLiteral("reason"), reasonName(endReason));
    if (!error.isEmpty()) result.insert(QStringLiteral("error"), error);
    return result;
}

PlaybackSessionTracker::PlaybackSessionTracker(QObject *parent) : QObject(parent) {}

void PlaybackSessionTracker::setClock(Clock monotonicClock, Clock wallClock)
{
    m_monotonicClock = std::move(monotonicClock);
    m_wallClock = std::move(wallClock);
    m_monotonicValid = false;
    m_gaplessValid = false;
    m_clock.invalidate();
    m_gaplessElapsed.invalidate();
}

qint64 PlaybackSessionTracker::wallNowMs() const
{
    if (m_wallClock) return m_wallClock();
    if (m_monotonicClock) return m_monotonicClock();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

void PlaybackSessionTracker::startMonotonicClock()
{
    if (m_monotonicClock) {
        m_monotonicStartMs = m_monotonicClock();
        m_monotonicValid = true;
    } else {
        m_clock.start();
    }
}

qint64 PlaybackSessionTracker::restartMonotonicClock()
{
    if (m_monotonicClock) {
        const qint64 now = m_monotonicClock();
        const qint64 elapsed = m_monotonicValid ? std::max<qint64>(0, now - m_monotonicStartMs) : 0;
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

std::optional<qint64> PlaybackSessionTracker::gaplessElapsedMs() const
{
    if (m_monotonicClock) {
        if (!m_gaplessValid) return std::nullopt;
        return std::max<qint64>(0, m_monotonicClock() - m_gaplessStartMs);
    }
    if (!m_gaplessElapsed.isValid()) return std::nullopt;
    return m_gaplessElapsed.elapsedMs();
}

void PlaybackSessionTracker::applySource(const PlayableSource &source)
{
    m_event.reportContext = source.reportContext;
    m_event.connectionId = !source.connectionId.isEmpty() ? source.connectionId : source.lease.connectionId;
    m_event.connectionGeneration = source.connectionGeneration > 0 ? source.connectionGeneration : source.lease.connectionGeneration;
    if (source.lease.valid() && m_event.leaseCorrelation.isEmpty())
        m_event.leaseCorrelation = QString::fromStdString(muzaiten::native::randomUuidV4());
    if (!source.listingId.isEmpty()) m_event.listingId = source.listingId;
    m_event.requestedRendition = source.requestedRendition;
    m_event.actualRendition = source.actualRendition;
}

void PlaybackSessionTracker::stage(const Track &track, const QJsonObject &context, bool userInitiated, quint64 sessionGeneration)
{
    PlayableSource source;
    source.reportContext = context;
    source.listingId = track.extensionListingId;
    source.connectionId = track.extensionConnectionId;
    stage(track, source, userInitiated, sessionGeneration);
}

void PlaybackSessionTracker::stage(const Track &track, const PlayableSource &source, bool userInitiated, quint64 sessionGeneration)
{
    end(PlaybackSessionEvent::EndReason::Replaced);
    m_event = {};
    m_stagedTrackPath = track.path;
    m_event.trackPath = source.mediaPath.isEmpty() ? track.path : source.mediaPath;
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

void PlaybackSessionTracker::begin(const QString &gaplessFrom)
{
    if (!m_staged || m_started) return;
    m_event.sessionId = QString::fromStdString(muzaiten::native::randomUuidV4());
    m_event.gaplessFrom = gaplessFrom;
    m_started = true;
    emitEvent(PlaybackSessionEvent::Kind::Started);
}

PlaybackSessionEvent PlaybackSessionTracker::prepareDurableStart(bool userResume)
{
    Q_ASSERT(m_staged && !m_started);
    if (userResume) m_event.userInitiated = true;
    m_admitting = true;
    m_started = true;
    m_event.sessionId = QString::fromStdString(muzaiten::native::randomUuidV4());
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
    emit eventReady(published);
}

std::optional<PlaybackReportScope> PlaybackSessionTracker::admittedReportScope(
    const Track &track, const QString &routedPath) const
{
    if (!m_admittedConnection || !m_started || m_event.occurrenceId != track.queueOccurrenceId)
        return std::nullopt;
    const bool pathMatches = m_event.trackPath == track.path
        || (!m_stagedTrackPath.isEmpty() && m_stagedTrackPath == track.path)
        || (!routedPath.isEmpty() && m_event.trackPath == routedPath);
    if (!pathMatches) return std::nullopt;
    return PlaybackReportScope{m_event.sessionId, *m_admittedConnection};
}

void PlaybackSessionTracker::discardDurableStart(const QString &sessionId)
{
    if (!sessionId.isEmpty() && (!m_admitting || m_event.sessionId != sessionId)) {
        return;
    }
    m_started = false;
    end(PlaybackSessionEvent::EndReason::Error);
}

void PlaybackSessionTracker::settleAdmittedStart(const PlaybackSessionEvent &started,
                                                 PlaybackSessionEvent::EndReason reason,
                                                 const QString &error)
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
    emit eventReady(terminal);
}

void PlaybackSessionTracker::gapless(const Track &track, const QJsonObject &context, quint64 sessionGeneration)
{
    PlayableSource source;
    source.reportContext = context;
    source.listingId = track.extensionListingId;
    source.connectionId = track.extensionConnectionId;
    gapless(track, source, sessionGeneration);
}

PlaybackSessionEvent PlaybackSessionTracker::prepareGaplessStart(
    const Track &track, const PlayableSource &source, quint64 generation) const
{
    PlaybackSessionTracker successor;
    successor.setClock(m_monotonicClock, m_wallClock);
    successor.stage(track, source, false, generation);
    successor.m_event.prospectiveStart = true;
    successor.m_event.gaplessFrom = currentSessionId();
    return successor.prepareDurableStart();
}

void PlaybackSessionTracker::gapless(const Track &track, const PlayableSource &source, quint64 sessionGeneration,
                                     const PlaybackSessionEvent *admitted)
{
    const QString previous = m_started ? m_event.sessionId : QString();
    const qint64 prevPosition = std::max(m_lastPosition, m_event.positionMs);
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

void PlaybackSessionTracker::recordResolveFailed(const Track &track, const QString &errorCode,
                                                 const MediaRendition &requestedRendition,
                                                 const QString &connectionId, qint64 connectionGeneration,
                                                 bool userInitiated, quint64 sessionGeneration,
                                                 const QString &mediaPath)
{
    PlaybackSessionEvent terminal;
    terminal.sessionId = QString::fromStdString(muzaiten::native::randomUuidV4());
    terminal.eventSeq = 1;
    terminal.kind = PlaybackSessionEvent::Kind::Ended;
    terminal.trackPath = mediaPath.isEmpty() ? track.path : mediaPath;
    terminal.occurrenceId = track.queueOccurrenceId;
    terminal.listingId = track.extensionListingId;
    terminal.sessionGeneration = sessionGeneration;
    terminal.connectionId = connectionId;
    terminal.connectionGeneration = connectionGeneration;
    terminal.requestedRendition = requestedRendition;
    terminal.userInitiated = userInitiated;
    terminal.endReason = PlaybackSessionEvent::EndReason::ResolveFailed;
    terminal.error = errorCode.isEmpty() ? QStringLiteral("resolve_failed") : errorCode;
    terminal.atMs = wallNowMs();
    terminal.positionMs = 0;
    terminal.audibleMs = 0;
    emit eventReady(terminal);
}

void PlaybackSessionTracker::beginOutputSwitch(qint64 positionMs)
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

void PlaybackSessionTracker::finishOutputSwitch(qint64 positionMs)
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

bool PlaybackSessionTracker::attachListenId(const QString &sessionId, const QString &listenId)
{
    if (!m_started || sessionId.isEmpty() || listenId.isEmpty() || m_event.sessionId != sessionId)
        return false;
    if (!m_event.listenId.isEmpty()) return m_event.listenId == listenId;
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

void PlaybackSessionTracker::sample(qint64 positionMs)
{
    if (!m_staged || m_admitting || m_outputSwitch || positionMs < 0) return;
    const qint64 elapsed = restartMonotonicClock();
    if (m_awaitingGaplessBaseline) {
        // Ignore a trailing position poll left over from the outgoing track at
        // the gapless boundary, and accept the successor's initial position
        // without emitting a spurious seek.
        if (const auto gaplessElapsed = gaplessElapsedMs();
            gaplessElapsed.has_value() && *gaplessElapsed < 1500
            && m_gaplessPrevPositionMs > 2000 && positionMs >= m_gaplessPrevPositionMs - 1500) {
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
        m_lastPosition = positionMs;
        m_event.positionMs = positionMs;
        if (m_state == PlaybackBackend::State::Playing && positionMs > 0 && positionMs <= 1500) {
            m_event.audibleMs += std::min(positionMs, std::max<qint64>(0, elapsed + 50));
            if (m_event.audibleMs - m_lastProgress >= 15000) {
                m_lastProgress = m_event.audibleMs;
                emitEvent(PlaybackSessionEvent::Kind::Progress);
            }
        }
        return;
    }
    const qint64 delta = m_lastPosition >= 0 ? positionMs - m_lastPosition : 0;
    const qint64 previous = m_lastPosition;
    m_lastPosition = positionMs;
    m_event.positionMs = positionMs;
    if (m_pendingSeek) { m_pendingSeek = false; return; }
    if (m_state != PlaybackBackend::State::Playing || previous < 0) return;
    if (delta < 0 || delta > elapsed + 50) {
        if (m_started) {
            m_event.seekFromMs = previous;
            emitEvent(PlaybackSessionEvent::Kind::Seeked);
        }
        return;
    }
    if (delta == 0) return;
    begin();
    m_event.audibleMs += std::min(delta, std::max<qint64>(0, elapsed + 50));
    if (m_event.audibleMs - m_lastProgress >= 15000) {
        m_lastProgress = m_event.audibleMs;
        emitEvent(PlaybackSessionEvent::Kind::Progress);
    }
}

void PlaybackSessionTracker::seek(qint64 fromMs, qint64 toMs)
{
    m_awaitingGaplessBaseline = false;
    m_pendingSeek = true;
    m_event.seekFromMs = fromMs;
    m_event.positionMs = toMs;
    m_lastPosition = toMs;
    startMonotonicClock();
    if (m_started && !m_admitting && !m_outputSwitch) emitEvent(PlaybackSessionEvent::Kind::Seeked);
}

void PlaybackSessionTracker::end(PlaybackSessionEvent::EndReason reason, const QString &error)
{
    std::optional<PlaybackSessionEvent> terminal;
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
        emit eventReady(*terminal);
    }
}

void PlaybackSessionTracker::emitEvent(PlaybackSessionEvent::Kind kind)
{
    m_event.kind = kind;
    m_event.atMs = wallNowMs();
    ++m_event.eventSeq;
    emit eventReady(m_event);
}
