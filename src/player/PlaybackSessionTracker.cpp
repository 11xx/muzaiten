#include "player/PlaybackSessionTracker.h"

#include <QDateTime>
#include <QUuid>
#include <algorithm>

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
    if (!occurrenceId.isEmpty()) result.insert(QStringLiteral("occurrence_id"), occurrenceId);
    if (sessionGeneration) result.insert(QStringLiteral("session_generation"), static_cast<qint64>(sessionGeneration));
    if (kind == Kind::Started) {
        result.insert(QStringLiteral("user_initiated"), userInitiated);
        if (!gaplessFrom.isEmpty()) result.insert(QStringLiteral("gapless_from"), gaplessFrom);
    }
    if (kind == Kind::Seeked) result.insert(QStringLiteral("from_ms"), seekFromMs);
    if (kind == Kind::Ended) result.insert(QStringLiteral("reason"), reasonName(endReason));
    if (!error.isEmpty()) result.insert(QStringLiteral("error"), error);
    return result;
}

PlaybackSessionTracker::PlaybackSessionTracker(QObject *parent) : QObject(parent) {}

void PlaybackSessionTracker::stage(const Track &track, const QJsonObject &context, bool userInitiated, quint64 sessionGeneration)
{
    end(PlaybackSessionEvent::EndReason::Replaced);
    m_event = {};
    m_event.trackPath = track.path;
    m_event.occurrenceId = track.queueOccurrenceId;
    m_event.sessionGeneration = sessionGeneration;
    m_event.reportContext = context;
    m_event.userInitiated = userInitiated;
    m_lastPosition = -1;
    m_lastProgress = 0;
    m_staged = true;
    m_pendingSeek = false;
    m_clock.start();
}

void PlaybackSessionTracker::begin(const QString &gaplessFrom)
{
    if (!m_staged || m_started) return;
    m_event.sessionId = QUuid::createUuid().toString(QUuid::WithoutBraces);
    m_event.gaplessFrom = gaplessFrom;
    m_started = true;
    emitEvent(PlaybackSessionEvent::Kind::Started);
}

void PlaybackSessionTracker::gapless(const Track &track, const QJsonObject &context, quint64 sessionGeneration)
{
    const QString previous = m_started ? m_event.sessionId : QString();
    end(PlaybackSessionEvent::EndReason::Natural);
    stage(track, context, false, sessionGeneration);
    m_lastPosition = 0;
    begin(previous);
}

void PlaybackSessionTracker::stateChanged(PlaybackBackend::State state)
{
    const auto previous = m_state;
    m_state = state;
    m_clock.start();
    if (!m_started || previous == state) return;
    if (state == PlaybackBackend::State::Paused) emitEvent(PlaybackSessionEvent::Kind::Paused);
    else if (state == PlaybackBackend::State::Buffering) emitEvent(PlaybackSessionEvent::Kind::StallStarted);
    else if (state == PlaybackBackend::State::Playing) {
        emitEvent(previous == PlaybackBackend::State::Buffering
                      ? PlaybackSessionEvent::Kind::StallEnded : PlaybackSessionEvent::Kind::Resumed);
    }
}

void PlaybackSessionTracker::sample(qint64 positionMs)
{
    if (!m_staged || positionMs < 0) return;
    const qint64 elapsed = m_clock.isValid() ? m_clock.restart() : 0;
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
    m_pendingSeek = true;
    m_event.seekFromMs = fromMs;
    m_event.positionMs = toMs;
    m_lastPosition = toMs;
    m_clock.start();
    if (m_started) emitEvent(PlaybackSessionEvent::Kind::Seeked);
}

void PlaybackSessionTracker::end(PlaybackSessionEvent::EndReason reason, const QString &error)
{
    if (m_started) {
        m_event.endReason = reason;
        m_event.error = error;
        emitEvent(PlaybackSessionEvent::Kind::Ended);
    }
    m_started = false;
    m_staged = false;
}

void PlaybackSessionTracker::emitEvent(PlaybackSessionEvent::Kind kind)
{
    m_event.kind = kind;
    m_event.atMs = QDateTime::currentMSecsSinceEpoch();
    ++m_event.eventSeq;
    emit eventReady(m_event);
}
