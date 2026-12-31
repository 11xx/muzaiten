#pragma once

#include "scrobble/ListenTracker.h"

#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Signal.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

class Database;
class SettingsStore;
class PlayerCore;
class PlaybackBackend;
class QueueSession;
struct Track;

class PlaybackStateKeeper final {
public:
    PlaybackStateKeeper(PlayerCore &player, PlaybackBackend &backend, Database &library,
                        SettingsStore &state, QueueSession &queue);
    ~PlaybackStateKeeper();

    PlaybackStateKeeper(const PlaybackStateKeeper &) = delete;
    PlaybackStateKeeper &operator=(const PlaybackStateKeeper &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    void setListenTracker(const ListenTracker *tracker) { m_listenTracker = tracker; }
    std::optional<ListenTracker::ResumeState> takeRestoredListenState(const Track &track);
    void schedule(bool immediate = false, int delayMs = 250);
    void save(bool force = false);
    void restore();
    // Reads whether the saved play was already recorded, and under which rule.
    static std::optional<ListenTracker::ResumeState> savedListenState(const muzaiten::native::Json &root);
    void resumeAt(int queueIndex, std::int64_t positionMs, bool playing, int settleDelayMs = 250,
                  std::optional<ListenTracker::ResumeState> listenState = std::nullopt);
    void invalidateResume();
    void shutdown();
    void setResumeSettings(bool savePosition, bool restoreState);
    bool savePositionEnabled() const { return m_savePosition; }
    bool restoreStateEnabled() const { return m_restoreState; }

    muzaiten::native::Signal<const Track &, std::int64_t, bool> resumeScrobblers;
    muzaiten::native::Signal<bool, std::string> resumeSettled;
    muzaiten::native::Signal<std::int64_t> positionRestored;
    muzaiten::native::Signal<std::string> failed;

private:
    muzaiten::native::EventLoop *m_loop = nullptr;
    PlayerCore &m_player;
    PlaybackBackend &m_backend;
    Database &m_library;
    SettingsStore &m_state;
    QueueSession &m_queue;
    const ListenTracker *m_listenTracker = nullptr;
    muzaiten::native::NativeTimer m_saveTimer;
    enum class ResumePhase { PendingStart, Settling };
    struct ResumeIntent {
        int index = -1;
        std::string path;
        std::string occurrenceId;
        std::int64_t positionMs = 0;
        bool playing = false;
        int settleDelayMs = 250;
        std::uint64_t generation = 0;
        ResumePhase phase = ResumePhase::PendingStart;
        std::optional<ListenTracker::ResumeState> listenState;
        // The start itself carried the position, so settling must not seek again.
        bool positioned = false;
    };
    void resumeAtWithListenState(int queueIndex, std::int64_t positionMs, bool playing, int settleDelayMs,
                                 std::optional<ListenTracker::ResumeState> listenState);
    bool resumeOccurrenceStillActive() const;
    void settleResume(const ResumeIntent &intent);
    std::optional<ResumeIntent> m_resume;
    std::optional<ListenTracker::ResumeState> m_settledListenState;
    std::string m_settledListenTrack;
    std::string m_settledListenOccurrence;
    bool m_issuingResume = false;
    bool m_stopping = false;
    bool m_restored = false;
    bool m_savePosition = true;
    bool m_restoreState = true;
    std::uint64_t m_resumeGeneration = 0;
    std::int64_t m_lastPosition = -1;
    std::string m_lastTrack;
    std::string m_lastState;
    bool m_lastListenReached = false;
    std::optional<ListenTracker::Policy> m_lastListenPolicy;
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_nativeConns;
};
