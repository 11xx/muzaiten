#pragma once

#include "core/Track.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Signal.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// The single listen-progress engine: watches playback and decides when the
// current track counts as "listened" (configurable percentage of duration,
// capped at a configurable number of seconds; default min(50%, 240 s), with
// unknown duration falling back to the seconds cap). Each play freezes the
// active policy at track start across duration updates; policy edits take
// effect on the next track. Runs always, regardless of any scrobbling service
// being enabled, so local listen history never has gaps. Emits listenReached()
// at most once per play, timestamped to the second playback began.
class ListenTracker final {
public:
    struct Policy {
        static constexpr int kDefaultPercent = 50;
        static constexpr int kDefaultMinSecs = 240;
        static constexpr int kMinPercent = 1;
        static constexpr int kMaxPercent = 100;
        static constexpr int kMinSeconds = 1;
        static constexpr int kMaxSeconds = 3600;

        int percent = kDefaultPercent;
        int minSecs = kDefaultMinSecs;

        constexpr bool isValid() const noexcept
        {
            return percent >= kMinPercent && percent <= kMaxPercent
                && minSecs >= kMinSeconds && minSecs <= kMaxSeconds;
        }
        constexpr bool operator==(const Policy &) const = default;
    };

    struct ResumeState {
        bool alreadyReached = false;
        std::optional<Policy> policy = std::nullopt;
        // Missing in the records of versions that saved the position alone.
        std::optional<std::int64_t> heardMs = std::nullopt;
    };

    explicit ListenTracker(muzaiten::native::EventLoop *loop = nullptr);

    static std::string thresholdSettingKey();
    static std::optional<Policy> policyFromJson(std::string_view json);
    static std::string policyToJson(Policy policy);
    static Policy loadPolicy(std::string_view json);
    static std::int64_t requiredListenMs(std::int64_t durationMs, Policy policy) noexcept;

    Policy policy() const noexcept { return m_policy; }
    Policy activePolicy() const noexcept { return m_activePolicy; }
    bool setPolicy(Policy policy);
    bool setThreshold(int percent, int minSecs);

    bool hasCurrentTrack() const noexcept { return m_hasCurrentTrack; }
    bool isListenReached() const noexcept { return m_listenReached; }
    bool isProgressTimerActive() const noexcept { return m_progressTimer.isActive(); }
    bool isTrackingTrack(const Track &track) const;
    std::int64_t currentRequiredListenMs() const noexcept { return m_requiredMs; }
    // How long the current play has sounded, wherever in the song.
    std::int64_t heardMs() const;

    // playing says whether the song sounds already. One that waits for its
    // output is heard from the change to playing on.
    void trackStarted(const Track &track, bool playing = true);
    // Resume an already-in-progress listen (e.g. playback restored with a
    // non-zero position or continued across an output switch). elapsedMs is the
    // position in the track; playing is the current play/pause state. Resuming
    // the currently tracked play keeps its frozen policy, reached state, start
    // time and the time heard so far. Another play goes on from the time heard
    // in the given state. Without one the position stands in for it: past the
    // threshold it is assumed recorded by the prior session, unless the state
    // says that it was not; such a play counts from zero.
    void resumeTrack(const Track &track, std::int64_t elapsedMs, bool playing);
    void resumeTrack(const Track &track, std::int64_t elapsedMs, bool playing, const ResumeState &state);
    void playbackStateChanged(bool playing);
    void updateDuration(std::int64_t durationMs, bool accountProvenance = false,
                        const std::string &supplierExtension = {}, const std::string &supplierAccount = {});
    void checkListenProgress();

    muzaiten::native::Signal<Track, std::int64_t> listenReached;

private:
    void resumePlay(const Track &track, std::int64_t elapsedMs, bool playing, const ResumeState &state,
                    bool stateKnown);
    // Checks again at the moment the listen is due, so that a song left right
    // after it still counts.
    void scheduleCheck();
    std::int64_t requiredListenMs(const Track &track, Policy policy) const;

    muzaiten::native::NativeTimer m_progressTimer;
    Policy m_policy;
    Policy m_activePolicy;
    Track m_currentTrack;
    bool m_hasCurrentTrack = false;
    bool m_playing = false;
    bool m_listenReached = false;
    std::int64_t m_startedAtSecs = 0;
    std::int64_t m_requiredMs = 0;
    std::int64_t m_accumulatedMs = 0;
    muzaiten::native::ElapsedTimer m_segmentTimer;
};
