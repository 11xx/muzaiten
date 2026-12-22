#pragma once

#include "core/RuntimeIdentity.h"
#include "playback/AudioDeviceControl.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"

#include "native/EventLoop.h"
#include "native/Signal.h"

#include <QHash>
#include <functional>
#include <optional>
#include <thread>
#include <vector>

class DirectDeviceResolver;

// Owns output routing and exclusive-device policy on the player's runtime thread.
class OutputController final {
public:
    using ProfileSaver = std::function<bool(const PlaybackProfile &, QString *error)>;
    using Clock = std::function<qint64()>;

    OutputController(PlayerCore *player, PlaybackBackend *backend,
                     DirectDeviceResolver *directDevices);
    ~OutputController();

    OutputController(const OutputController &) = delete;
    OutputController &operator=(const OutputController &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    void setProfileSaver(ProfileSaver saver);
    void setClock(Clock clock);
    void setPromptTimeoutMs(qint64 timeoutMs);
    void setTakeoverSettleDelayMs(int delayMs);
    void initializeProfile(const PlaybackProfile &profile);
    const PlaybackProfile &profile() const { return m_profile; }
    const QString &profileSaveError() const { return m_profileSaveError; }
    quint64 transitionGeneration() const { return m_transition; }
    bool canReleaseOutputDevice() const;
    bool hasTakenOverDsdDevice() const { return !m_takenOverDevice.isEmpty(); }
    bool takeoverAvailable() const { return m_takeoverAvailable; }
    quint64 takeoverRequestId() const { return m_promptId; }
    QString takeoverDeviceLabel() const { return m_promptLabel; }
    qint64 takeoverDeadlineMonotonicMs() const { return m_promptId != 0 ? m_promptDeadlineMs : 0; }
    int takeoverSecondsRemaining() const;
    std::optional<muzaiten::RuntimePrompt> activePrompt() const { return m_activePrompt; }
    bool pollPromptDeadline();
    PlayerCore::PlaybackStartPlan playbackStartPlan(const Track &track) const;

    void applyProfile(const PlaybackProfile &profile, const QString &manuallyReleasedHw = {},
                      int previousSinkNodeId = -1);
    void attemptDeviceTakeover();
    muzaiten::PromptReplyResult resolveDsdTakeover(
        quint64 requestId, bool accepted,
        muzaiten::ClientAccessTier tier = muzaiten::ClientAccessTier::Interactive);
    void releaseHeldOutputDevice();
    void setFrontendAvailable(bool available);
    void querySharedEndpoints(quint64 requestId, const QString &sinkChoice);
    // Call before an external transport command to supersede delayed resumes.
    void invalidatePendingTransport();
    void shutdown();

    muzaiten::native::Signal<PlaybackProfile> profileChanged;
    muzaiten::native::Signal<QString, int> notice;
    muzaiten::native::Signal<quint64, QString, int> takeoverPromptChanged;
    muzaiten::native::Signal<muzaiten::RuntimePrompt> runtimePromptOpened;
    muzaiten::native::Signal<quint64> takeoverPromptClosed;
    muzaiten::native::Signal<bool, bool> deviceActionsChanged;
    muzaiten::native::Signal<OutputStatus> outputStatusChanged;
    muzaiten::native::Signal<quint64, QVector<OutputEndpoint>, bool, OutputStatus> sharedEndpointsReady;
    // Restored output starts do not create a second listen/scrobble session.
    muzaiten::native::Signal<Track, qint64, bool> playbackResumed;

private:
    enum class ResumePhase { PendingStart, Settling };
    struct ResumeIntent {
        int index = -1;
        QString path;
        QString occurrenceId;
        qint64 positionMs = 0;
        bool playing = false;
        int settleDelayMs = 250;
        quint64 transportGeneration = 0;
        quint64 transition = 0;
        quint64 resumeGeneration = 0;
        bool alreadySeeked = false;
        ResumePhase phase = ResumePhase::PendingStart;
    };

    void assertOwner() const;
    qint64 monotonicNowMs() const;
    QString promptNoticeText() const;
    void saveProfile();
    void publishActions();
    void showDsdTakeoverPrompt(const Track &track, const QString &device);
    void closeDsdPrompt(std::optional<muzaiten::PromptReplyStatus> resolutionStatus = std::nullopt);
    void publishDsdPrompt();
    void handlePlaybackState(PlaybackBackend::State state);
    void handlePlaybackError(const QString &message);
    void rememberHealthyPosition();
    void applyOutputProfile(const PlaybackProfile &profile, const QString &releasedHw,
                            int previousSinkNodeId, int queueIndex, qint64 positionMs,
                            bool wasActive, bool wasPlaying, const QString &releasedId);
    QString releaseDeviceForProfileSwitch(const PlaybackProfile &previous, const PlaybackProfile &next,
                                          int *previousSinkNodeId, QString *releasedId);
    void waitForDeviceOwnership(const QString &hw, const QString &stableId, bool wantHeld,
                                int previousSinkNodeId, std::function<void()> done);
    void resumePlaybackAt(int queueIndex, qint64 positionMs, bool playing, int settleDelayMs);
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
    QString m_profileSaveError;
    muzaiten::native::NativeTimer m_promptTimer;
    muzaiten::native::NativeTimer m_releaseTimer;
    bool m_frontendAvailable = false;
    bool m_frontendSeen = false;
    bool m_shuttingDown = false;
    bool m_takeoverAvailable = false;
    quint64 m_transition = 0;
    quint64 m_transportGeneration = 0;
    quint64 m_resumeGeneration = 0;
    std::optional<ResumeIntent> m_resume;
    bool m_issuingResume = false;
    quint64 m_nextPromptId = 0;
    quint64 m_promptId = 0;
    QString m_promptDevice;
    QString m_promptDeviceId;
    QString m_promptLabel;
    qint64 m_promptTimeoutMs = 10000;
    qint64 m_promptIssuedMs = 0;
    qint64 m_promptDeadlineMs = 0;
    int m_takeoverSettleDelayMs = 400;
    std::optional<muzaiten::RuntimePrompt> m_activePrompt;
    QHash<quint64, muzaiten::PromptReplyStatus> m_resolvedPrompts;
    QString m_takenOverDevice;
    QString m_takenOverDeviceId;
    int m_restoreProfile = -1;
    bool m_profileResumePending = false;
    QString m_profileTrackPath;
    qint64 m_profilePositionMs = 0;
    bool m_profileWasPlaying = false;
    QString m_lastHealthyTrackPath;
    qint64 m_lastHealthyPositionMs = 0;
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_nativeConns;
};
