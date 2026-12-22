#pragma once

#include "core/Track.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Signal.h"
#include "playback/PlaybackBackend.h"
#include "player/MediaResolver.h"
#include "player/PlaybackSessionEvent.h"

#include <functional>

class PlaybackSessionTracker final {
public:
    using Clock = std::function<qint64()>;
    PlaybackSessionTracker();
    ~PlaybackSessionTracker() = default;

    PlaybackSessionTracker(const PlaybackSessionTracker &) = delete;
    PlaybackSessionTracker &operator=(const PlaybackSessionTracker &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }
    void setClock(Clock monotonicClock, Clock wallClock = {});
    void stage(const Track &track, const muzaiten::native::Json &context, bool userInitiated, quint64 sessionGeneration = 0);
    void stage(const Track &track, const PlayableSource &source, bool userInitiated, quint64 sessionGeneration = 0);
    void gapless(const Track &track, const muzaiten::native::Json &context, quint64 sessionGeneration = 0);
    PlaybackSessionEvent prepareGaplessStart(const Track &, const PlayableSource &, quint64 generation) const;
    void gapless(const Track &track, const PlayableSource &source, quint64 sessionGeneration = 0,
                 const PlaybackSessionEvent *admitted = nullptr);
    void recordResolveFailed(const Track &track, const QString &errorCode, const MediaRendition &requestedRendition,
                             const QString &connectionId, qint64 connectionGeneration,
                             bool userInitiated, quint64 sessionGeneration = 0,
                             const QString &mediaPath = {});
    // Keep the logical session alive across output profile/sink switches or
    // in-place lease revalidation without resetting rendered progress or
    // emitting spurious seeks.
    void beginOutputSwitch(qint64 positionMs);
    PlaybackSessionEvent prepareDurableStart(bool userResume = false);
    void publishDurableStart(const PlaybackSessionEvent &event);
    void discardDurableStart(const QString &sessionId = {});
    void settleAdmittedStart(const PlaybackSessionEvent &started, PlaybackSessionEvent::EndReason reason,
                             const QString &error = {});
    void updateSource(const PlayableSource &source);
    void finishOutputSwitch(qint64 positionMs);
    bool inOutputSwitch() const { return m_outputSwitch; }
    bool hasSession() const { return m_staged && !m_admitting; }
    bool isAdmitting() const { return m_admitting; }
    QString currentSessionId() const { return m_started && !m_admitting ? m_event.sessionId : QString(); }
    std::optional<PlaybackReportScope> admittedReportScope(const Track &track, const QString &routedPath = {}) const;
    bool attachListenId(const QString &sessionId, const QString &listenId);
    void stateChanged(PlaybackBackend::State state);
    void sample(qint64 positionMs);
    void seek(qint64 fromMs, qint64 toMs);
    void end(PlaybackSessionEvent::EndReason reason, const QString &error = {});
    muzaiten::native::Signal<const PlaybackSessionEvent &> eventReady;
private:
    muzaiten::native::AliveGuard m_alive;
    void begin(const QString &gaplessFrom = {});
    void emitEvent(PlaybackSessionEvent::Kind kind);
    void applySource(const PlayableSource &source);
    qint64 wallNowMs() const;
    void startMonotonicClock();
    qint64 restartMonotonicClock();
    void startGaplessClock();
    std::optional<qint64> gaplessElapsedMs() const;
    PlaybackSessionEvent m_event;
    QString m_stagedTrackPath;
    std::optional<QString> m_admittedConnection;
    PlaybackBackend::State m_state = PlaybackBackend::State::Stopped;
    Clock m_monotonicClock;
    Clock m_wallClock;
    muzaiten::native::ElapsedTimer m_clock;
    muzaiten::native::ElapsedTimer m_gaplessElapsed;
    qint64 m_monotonicStartMs = 0;
    qint64 m_gaplessStartMs = 0;
    bool m_monotonicValid = false;
    bool m_gaplessValid = false;
    qint64 m_lastPosition = -1;
    qint64 m_lastProgress = 0;
    qint64 m_gaplessPrevPositionMs = -1;
    bool m_started = false;
    bool m_admitting = false;
    bool m_staged = false;
    bool m_pendingSeek = false;
    bool m_awaitingGaplessBaseline = false;
    bool m_outputSwitch = false;
};
