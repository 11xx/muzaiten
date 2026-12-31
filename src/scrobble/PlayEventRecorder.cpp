#include "scrobble/PlayEventRecorder.h"

#include "native/Crypto.h"

#include <algorithm>
#include <chrono>

namespace {
// Playback idle longer than this between spins starts a new listening session.
constexpr std::int64_t kSessionIdleGapMs = 30 * 60 * 1000;

std::string newSessionId()
{
    return muzaiten::native::randomUuidV4();
}
} // namespace

PlayEventRecorder::PlayEventRecorder()
    : m_msecsNow([] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    })
    , m_playingMsecsNow([] {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    })
{
}

void PlayEventRecorder::setClock(std::function<std::int64_t()> wall, std::function<std::int64_t()> playing)
{
    if (wall) {
        m_playingMsecsNow = playing ? std::move(playing) : wall;
        m_msecsNow = std::move(wall);
    }
}

void PlayEventRecorder::trackStarted(const Track &track, bool userInitiated, const std::string &source,
                                     const std::string &outgoingOutcome)
{
    const std::int64_t now = m_msecsNow();
    // Decide the session roll from the activity seen *before* this start:
    // finalizing the outgoing event would otherwise reset last-activity to now
    // and mask a real idle gap. An open event still playing is continuous
    // listening, not idleness: a track longer than the gap (a DJ mix, an
    // ambient piece) must not roll the session merely because nothing stamped
    // activity while it played.
    const bool continuousPlayback = m_hasOpenEvent && m_playing;
    const bool rollSession = m_sessionId.empty()
        || (!continuousPlayback && (now - m_lastActivityMs) > kSessionIdleGapMs);

    finalizeOpenEvent(outgoingOutcome);

    if (rollSession) {
        m_sessionId = newSessionId();
    }
    // Chain the previous track only within one session; a rolled session breaks
    // the chain because the last finalized event belongs to the old session.
    const std::string previous = (m_lastFinalizedSessionId == m_sessionId) ? m_lastFinalizedTrackPath : std::string();

    m_hasOpenEvent = true;
    m_track = track;
    m_userInitiated = userInitiated;
    m_source = source;
    m_eventShuffleMode = m_shuffleMode;
    m_startedAtMs = now;
    m_accumulatedMs = 0;
    m_segmentStartMs = m_playingMsecsNow();
    m_playing = true;
    m_previousTrackPath = previous;
    m_previousRecording = previous.empty() ? std::string() : m_lastFinalizedRecording;
    m_lastActivityMs = now;
}

void PlayEventRecorder::resumeTrack(const Track &track, std::int64_t elapsedMs, bool playing,
                                    const std::string &source)
{
    const std::int64_t now = m_msecsNow();
    // Same idle rule as trackStarted, including the continuous-playback carve-out.
    const bool continuousPlayback = m_hasOpenEvent && m_playing;
    const bool rollSession = m_sessionId.empty()
        || (!continuousPlayback && (now - m_lastActivityMs) > kSessionIdleGapMs);

    finalizeOpenEvent("skipped");

    if (rollSession) {
        m_sessionId = newSessionId();
    }
    const std::string previous = (m_lastFinalizedSessionId == m_sessionId) ? m_lastFinalizedTrackPath : std::string();

    const std::int64_t seed = std::max<std::int64_t>(0, elapsedMs);
    m_hasOpenEvent = true;
    m_track = track;
    m_userInitiated = false;
    m_source = source;
    m_eventShuffleMode = m_shuffleMode;
    // Anchor the start to when the track originally began so startedAt reflects
    // the real listen, not the restore moment.
    m_startedAtMs = now - seed;
    m_accumulatedMs = seed;
    m_segmentStartMs = m_playingMsecsNow();
    m_playing = playing;
    m_previousTrackPath = previous;
    m_previousRecording = previous.empty() ? std::string() : m_lastFinalizedRecording;
    m_lastActivityMs = now;
}

void PlayEventRecorder::trackFinishedNaturally(const Track &track)
{
    if (!m_hasOpenEvent || m_track.path != track.path) {
        return;
    }
    finalizeOpenEvent("finished");
}

void PlayEventRecorder::playbackStateChanged(bool playing)
{
    const std::int64_t now = m_msecsNow();
    m_lastActivityMs = now;
    if (!m_hasOpenEvent || m_playing == playing) {
        return;
    }
    if (!playing) {
        m_accumulatedMs += std::max<std::int64_t>(0, m_playingMsecsNow() - m_segmentStartMs);
    } else {
        m_segmentStartMs = m_playingMsecsNow();
    }
    m_playing = playing;
}

void PlayEventRecorder::playbackCleared()
{
    finalizeOpenEvent("stopped");
}

void PlayEventRecorder::flushSessionEnd()
{
    finalizeOpenEvent("session_end");
}

void PlayEventRecorder::setShuffleMode(const std::string &mode)
{
    m_shuffleMode = mode;
}

std::int64_t PlayEventRecorder::playedMs() const
{
    return m_accumulatedMs + (m_playing ? std::max<std::int64_t>(0, m_playingMsecsNow() - m_segmentStartMs) : 0);
}

void PlayEventRecorder::finalizeOpenEvent(const std::string &outcome)
{
    if (!m_hasOpenEvent) {
        return;
    }
    const std::int64_t now = m_msecsNow();
    const std::int64_t played = playedMs();

    const auto display = m_track.persistedDisplayFields(Track::Destination::Private);
    ListenHistoryStore::PlayEvent event;
    event.startedAtSecs = m_startedAtMs / 1000;
    event.endedAtSecs = now / 1000;
    event.playedMs = played;
    event.durationMs = display.durationMs;
    event.completion = display.durationMs > 0
        ? std::min(1.0, static_cast<double>(played) / static_cast<double>(display.durationMs))
        : -1.0;
    event.outcome = outcome;
    event.userInitiated = m_userInitiated;
    event.source = m_source;
    event.shuffleMode = m_eventShuffleMode;
    event.track = m_track;
    event.previousTrackPath = m_previousTrackPath;
    event.previousRecording = m_previousRecording;
    event.sessionId = m_sessionId;

    m_lastFinalizedTrackPath = m_track.path;
    m_lastFinalizedRecording = m_track.localCatalogue ? m_track.localCatalogue->recording : std::string();
    m_lastFinalizedSessionId = m_sessionId;
    m_hasOpenEvent = false;
    m_playing = false;
    m_lastActivityMs = now;

    playEventReady(event);
}
