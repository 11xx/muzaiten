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
    const QString qUrl = QString::fromStdString(url);
    m_source = qUrl;
    m_state = State::Playing;
    playedUrls.push_back(qUrl);
    stateChanged(m_state);
    if (autoEmitFirstAudio) {
        emitFirstAudio();
    }
}

void ContractFakeBackend::loadPaused(const std::string &url)
{
    noteTransportRequest();
    ++loadPausedCalls;
    const QString qUrl = QString::fromStdString(url);
    m_source = qUrl;
    m_state = loadPausedLeavesStopped ? State::Stopped : State::Paused;
    m_positionMs = 0;
    loadedPausedUrls.push_back(qUrl);
    stateChanged(m_state);
}

void ContractFakeBackend::prepareNext(const std::string &url)
{
    ++prepareNextCalls;
    preparedUrls.push_back(QString::fromStdString(url));
}

void ContractFakeBackend::setSourceIdentity(const std::string &stableMediaUri, const std::string &resolvedUrl)
{
    sourceIdentities.push_back({QString::fromStdString(stableMediaUri), QString::fromStdString(resolvedUrl)});
}

void ContractFakeBackend::setServiceStreamInfo(const std::string &resolvedUrl, const ServiceStreamInfo &info)
{
    Q_UNUSED(resolvedUrl);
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
    Q_UNUSED(preload);
    if (simulateOpenings) {
        preparedOpeningUrl = QString::fromStdString(url);
        preparedOpeningKey = QString::fromStdString(info.openingKey);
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
    return simulateOpenings && QString::fromStdString(url) == preparedOpeningUrl
        && (openingKey.empty() || QString::fromStdString(openingKey) == preparedOpeningKey);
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
    purgedOpenings.push_back({QString::fromStdString(extensionId),
                              QString::fromStdString(connectionId),
                              QString::fromStdString(leaseId)});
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
    emit stateChanged(m_state);
}

void ContractFakeBackend::resume()
{
    ++resumeCalls;
    m_state = State::Playing;
    emit stateChanged(m_state);
}

void ContractFakeBackend::stop()
{
    noteTransportRequest();
    ++stopCalls;
    m_source.clear();
    m_state = State::Stopped;
    emit stateChanged(m_state);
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
    outputDevices.push_back(QString::fromStdString(dsdDevice));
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
    if (!preparedUrls.isEmpty() && !preparedUrls.last().isEmpty()) {
        m_source = preparedUrls.last();
    } else if (!preparedOpeningUrl.isEmpty()) {
        m_source = preparedOpeningUrl;
    }
    handoffArmed = false;
}

void ContractFakeBackend::emitFirstAudio()
{
    emit firstAudioRendered(std::exchange(m_timingAttempt, 0));
}

void ContractFakeBackend::setBuffering(bool buffering)
{
    m_state = buffering ? State::Buffering : (hasSource() ? State::Playing : State::Stopped);
    emit stateChanged(m_state);
}

void ContractFakeBackend::setPosition(qint64 posMs)
{
    m_positionMs = posMs;
    emit positionChanged(m_positionMs);
}

void ContractFakeBackend::advancePosition(qint64 deltaMs)
{
    m_positionMs += deltaMs;
    emit positionChanged(m_positionMs);
}

void ContractFakeBackend::setDuration(qint64 durMs)
{
    m_durationMs = durMs;
    emit durationChanged(m_durationMs);
}

void ContractFakeBackend::emitContinuationStalled(bool terminal)
{
    emit serviceContinuationStalled(terminal);
}

void ContractFakeBackend::triggerPreparedTrackStarted()
{
    emit preparedTrackStarted();
}

void ContractFakeBackend::triggerFinished()
{
    emit finished();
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
