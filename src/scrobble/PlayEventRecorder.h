#pragma once

#include "core/Track.h"
#include "native/Signal.h"
#include "scrobble/ListenHistoryStore.h"

#include <cstdint>
#include <functional>
#include <string>

// Watches playback and finalizes exactly one PlayEvent per track "spin",
// capturing how each playback ended (finished / skipped / navigated / stopped /
// session_end), how much was actually heard, where the track came from, and
// which listening session it belonged to. Runs always, independent of any
// scrobbling service: skips and stops are as much signal as completed listens.
//
// Timing is fully clock-driven (no timers): every accumulation is
// computed from clock deltas at invocation time, so tests can inject
// deterministic fake clocks via setClock(). Start and end times come from the
// wall clock. Playing time comes from a monotonic clock, which stands still
// while the computer sleeps and ignores clock corrections. Emits playEventReady once per spin;
// the owner persists it into history.sqlite.
class PlayEventRecorder final {
public:
    PlayEventRecorder();

    // Injects the millisecond clocks for tests. `playing` measures how long a
    // track has played. Without it, playing time follows `wall`.
    void setClock(std::function<std::int64_t()> wall, std::function<std::int64_t()> playing = {});

    // A track began playing. Finalizes any open event with outgoingOutcome,
    // rolls the listening session if the app was idle past the gap, then opens
    // a fresh event. "navigated" distinguishes direct row picks and Previous
    // from a rejecting Next/automatic interruption.
    void trackStarted(const Track &track, bool userInitiated, const std::string &source,
                      const std::string &outgoingOutcome = "skipped");
    // Session-restore continuation: seeds the accumulated playback time with
    // elapsedMs and anchors the start to when the track originally began, honors
    // the restored play/pause state, and is never treated as user-initiated.
    void resumeTrack(const Track &track, std::int64_t elapsedMs, bool playing, const std::string &source);
    // The open track reached its natural end. Ignored if nothing is open or the
    // path does not match the open event.
    void trackFinishedNaturally(const Track &track);
    // Pause/resume: toggles segment accumulation and refreshes last-activity.
    void playbackStateChanged(bool playing);
    // Playback was torn down (queue emptied / current removed): finalize as
    // "stopped".
    void playbackCleared();
    // App exit: finalize any open event as "session_end". Safe to call twice.
    void flushSessionEnd();
    // The current shuffle mode ("off" | "queue" | "library" | "radio"); the
    // value at track start is stamped into that track's event.
    void setShuffleMode(const std::string &mode);

    muzaiten::native::Signal<ListenHistoryStore::PlayEvent> playEventReady;

private:
    // Finalizes the open event with the given outcome and emits it. No-op when
    // no event is open.
    void finalizeOpenEvent(const std::string &outcome);
    // How much of the open event has actually played so far, including the live
    // segment if currently playing.
    std::int64_t playedMs() const;

    std::function<std::int64_t()> m_msecsNow;
    std::function<std::int64_t()> m_playingMsecsNow;

    std::string m_sessionId;
    std::int64_t m_lastActivityMs = 0;

    // The open event, if any.
    bool m_hasOpenEvent = false;
    Track m_track;
    bool m_userInitiated = false;
    std::string m_source;
    std::string m_eventShuffleMode;
    std::int64_t m_startedAtMs = 0;
    std::int64_t m_accumulatedMs = 0;
    std::int64_t m_segmentStartMs = 0;   // on the playing clock
    bool m_playing = false;
    std::string m_previousTrackPath;
    std::string m_previousRecording;

    // The current shuffle mode, stamped into the next opened event.
    std::string m_shuffleMode;

    // The previously finalized event's track/session, used to chain
    // previousTrackPath within a session.
    std::string m_lastFinalizedTrackPath;
    std::string m_lastFinalizedRecording;
    std::string m_lastFinalizedSessionId;
};
