#pragma once

#include "scrobble/ListenTracker.h"

#include "native/EventLoop.h"
#include "native/Signal.h"
#include <optional>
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
    void resumeAt(int queueIndex, qint64 positionMs, bool playing, int settleDelayMs = 250);
    void invalidateResume();
    void shutdown();
    void setResumeSettings(bool savePosition, bool restoreState);
    bool savePositionEnabled() const { return m_savePosition; }
    bool restoreStateEnabled() const { return m_restoreState; }

    muzaiten::native::Signal<const Track &, qint64, bool> resumeScrobblers;
    muzaiten::native::Signal<bool, QString> resumeSettled;
    muzaiten::native::Signal<qint64> positionRestored;
    muzaiten::native::Signal<QString> failed;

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
        QString path;
        QString occurrenceId;
        qint64 positionMs = 0;
        bool playing = false;
        int settleDelayMs = 250;
        quint64 generation = 0;
        ResumePhase phase = ResumePhase::PendingStart;
        std::optional<ListenTracker::ResumeState> listenState;
    };
    void resumeAtWithListenState(int queueIndex, qint64 positionMs, bool playing, int settleDelayMs,
                                 std::optional<ListenTracker::ResumeState> listenState);
    bool resumeOccurrenceStillActive() const;
    void settleResume(const ResumeIntent &intent);
    std::optional<ResumeIntent> m_resume;
    std::optional<ListenTracker::ResumeState> m_settledListenState;
    QString m_settledListenTrack;
    QString m_settledListenOccurrence;
    bool m_issuingResume = false;
    bool m_stopping = false;
    bool m_restored = false;
    bool m_savePosition = true;
    bool m_restoreState = true;
    quint64 m_resumeGeneration = 0;
    qint64 m_lastPosition = -1;
    QString m_lastTrack;
    QString m_lastState;
    bool m_lastListenReached = false;
    std::optional<ListenTracker::Policy> m_lastListenPolicy;
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_nativeConns;
};
