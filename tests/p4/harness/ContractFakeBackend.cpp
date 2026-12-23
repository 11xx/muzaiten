#include "harness/ContractFakeBackend.h"

#include <utility>

namespace muzaiten::p4 {

ContractFakeBackend::ContractFakeBackend() = default;

void ContractFakeBackend::setProfile(const PlaybackProfile &profile)
{
    lastProfile = profile;
}

void ContractFakeBackend::setTimingAttempt(std::uint64_t attempt)
{
    m_timingAttempt = attempt;
}

void ContractFakeBackend::play(const std::string &url)
{
    noteTransportRequest();
    ++playCalls;
    m_source = url;
    m_state = State::Playing;
    playedUrls.push_back(url);
    stateChanged(m_state);
    if (autoEmitFirstAudio) {
        emitFirstAudio();
    }
}

void ContractFakeBackend::loadPaused(const std::string &url)
{
    noteTransportRequest();
    ++loadPausedCalls;
    m_source = url;
    m_state = loadPausedLeavesStopped ? State::Stopped : State::Paused;
    m_positionMs = 0;
    loadedPausedUrls.push_back(url);
    stateChanged(m_state);
}

void ContractFakeBackend::prepareNext(const std::string &url)
{
    ++prepareNextCalls;
    preparedUrls.push_back(url);
}

void ContractFakeBackend::setSourceIdentity(const std::string &stableMediaUri, const std::string &resolvedUrl)
{
    sourceIdentities.emplace_back(stableMediaUri, resolvedUrl);
}

void ContractFakeBackend::setServiceStreamInfo(const std::string &resolvedUrl, const ServiceStreamInfo &info)
{
    (void)resolvedUrl;
    if (info.readFinished) {
        info.readFinished();
    }
}

bool ContractFakeBackend::canArmServiceHandoff() const
{
    return allowServiceHandoff;
}

bool ContractFakeBackend::armServiceHandoff(std::uint64_t generation, std::uint64_t attempt)
{
    ++armHandoffCalls;
    if (!allowServiceHandoff) {
        return false;
    }
    handoffArmed = true;
    armedHandoffGeneration = generation;
    armedHandoffAttempt = attempt;
    return true;
}

void ContractFakeBackend::withdrawServiceHandoff()
{
    ++withdrawHandoffCalls;
    handoffArmed = false;
    armedHandoffGeneration = 0;
    armedHandoffAttempt = 0;
}

void ContractFakeBackend::prepareServiceOpening(const std::string &url, const ServiceStreamInfo &info, bool preload)
{
    (void)preload;
    if (simulateOpenings) {
        preparedOpeningUrl = url;
        preparedOpeningKey = info.openingKey;
    }
    if (info.readFinished) {
        info.readFinished();
    }
    if (simulateOpenings && !info.openingKey.empty()) {
        serviceOpeningReady(info.openingKey);
    }
}

bool ContractFakeBackend::preparedServiceOpeningUsable(const std::string &url, const std::string &openingKey) const
{
    return simulateOpenings && url == preparedOpeningUrl
        && (openingKey.empty() || openingKey == preparedOpeningKey);
}

void ContractFakeBackend::discardPreparedServiceOpening()
{
    preparedOpeningUrl.clear();
    preparedOpeningKey.clear();
}

void ContractFakeBackend::fetchSpeculativeOpening(const std::string &, const ServiceStreamInfo &info, SpeculativeDone done)
{
    if (info.readFinished) {
        info.readFinished();
    }
    if (done) {
        done(true);
    }
}

void ContractFakeBackend::purgeServiceOpenings(const std::string &extensionId, const std::string &connectionId,
                                               const std::string &leaseId)
{
    purgedOpenings.push_back({extensionId, connectionId, leaseId});
    discardPreparedServiceOpening();
}

void ContractFakeBackend::setGaplessStopPending(bool pending)
{
    gaplessStopPending = pending;
    gaplessStopPendingHistory.push_back(pending);
    if (pending && commitOnSuppression) {
        commitOnSuppression = false;
        triggerPreparedTrackStarted();
    }
}

void ContractFakeBackend::pause()
{
    ++pauseCalls;
    m_state = State::Paused;
    stateChanged(m_state);
}

void ContractFakeBackend::resume()
{
    ++resumeCalls;
    m_state = State::Playing;
    stateChanged(m_state);
}

void ContractFakeBackend::stop()
{
    noteTransportRequest();
    ++stopCalls;
    m_source.clear();
    m_state = State::Stopped;
    stateChanged(m_state);
}

void ContractFakeBackend::seek(std::int64_t positionMs)
{
    noteTransportRequest();
    ++seekCalls;
    lastSeekMs = positionMs;
    m_positionMs = positionMs;
    seekPositions.push_back(positionMs);
    positionChanged(m_positionMs);
}

void ContractFakeBackend::setVolume(double volume0To1)
{
    lastVolume = volume0To1;
}

void ContractFakeBackend::setOutputMode(OutputMode mode, const std::string &dsdDevice)
{
    outputModes.push_back(mode);
    outputDevices.push_back(dsdDevice);
}

bool ContractFakeBackend::sourceStartPending() const
{
    if (m_sourceStartPendingOverride.has_value()) {
        return *m_sourceStartPendingOverride;
    }
    return PlaybackBackend::sourceStartPending();
}

void ContractFakeBackend::stabilizeGaplessHandoff()
{
    ++stabilizeCalls;
    if (commitOnStabilize) {
        commitOnStabilize = false;
        triggerPreparedTrackStarted();
    }
}

void ContractFakeBackend::onGaplessTrackAdvanced()
{
    if (!preparedUrls.empty() && !preparedUrls.back().empty()) {
        m_source = preparedUrls.back();
    } else if (!preparedOpeningUrl.empty()) {
        m_source = preparedOpeningUrl;
    }
    handoffArmed = false;
}

void ContractFakeBackend::emitFirstAudio()
{
    firstAudioRendered(std::exchange(m_timingAttempt, 0));
}

void ContractFakeBackend::setBuffering(bool buffering)
{
    m_state = buffering ? State::Buffering : (hasSource() ? State::Playing : State::Stopped);
    stateChanged(m_state);
}

void ContractFakeBackend::setPosition(std::int64_t posMs)
{
    m_positionMs = posMs;
    positionChanged(m_positionMs);
}

void ContractFakeBackend::advancePosition(std::int64_t deltaMs)
{
    m_positionMs += deltaMs;
    positionChanged(m_positionMs);
}

void ContractFakeBackend::setDuration(std::int64_t durMs)
{
    m_durationMs = durMs;
    durationChanged(m_durationMs);
}

void ContractFakeBackend::emitContinuationStalled(bool terminal)
{
    serviceContinuationStalled(terminal);
}

void ContractFakeBackend::triggerPreparedTrackStarted()
{
    preparedTrackStarted();
}

void ContractFakeBackend::triggerFinished()
{
    finished();
}

void ContractFakeBackend::setSourceStartPending(bool pending)
{
    m_sourceStartPendingOverride = pending;
}

void ContractFakeBackend::clearSourceStartPendingOverride()
{
    m_sourceStartPendingOverride.reset();
}

void ContractFakeBackend::resetCallCounters()
{
    playCalls = 0;
    loadPausedCalls = 0;
    pauseCalls = 0;
    resumeCalls = 0;
    stopCalls = 0;
    seekCalls = 0;
    prepareNextCalls = 0;
    stabilizeCalls = 0;
    armHandoffCalls = 0;
    withdrawHandoffCalls = 0;
    playedUrls.clear();
    loadedPausedUrls.clear();
    preparedUrls.clear();
    seekPositions.clear();
}

} // namespace muzaiten::p4
