#pragma once

#include "core/Track.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Signal.h"

#include <QString>

#include <optional>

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
        std::optional<Policy> policy;
    };

    explicit ListenTracker(muzaiten::native::EventLoop *loop = nullptr);

    static QString thresholdSettingKey();
    static std::optional<Policy> policyFromJson(const QString &json);
    static QString policyToJson(Policy policy);
    static Policy loadPolicy(const QString &json);
    static qint64 requiredListenMs(qint64 durationMs, Policy policy) noexcept;

    Policy policy() const noexcept { return m_policy; }
    Policy activePolicy() const noexcept { return m_activePolicy; }
    bool setPolicy(Policy policy);
    bool setThreshold(int percent, int minSecs);

    bool hasCurrentTrack() const noexcept { return m_hasCurrentTrack; }
    bool isListenReached() const noexcept { return m_listenReached; }
    bool isProgressTimerActive() const noexcept { return m_progressTimer.isActive(); }
    bool isTrackingTrack(const Track &track) const;
    qint64 currentRequiredListenMs() const noexcept { return m_requiredMs; }

    void trackStarted(const Track &track);
    // Resume an already-in-progress listen (e.g. playback restored with a
    // non-zero position or continued across an output switch). elapsedMs is how
    // much of this track has already been played; playing is the current
    // play/pause state. Preserves the active play's frozen policy and reached
    // state when resuming the currently tracked play; a listen that already
    // crossed the threshold is assumed recorded by the prior session.
    void resumeTrack(const Track &track, qint64 elapsedMs, bool playing);
    void resumeTrack(const Track &track, qint64 elapsedMs, bool playing, const ResumeState &state);
    void playbackStateChanged(bool playing);
    void updateDuration(qint64 durationMs, bool accountProvenance = false,
                        const QString &supplierExtension = {}, const QString &supplierAccount = {});
    void checkListenProgress();

    muzaiten::native::Signal<Track, qint64> listenReached;

private:
    qint64 requiredListenMs(const Track &track, Policy policy) const;
    qint64 playedMs() const;

    muzaiten::native::NativeTimer m_progressTimer;
    Policy m_policy;
    Policy m_activePolicy;
    Track m_currentTrack;
    bool m_hasCurrentTrack = false;
    bool m_playing = false;
    bool m_listenReached = false;
    qint64 m_startedAtSecs = 0;
    qint64 m_requiredMs = 0;
    qint64 m_accumulatedMs = 0;
    muzaiten::native::ElapsedTimer m_segmentTimer;
};
