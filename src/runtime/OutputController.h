#pragma once

#include "core/RuntimeIdentity.h"
#include "playback/AudioDeviceControl.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"

#include "native/EventLoop.h"
#include "native/Signal.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

class DirectDeviceResolver;

// Owns output routing and exclusive-device policy on the player's runtime thread.
class OutputController final {
public:
    using ProfileSaver = std::function<bool(const PlaybackProfile &, std::string *error)>;
    using Clock = std::function<std::int64_t()>;

    OutputController(PlayerCore *player, PlaybackBackend *backend,
                     DirectDeviceResolver *directDevices);
    ~OutputController();

    OutputController(const OutputController &) = delete;
    OutputController &operator=(const OutputController &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    void setProfileSaver(ProfileSaver saver);
    void setClock(Clock clock);
    void setPromptTimeoutMs(std::int64_t timeoutMs);
    void setTakeoverSettleDelayMs(int delayMs);
    void initializeProfile(const PlaybackProfile &profile);
    const PlaybackProfile &profile() const { return m_profile; }
    const std::string &profileSaveError() const { return m_profileSaveError; }
    std::uint64_t transitionGeneration() const { return m_transition; }
    bool canReleaseOutputDevice() const;
    bool hasTakenOverDsdDevice() const { return !m_takenOverDevice.empty(); }
    bool takeoverAvailable() const { return m_takeoverAvailable; }
    std::uint64_t takeoverRequestId() const { return m_promptId; }
    std::string takeoverDeviceLabel() const { return m_promptLabel; }
    std::int64_t takeoverDeadlineMonotonicMs() const { return m_promptId != 0 ? m_promptDeadlineMs : 0; }
    int takeoverSecondsRemaining() const;
    std::optional<muzaiten::RuntimePrompt> activePrompt() const { return m_activePrompt; }
    bool pollPromptDeadline();
    PlayerCore::PlaybackStartPlan playbackStartPlan(const Track &track) const;

    void applyProfile(const PlaybackProfile &profile, const std::string &manuallyReleasedHw = {},
                      int previousSinkNodeId = -1);
    void attemptDeviceTakeover();
    muzaiten::PromptReplyResult resolveDsdTakeover(
        std::uint64_t requestId, bool accepted,
        muzaiten::ClientAccessTier tier = muzaiten::ClientAccessTier::Interactive);
    void releaseHeldOutputDevice();
    void setFrontendAvailable(bool available);
    void querySharedEndpoints(std::uint64_t requestId, const std::string &sinkChoice);
    // Call before an external transport command to supersede delayed resumes.
    void invalidatePendingTransport();
    void shutdown();

    muzaiten::native::Signal<PlaybackProfile> profileChanged;
    muzaiten::native::Signal<std::string, int> notice;
    muzaiten::native::Signal<std::uint64_t, std::string, int> takeoverPromptChanged;
    muzaiten::native::Signal<muzaiten::RuntimePrompt> runtimePromptOpened;
    muzaiten::native::Signal<std::uint64_t> takeoverPromptClosed;
    muzaiten::native::Signal<bool, bool> deviceActionsChanged;
    muzaiten::native::Signal<OutputStatus> outputStatusChanged;
    muzaiten::native::Signal<std::uint64_t, std::vector<OutputEndpoint>, bool, OutputStatus> sharedEndpointsReady;
    // Restored output starts do not create a second listen/scrobble session.
    muzaiten::native::Signal<Track, std::int64_t, bool> playbackResumed;

private:
    enum class ResumePhase { PendingStart, Settling };
    struct ResumeIntent {
        int index = -1;
        std::string path;
        std::string occurrenceId;
        std::int64_t positionMs = 0;
        bool playing = false;
        int settleDelayMs = 250;
        std::uint64_t transportGeneration = 0;
        std::uint64_t transition = 0;
        std::uint64_t resumeGeneration = 0;
        bool alreadySeeked = false;
        ResumePhase phase = ResumePhase::PendingStart;
    };

    void assertOwner() const;
    std::int64_t monotonicNowMs() const;
    std::string promptNoticeText() const;
    void saveProfile();
    void publishActions();
    void showDsdTakeoverPrompt(const Track &track, const std::string &device);
    void closeDsdPrompt(std::optional<muzaiten::PromptReplyStatus> resolutionStatus = std::nullopt);
    void publishDsdPrompt();
    void handlePlaybackState(PlaybackBackend::State state);
    // Counts down only while playback is idle and the profile asks for it.
    void updateReleaseTimer(PlaybackBackend::State state);
    void handlePlaybackError(PlaybackBackend::OutputFailure output);
    void rememberHealthyPosition();
    void applyOutputProfile(const PlaybackProfile &profile, const std::string &releasedHw,
                            int previousSinkNodeId, int queueIndex, std::int64_t positionMs,
                            bool wasActive, bool wasPlaying, const std::string &releasedId);
    std::string releaseDeviceForProfileSwitch(const PlaybackProfile &previous, const PlaybackProfile &next,
                                              int *previousSinkNodeId, std::string *releasedId);
    void waitForDeviceOwnership(const std::string &hw, const std::string &stableId, bool wantHeld,
                                int previousSinkNodeId, std::function<void()> done);
    void resumePlaybackAt(int queueIndex, std::int64_t positionMs, bool playing, int settleDelayMs);
    void invalidatePendingResume();
    bool resumeOccurrenceStillActive() const;
    void settleResume(const ResumeIntent &intent);
    bool releaseTakenOverDsdDevice();
    void releaseDsdDeviceForPcmTrack(const Track &track);

    muzaiten::native::EventLoop *m_loop = nullptr;
    std::thread::id m_ownerTid{};
    PlayerCore *m_player;
    PlaybackBackend *m_backend;
    DirectDeviceResolver *m_directDevices;
    ProfileSaver m_saveProfile;
    Clock m_clock;
    PlaybackProfile m_profile;
    std::string m_profileSaveError;
    muzaiten::native::NativeTimer m_promptTimer;
    muzaiten::native::NativeTimer m_releaseTimer;
    bool m_frontendAvailable = false;
    bool m_frontendSeen = false;
    bool m_shuttingDown = false;
    bool m_takeoverAvailable = false;
    std::uint64_t m_transition = 0;
    std::uint64_t m_transportGeneration = 0;
    std::uint64_t m_resumeGeneration = 0;
    std::optional<ResumeIntent> m_resume;
    bool m_issuingResume = false;
    std::uint64_t m_nextPromptId = 0;
    std::uint64_t m_promptId = 0;
    std::string m_promptDevice;
    std::string m_promptDeviceId;
    std::string m_promptLabel;
    std::int64_t m_promptTimeoutMs = 10000;
    std::int64_t m_promptIssuedMs = 0;
    std::int64_t m_promptDeadlineMs = 0;
    int m_takeoverSettleDelayMs = 400;
    std::optional<muzaiten::RuntimePrompt> m_activePrompt;
    std::unordered_map<std::uint64_t, muzaiten::PromptReplyStatus> m_resolvedPrompts;
    std::string m_takenOverDevice;
    std::string m_takenOverDeviceId;
    int m_restoreProfile = -1;
    bool m_profileResumePending = false;
    std::string m_profileTrackPath;
    std::int64_t m_profilePositionMs = 0;
    bool m_profileWasPlaying = false;
    std::string m_lastHealthyTrackPath;
    std::int64_t m_lastHealthyPositionMs = 0;
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_nativeConns;
};
