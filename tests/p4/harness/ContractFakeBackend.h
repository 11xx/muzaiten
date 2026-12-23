#pragma once

#include "playback/PlaybackBackend.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace muzaiten::p4 {

// Deterministic PlaybackBackend fake with fine-grained control over first-audio
// emission, buffering, position progression, service handoff, gapless commit,
// and full call-history assertions.
class ContractFakeBackend final : public PlaybackBackend {
public:
    ContractFakeBackend();

    void setProfile(const PlaybackProfile &profile) override;
    void setTimingAttempt(std::uint64_t attempt) override;
    void play(const std::string &url) override;
    void loadPaused(const std::string &url) override;
    void prepareNext(const std::string &url) override;
    void setSourceIdentity(const std::string &stableMediaUri, const std::string &resolvedUrl) override;
    void setServiceStreamInfo(const std::string &resolvedUrl, const ServiceStreamInfo &info) override;

    bool canArmServiceHandoff() const override;
    bool armServiceHandoff(std::uint64_t generation, std::uint64_t attempt) override;
    void withdrawServiceHandoff() override;

    void prepareServiceOpening(const std::string &url, const ServiceStreamInfo &info, bool preload) override;
    bool preparedServiceOpeningUsable(const std::string &url, const std::string &openingKey = {}) const override;
    void discardPreparedServiceOpening() override;
    void fetchSpeculativeOpening(const std::string &url, const ServiceStreamInfo &info, SpeculativeDone done) override;
    void purgeServiceOpenings(const std::string &extensionId = {}, const std::string &connectionId = {},
                              const std::string &leaseId = {}) override;
    void setGaplessStopPending(bool pending) override;

    void pause() override;
    void resume() override;
    void stop() override;
    void seek(std::int64_t positionMs) override;
    void setVolume(double volume0To1) override;
    void setOutputMode(OutputMode mode, const std::string &dsdDevice = {}) override;

    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.empty(); }
    bool sourceStartPending() const override;
    std::int64_t position() const override { return m_positionMs; }
    std::int64_t duration() const override { return m_durationMs; }
    void stabilizeGaplessHandoff() override;
    void onGaplessTrackAdvanced() override;

    // Test-driving controls
    void emitFirstAudio();
    void setBuffering(bool buffering);
    void setPosition(std::int64_t posMs);
    void advancePosition(std::int64_t deltaMs);
    void setDuration(std::int64_t durMs);
    void emitContinuationStalled(bool terminal);
    void triggerPreparedTrackStarted();
    void triggerFinished();
    void setSourceStartPending(bool pending);
    void clearSourceStartPendingOverride();
    void resetCallCounters();

    const std::string &currentSource() const { return m_source; }

    // Configuration flags
    bool autoEmitFirstAudio = true;
    bool allowServiceHandoff = false;
    bool commitOnStabilize = false;
    bool commitOnSuppression = false;
    bool loadPausedLeavesStopped = false;
    bool simulateOpenings = true;

    // Observable state & call logs
    int playCalls = 0;
    int loadPausedCalls = 0;
    int pauseCalls = 0;
    int resumeCalls = 0;
    int stopCalls = 0;
    int seekCalls = 0;
    int prepareNextCalls = 0;
    int stabilizeCalls = 0;
    int armHandoffCalls = 0;
    int withdrawHandoffCalls = 0;

    bool handoffArmed = false;
    std::uint64_t armedHandoffGeneration = 0;
    std::uint64_t armedHandoffAttempt = 0;

    std::vector<std::string> playedUrls;
    std::vector<std::string> loadedPausedUrls;
    std::vector<std::string> preparedUrls;
    std::vector<std::int64_t> seekPositions;
    std::vector<std::pair<std::string, std::string>> sourceIdentities;
    std::vector<OutputMode> outputModes;
    std::vector<std::string> outputDevices;
    double lastVolume = -1.0;
    std::int64_t lastSeekMs = -1;
    bool gaplessStopPending = false;
    std::vector<bool> gaplessStopPendingHistory;
    std::string preparedOpeningUrl;
    std::string preparedOpeningKey;
    PlaybackProfile lastProfile{};
    struct PurgeCall { std::string extensionId; std::string connectionId; std::string leaseId; };
    std::vector<PurgeCall> purgedOpenings;

private:
    std::string m_source;
    State m_state = State::Stopped;
    std::int64_t m_positionMs = 0;
    std::int64_t m_durationMs = 180000;
    std::uint64_t m_timingAttempt = 0;
    std::optional<bool> m_sourceStartPendingOverride;
};

} // namespace muzaiten::p4
