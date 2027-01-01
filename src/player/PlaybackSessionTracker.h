#pragma once

#include "core/Track.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Signal.h"
#include "playback/PlaybackBackend.h"
#include "player/MediaResolver.h"
#include "player/PlaybackSessionEvent.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

class PlaybackSessionTracker final {
public:
    using Clock = std::function<std::int64_t()>;
    PlaybackSessionTracker();
    ~PlaybackSessionTracker() = default;

    PlaybackSessionTracker(const PlaybackSessionTracker &) = delete;
    PlaybackSessionTracker &operator=(const PlaybackSessionTracker &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }
    void setClock(Clock monotonicClock, Clock wallClock = {});
    void stage(const Track &track, const muzaiten::native::Json &context, bool userInitiated, std::uint64_t sessionGeneration = 0);
    void stage(const Track &track, const PlayableSource &source, bool userInitiated, std::uint64_t sessionGeneration = 0);
    void gapless(const Track &track, const muzaiten::native::Json &context, std::uint64_t sessionGeneration = 0);
    PlaybackSessionEvent prepareGaplessStart(const Track &, const PlayableSource &, std::uint64_t generation) const;
    void gapless(const Track &track, const PlayableSource &source, std::uint64_t sessionGeneration = 0,
                 const PlaybackSessionEvent *admitted = nullptr);
    void recordResolveFailed(const Track &track, const std::string &errorCode, const MediaRendition &requestedRendition,
                             const std::string &connectionId, std::int64_t connectionGeneration,
                             bool userInitiated, std::uint64_t sessionGeneration = 0,
                             const std::string &mediaPath = {});
    // Keep the logical session alive across output profile/sink switches or
    // in-place lease revalidation without resetting rendered progress or
    // emitting spurious seeks.
    void beginOutputSwitch(std::int64_t positionMs);
    PlaybackSessionEvent prepareDurableStart(bool userResume = false);
    void publishDurableStart(const PlaybackSessionEvent &event);
    void discardDurableStart(const std::string &sessionId = {});
    void settleAdmittedStart(const PlaybackSessionEvent &started, PlaybackSessionEvent::EndReason reason,
                             const std::string &error = {});
    void updateSource(const PlayableSource &source);
    void finishOutputSwitch(std::int64_t positionMs);
    bool inOutputSwitch() const { return m_outputSwitch; }
    bool hasSession() const { return m_staged && !m_admitting; }
    bool isAdmitting() const { return m_admitting; }
    std::string currentSessionId() const { return m_started && !m_admitting ? m_event.sessionId : std::string(); }
    std::optional<PlaybackReportScope> admittedReportScope(const Track &track, const std::string &routedPath = {}) const;
    bool attachListenId(const std::string &sessionId, const std::string &listenId);
    void stateChanged(PlaybackBackend::State state);
    void sample(std::int64_t positionMs);
    void seek(std::int64_t fromMs, std::int64_t toMs);
    void end(PlaybackSessionEvent::EndReason reason, const std::string &error = {});
    muzaiten::native::Signal<const PlaybackSessionEvent &> eventReady;
    // The started session is about to end. It can still be asked for its ID.
    muzaiten::native::Signal<> ending;
private:
    muzaiten::native::AliveGuard m_alive;
    void begin(const std::string &gaplessFrom = {});
    void emitEvent(PlaybackSessionEvent::Kind kind);
    void applySource(const PlayableSource &source);
    std::int64_t wallNowMs() const;
    void startMonotonicClock();
    std::int64_t restartMonotonicClock();
    void startGaplessClock();
    std::optional<std::int64_t> gaplessElapsedMs() const;
    PlaybackSessionEvent m_event;
    std::string m_stagedTrackPath;
    std::optional<std::string> m_admittedConnection;
    PlaybackBackend::State m_state = PlaybackBackend::State::Stopped;
    Clock m_monotonicClock;
    Clock m_wallClock;
    muzaiten::native::ElapsedTimer m_clock;
    muzaiten::native::ElapsedTimer m_gaplessElapsed;
    std::int64_t m_monotonicStartMs = 0;
    std::int64_t m_gaplessStartMs = 0;
    bool m_monotonicValid = false;
    bool m_gaplessValid = false;
    std::int64_t m_unclaimedMs = 0;
    std::int64_t m_lastPosition = -1;
    std::int64_t m_lastProgress = 0;
    std::int64_t m_gaplessPrevPositionMs = -1;
    bool m_started = false;
    bool m_admitting = false;
    bool m_staged = false;
    bool m_pendingSeek = false;
    bool m_awaitingGaplessBaseline = false;
    bool m_outputSwitch = false;
};
