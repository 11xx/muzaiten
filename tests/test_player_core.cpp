#include "player/PlayerCore.h"

#include "core/MediaRef.h"
#include "native/Fs.h"
#include "playback/PlaybackBackend.h"
#include "player/PlaybackSessionTracker.h"

#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

struct ElapsedTimer {
    std::chrono::steady_clock::time_point t0{};
    void start() { t0 = std::chrono::steady_clock::now(); }
    std::int64_t elapsed() const
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
    }
};

std::int64_t nowEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

} // namespace

static std::string fileUrl(const std::string &path)
{
    return muzaiten::native::fileUrlFromLocalPath(path);
}
static std::string fileUrl(const char *path)
{
    return fileUrl(std::string(path));
}

// Fake backend: records calls, lets tests drive gapless/finished transitions.
class FakeBackend final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void setTimingAttempt(std::uint64_t attempt) override { m_timingAttempt = attempt; }
    void setStartPosition(std::int64_t positionMs) override { nextStartMs = positionMs; }
    void play(const std::string &url) override
    {
        noteTransportRequest();
        startedAtMs = std::exchange(nextStartMs, 0);
        m_source = (url);
        m_state = State::Playing;
        playedUrls.push_back(m_source);
        const auto attempt = std::exchange(m_timingAttempt, 0);
        if (!startsWithoutSound) firstAudioRendered(attempt);
    }
    void loadPaused(const std::string &url) override
    {
        noteTransportRequest();
        m_source = (url);
        m_state = loadPausedLeavesStopped ? State::Stopped : State::Paused;
        positionMs = 0;
        loadedPausedUrls.push_back(m_source);
        loadedPausedPositions.push_back(positionMs);
    }
    void prepareNext(const std::string &url) override { preparedUrls.push_back((url)); }
    void prepareServiceOpening(const std::string &url, const ServiceStreamInfo &info, bool) override
    {
        if (simulateOpenings) {
            preparedOpeningUrl = (url);
            preparedOpeningKey = (info.openingKey);
        }
        if (info.readFinished) info.readFinished();
    }
    bool preparedServiceOpeningUsable(const std::string &url, const std::string &openingKey = {}) const override
    {
        return simulateOpenings && (url) == preparedOpeningUrl
            && (openingKey.empty() || (openingKey) == preparedOpeningKey);
    }
    void discardPreparedServiceOpening() override
    {
        preparedOpeningUrl.clear();
        preparedOpeningKey.clear();
    }
    void fetchSpeculativeOpening(const std::string &, const ServiceStreamInfo &info, SpeculativeDone done) override
    {
        if (info.readFinished) info.readFinished();
        if (done) done(true);
    }
    void purgeServiceOpenings(const std::string &extensionId, const std::string &connectionId,
                              const std::string &leaseId) override
    {
        purgedOpenings.push_back({(extensionId),
                                  (connectionId),
                                  (leaseId)});
    }
    void setGaplessStopPending(bool pending) override
    {
        gaplessStopPending = pending;
        gaplessStopPendingHistory.push_back(pending);
        if (pending && commitOnSuppression) {
            preparedUrlAtSuppression = preparedUrls.back();
            commitOnSuppression = false;
            preparedTrackStarted();
        }
    }
    void pause() override
    {
        m_state = State::Paused;
        ++pauseCalls;
    }
    void resume() override { m_state = State::Playing; }
    void stop() override
    {
        noteTransportRequest();
        m_source.clear();
        m_state = State::Stopped;
        ++stopCalls;
    }
    void seek(std::int64_t positionMs) override { noteTransportRequest(); lastSeekMs = positionMs; }
    void setVolume(double volume0To1) override { lastVolume = volume0To1; }
    void setOutputMode(OutputMode mode, const std::string &device = {}) override
    {
        outputModes.push_back(mode);
        outputDevices.push_back((device));
    }
    void setSourceIdentity(const std::string &stableMediaUri, const std::string &streamUrl) override
    {
        sourceIdentities.push_back({(stableMediaUri), (streamUrl)});
    }
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.empty(); }
    std::int64_t position() const override { return positionMs; }
    std::int64_t duration() const override { return durationMs; }
    void fail() { m_state = State::Error; }
    bool startsWithoutSound = false;
    void failWith(const std::string &code, OutputFailure output = OutputFailure::None)
    {
        errorCode = code;
        m_state = State::Error;
        errorOccurred("Stream failed", output);
    }
    std::string lastErrorCode() const override { return errorCode; }
    std::string errorCode;
    void waitForOutput() { m_state = State::Buffering; }
    void onGaplessTrackAdvanced() override
    {
        if (!preparedUrls.empty()) {
            m_source = preparedUrls.back();
        }
    }
    std::string currentSource() const { return m_source; }
    void stabilizeGaplessHandoff() override
    {
        ++stabilizeCalls;
        if (commitOnStabilize) {
            commitOnStabilize = false;
            preparedTrackStarted();
        }
    }

    bool followsFormatChanges() const override { return followsFormats; }

    bool followsFormats = true;
    std::vector<std::string> playedUrls;
    std::vector<std::string> loadedPausedUrls;
    std::vector<std::int64_t> loadedPausedPositions;
    std::vector<std::string> preparedUrls;
    std::string preparedUrlAtSuppression;
    std::vector<OutputMode> outputModes;
    std::vector<std::string> outputDevices;
    std::vector<std::pair<std::string, std::string>> sourceIdentities;
    std::int64_t lastSeekMs = -1;
    std::int64_t nextStartMs = 0;
    std::int64_t startedAtMs = 0;
    double lastVolume = -1.0;
    std::int64_t positionMs = 0;
    std::int64_t durationMs = 0;
    int stopCalls = 0;
    int pauseCalls = 0;
    int stabilizeCalls = 0;
    bool gaplessStopPending = false;
    std::vector<bool> gaplessStopPendingHistory;
    bool commitOnStabilize = false;
    bool commitOnSuppression = false;
    bool loadPausedLeavesStopped = false;
    bool simulateOpenings = false;
    std::string preparedOpeningKey;
    std::string preparedOpeningUrl;
    struct PurgeCall { std::string extension, connection, lease; };
    std::vector<PurgeCall> purgedOpenings;

private:
    std::uint64_t m_timingAttempt = 0;
    std::string m_source;
    State m_state = State::Stopped;
};

class FakeMediaResolver final : public MediaResolver {
public:
    Async::RequestId resolve(const Track &, ResolvePurpose, Done done) override
    {
        Async::Result<PlayableSource> result;
        result.status = Async::Status::Ok;
        result.value = PlayableSource{"https://example.invalid/stream", 0, {}, false};
        done(result);
        return ++m_lastRequest;
    }
    void cancel(Async::RequestId) override {}

private:
    Async::RequestId m_lastRequest = 0;
};

class DeferredMediaResolver final : public MediaResolver {
public:
    struct Request { Track track; ResolvePurpose purpose; Done done; };
    std::vector<Request> requests;
    std::unordered_set<Async::RequestId> cancelled;

    Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
    {
        requests.push_back({track, purpose, std::move(done)});
        return requests.size();
    }

    void cancel(Async::RequestId id) override { cancelled.insert(id); }

    void complete(int row, std::int64_t expiry = 0)
    {
        auto done = std::move(requests[row].done);
        Async::Result<PlayableSource> result;
        result.status = Async::Status::Ok;
        result.value = PlayableSource{"https://example.invalid/stream", expiry, {}, false};
        done(std::move(result));
    }
};

namespace {

Track makeTrack(const std::string &path)
{
    Track track;
    track.path = path;
    track.title = path;
    return track;
}

Track makeTrack(const char *path)
{
    return makeTrack(std::string(path));
}

std::vector<Track> makeTracks(std::initializer_list<const char *> paths)
{
    std::vector<Track> tracks;
    for (const char *path : paths) {
        tracks.push_back(makeTrack(std::string(path)));
    }
    return tracks;
}

std::vector<Track> makeTracks(const std::vector<std::string> &paths)
{
    std::vector<Track> tracks;
    for (const std::string &path : paths) {
        tracks.push_back(makeTrack(path));
    }
    return tracks;
}

} // namespace

class PlayerCoreTest final {
public:
    NT_SUITE(PlayerCoreTest)
        NT_CASE(playAtStartsTrackAndPreparesNext)
        NT_CASE(anotherFormatReopensAnOutputThatKeepsItsOwn)
        NT_CASE(appendAndPlayJumpsToExistingEntry)
        NT_CASE(playTracksNextInsertsAfterCurrent)
        NT_CASE(queueMutationStabilizesAudibleSuccessorBeforeReordering)
        NT_CASE(removingCurrentAdvancesPlayback)
        NT_CASE(removingCurrentWhilePausedStaysPausedOnNext)
        NT_CASE(playNextComesBeforeShufflePicks)
        NT_CASE(removingLastTrackClearsPlayback)
        NT_CASE(removalFiltersInvalidRowsAndMarksSuccessorAutomatic)
        NT_CASE(removingOtherRowDoesNotRepresentCurrentTrack)
        NT_CASE(removingTheLastSongEndsLikeTheQueue)
        NT_CASE(clearKeepingCurrentDoesNotRepresentCurrentTrack)
        NT_CASE(unresolvableTrackSkipsWithoutLeavingOldAudio)
        NT_CASE(allUnresolvableRepeatQueueStops)
        NT_CASE(nextAtEndDoesNotRestartCurrent)
        NT_CASE(playControlsRestartCurrentAfterBackendError)
        NT_CASE(toggleWhileWaitingForOutputPauses)
        NT_CASE(playPauseWhileSongIsFetched)
        NT_CASE(gaplessAdvanceMovesIndexWithoutReveal)
        NT_CASE(finishedAtEndOfQueueStops)
        NT_CASE(stopAfterAlbumFollowsTheQueue)
        NT_CASE(trackFinishedEmittedOnBackendFinish)
        NT_CASE(trackFinishedEmittedOnGaplessAdvance)
        NT_CASE(backendFinishMarksNonGaplessAdvanceAutomatic)
        NT_CASE(explicitJumpCollapsesPlayNext)
        NT_CASE(largeQueueEditsStayQuick)
        NT_CASE(clearKeepingCurrentKeepsOnlyCurrent)
        NT_CASE(metadataPatchUpdatesRowsWithoutQueueReset)
        NT_CASE(missingPatchUpdatesRowsWithoutQueueReset)
        NT_CASE(repeatAllWrapsAtEndOfQueue)
        NT_CASE(repeatAllGaplesslyPreparesFirstTrack)
        NT_CASE(aSongAddedAtTheWrapWithdrawsTheFirstOne)
        NT_CASE(removingLoadingSongKeepsTransportIntent)
        NT_CASE(repeatOneReplaysCurrentTrack)
        NT_CASE(shuffleVisitsEveryTrackOnceThenStops)
        NT_CASE(shufflePreviousRetracesHistory)
        NT_CASE(shuffleNextReplaysForwardAfterPrevious)
        NT_CASE(shuffleManualPickRefreshesBucketAndPreservesPrevious)
        NT_CASE(shuffleAppendAndPlayRefreshesBucket)
        NT_CASE(shuffleBackwardJumpDoesNotBadgePlayNext)
        NT_CASE(linearPreviousDoesNotBadgeDepartedRowAsPlayNext)
        NT_CASE(previousAndDirectJumpEmitNavigationSignal)
        NT_CASE(libraryShuffleInjectsLibraryTrack)
        NT_CASE(removingOnlySongEndsItsSession)
        NT_CASE(radioShuffleAtPercent100InjectsRadioProviderTrack)
        NT_CASE(radioShuffleAtPercent0UsesQueueShuffle)
        NT_CASE(explicitRadioActiveTakesPrecedenceOverRadioShuffleRoll)
        NT_CASE(radioMidQueueAdvancesLinearly)
        NT_CASE(radioManualAppendMidQueueAdvancesBeforeProvider)
        NT_CASE(radioAtEndInjectsProviderPickOnAutoAdvance)
        NT_CASE(radioAtEndInjectsProviderPickOnManualNext)
        NT_CASE(radioJitPlaysPreparedPickWithOneProviderCallPerStep)
        NT_CASE(radioJitCommitsOnlyPlayedPicks)
        NT_CASE(radioJitDeclinedPickIsReplacedByFreshPick)
        NT_CASE(previousPassesMissingFiles)
        NT_CASE(laterRequestEndsTheSearchForAnEarlierSong)
        NT_CASE(radioProviderReplacementDropsPreparedPick)
        NT_CASE(radioEmptyProviderFallsBackToEndOfQueue)
        NT_CASE(radioInactiveLeavesShuffleUntouched)
        NT_CASE(libraryShuffleDrawsOncePerStep)
        NT_CASE(radioShuffleDrawsOncePerStep)
        NT_CASE(libraryShufflePullRateMatchesPercent)
        NT_CASE(queueShuffleNextRepicksPreparedRow)
        NT_CASE(preparedPullYieldsToReplacedQueue)
        NT_CASE(preparedPullYieldsToLoweredPercent)
        NT_CASE(raisedShufflePercentReplacesGaplessPreload)
        NT_CASE(undoShowsTheRestoredCurrentSong)
        NT_CASE(preparedPullYieldsToShuffleModeChange)
        NT_CASE(preparedPullYieldsToMissingTrack)
        NT_CASE(providerInstalledAfterPreparingIsConsulted)
        NT_CASE(dsdTakeoverDefersThenStartsNatively)
        NT_CASE(aStartCarriesItsPosition)
        NT_CASE(deferredDsdTakeoverRestoresSavedPosition)
        NT_CASE(deferredDsdTakeoverSeeksWhenTheDeviceHasOpened)
        NT_CASE(deferredDsdTakeoverWithoutAutoSeekLeavesTransportToCaller)
        NT_CASE(declinedDsdSkipsContiguousBlockUntilPlaybackStarts)
        NT_CASE(stopAfterStartsUnarmed)
        NT_CASE(stopAfterDeadlineExpiresAfterShortDuration)
        NT_CASE(stopAfterDeadlineArmsWhilePlaying)
        NT_CASE(stopAfterSongGivesTheNextItsOwnPlayInstance)
        NT_CASE(stopAfterDeadlineArmsWhilePaused)
        NT_CASE(stopAfterDeadlineDisarmsAtQueueExhaustion)
        NT_CASE(stopAfterPauseDoesNotDisarm)
        NT_CASE(stopAfterReplacementAfterFinalConditionDoesNotTrigger)
        NT_CASE(stopAfterReplacementAndCancellationRestorePreparation)
        NT_CASE(stopAfterManualStopDisarms)
        NT_CASE(stopAfterManualNavigationDoesNotDecrement)
        NT_CASE(stopAfterBackendFinishConsumesOnce)
        NT_CASE(stopAfterGaplessAdvanceConsumesOnce)
        NT_CASE(stopAfterFinalGaplessAdvancePausesActualRow)
        NT_CASE(nextStartsAQueueWithoutCurrentSong)
        NT_CASE(stagedStartResumesStoppedSourceViaToggle)
        NT_CASE(pausedSilentStartDoesNotNotifyOnPlay)
        NT_CASE(stagedStartSurvivesQueuePreservingMutations)
        NT_CASE(resetQueueChangedCurrentClearsStagedStart)
        NT_CASE(queueResetEmitsOnceOnlyForReset)
        NT_CASE(insertTracksAtAdjustsCurrentIndexAndIsUndoable)
        NT_CASE(deduplicateQueueKeepsPlayingOccurrenceAndSupportsUndoRedo)
        NT_CASE(multiStepQueueUndoRedoPreservesPlayback)
        NT_CASE(stopAfterOrdinaryPauseResumeDoesNotDuplicateNotification)
        NT_CASE(stopAfterManualNavigationClearsStagedNotification)
        NT_CASE(stopAfterLateSuppressionCommitsPreparedShuffleRow)
        NT_CASE(prepareNextKeepsNestedPreparationTarget)
        NT_CASE(stopAfterRepeatOneCountsCompletions)
        NT_CASE(stopAfterFinalRepeatOneStagesCurrentRow)
        NT_CASE(stopAfterFinalCompletionStagesExistingRow)
        NT_CASE(stopAfterFinalCompletionStagesExtensionRow)
        NT_CASE(resetQueuePreservesDistinctOccurrences)
        NT_CASE(pendingPlayFollowsOccurrence)
        NT_CASE(supersededPlayRejectsLateResolve)
        NT_CASE(expiredPreparedLeaseResolvesAgain)
        NT_CASE(preparedQueueEditAndDeeperPushback)
        NT_CASE(openingPurgeFollowsAccountLeaseAndQualityChanges)
        NT_CASE(stopAfterFinalCompletionRejectsUnresolvableCandidate)
        NT_CASE(stopAfterFinalCompletionRejectsDsdPredecessor)
        NT_CASE(stopAfterFinalCompletionRejectsDsdCandidate)
        NT_CASE(stopAfterFinalCompletionRejectsSkipPlan)
        NT_CASE(stopAfterFinalCompletionRejectsDsdTakeoverPlan)
        NT_CASE(stopAfterJitRadioLeavesQueueStopped)
        NT_CASE(stopAfterExhaustionDisarms)
        NT_CASE(declinedDsdUnderRepeatAllStopsInsteadOfLooping)
        NT_CASE(inactiveShufflePercentPreservesGaplessHandoff)
        NT_CASE(radioJitCommitsOnlyAfterPlaybackAdmission)
        NT_CASE(radioJitExtensionAdmissionStaysOutOfQueueUntilAdmitted)
        NT_CASE(dsdTakeoverAcceptanceRevalidatesPathBeforeCommit)
        NT_CASE(patchExtensionIdentityPreservesServiceArtworkAndBackfillsDuration)
        NT_CASE(extensionStreamResolveBackfillsMetadataAndDoesNotEmitOnRatingEdits)
        NT_CASE(mergeExtensionTrackMetadataBackfillsDatesArtAndRatingsInPlace)
        NT_CASE(startResolvedTrackBackfillSurvivesQueueDetachAndSnapshotRelease)
        NT_CASE(freshServiceLikeStateReplacesExisting)
        NT_CASE(serviceDeferralCancellationAndNoEarlyMutation)
        NT_CASE(publicListingDuplicateMetadataAndArtworkPreservation)
        NT_CASE(mediaResolveProvisionalArtworkNeverOverwritesRealCover)
        NT_CASE(artworkMetadataPreservesOwnerAndVersion)
        NT_CASE(artworkConfidenceChangeDropsOldBytes)
        NT_CASE(artworkCompletionMatchesOnlyProvenAccountAndRequestedRef)
        NT_CASE(insertContinuationTracksPreservesPlaybackPlayNextAndUndo)
        NT_CASE(brokenLocalSongIsPassedOver)
        NT_CASE(brokenSongsThatSoundedDoNotAddUp)
        NT_CASE(brokenShortQueueStopsAfterOneRound)
        NT_CASE(brokenSongsInARowStopOnTheError)
        NT_CASE(failuresThatAreNotTheSongStayOnTheError)
        NT_CASE(appendAndPlayHonorsExplicitInsertRow)
        NT_CASE(stopAfterStageDefersDurableStartUntilPlay)
        NT_CASE(pausedRowRemovalDefersDurableStartUntilPlay)
        NT_CASE(pausedAndStagedResolveFailureStopsWithoutAudibleSkip)
        NT_CASE(audibleUserStartResolveFailureStillSkipsForward)
        NT_CASE(insertTracksAtPreservesPlayNextAboveCurrentAndAfterBoundary)
        NT_CASE(undoAndRedoStabilizeGaplessHandoffBeforeMutatingQueue)
        NT_CASE(seekPastEndDoesNotConsumeStopAfterCompletions)
        NT_CASE(transientExtensionBusyRetriesOnceBeforeSkipping)
    NT_END_SUITE()

    void init();
    void anotherFormatReopensAnOutputThatKeepsItsOwn();
    void playAtStartsTrackAndPreparesNext();
    void appendAndPlayJumpsToExistingEntry();
    void playTracksNextInsertsAfterCurrent();
    void queueMutationStabilizesAudibleSuccessorBeforeReordering();
    void removingCurrentAdvancesPlayback();
    void removingCurrentWhilePausedStaysPausedOnNext();
    void playNextComesBeforeShufflePicks();
    void removingLastTrackClearsPlayback();
    void removalFiltersInvalidRowsAndMarksSuccessorAutomatic();
    void removingOtherRowDoesNotRepresentCurrentTrack();
    void removingTheLastSongEndsLikeTheQueue();
    void clearKeepingCurrentDoesNotRepresentCurrentTrack();
    void unresolvableTrackSkipsWithoutLeavingOldAudio();
    void allUnresolvableRepeatQueueStops();
    void nextAtEndDoesNotRestartCurrent();
    void playControlsRestartCurrentAfterBackendError();
    void toggleWhileWaitingForOutputPauses();
    void playPauseWhileSongIsFetched();
    void gaplessAdvanceMovesIndexWithoutReveal();
    void finishedAtEndOfQueueStops();
    void stopAfterAlbumFollowsTheQueue();
    void trackFinishedEmittedOnBackendFinish();
    void trackFinishedEmittedOnGaplessAdvance();
    void backendFinishMarksNonGaplessAdvanceAutomatic();
    void explicitJumpCollapsesPlayNext();
    void largeQueueEditsStayQuick();
    void clearKeepingCurrentKeepsOnlyCurrent();
    void metadataPatchUpdatesRowsWithoutQueueReset();
    void missingPatchUpdatesRowsWithoutQueueReset();
    void repeatAllWrapsAtEndOfQueue();
    void repeatAllGaplesslyPreparesFirstTrack();
    void aSongAddedAtTheWrapWithdrawsTheFirstOne();
    void removingLoadingSongKeepsTransportIntent();
    void repeatOneReplaysCurrentTrack();
    void shuffleVisitsEveryTrackOnceThenStops();
    void shufflePreviousRetracesHistory();
    void shuffleNextReplaysForwardAfterPrevious();
    void shuffleManualPickRefreshesBucketAndPreservesPrevious();
    void shuffleAppendAndPlayRefreshesBucket();
    void shuffleBackwardJumpDoesNotBadgePlayNext();
    void linearPreviousDoesNotBadgeDepartedRowAsPlayNext();
    void previousAndDirectJumpEmitNavigationSignal();
    void libraryShuffleInjectsLibraryTrack();
    void removingOnlySongEndsItsSession();
    void radioShuffleAtPercent100InjectsRadioProviderTrack();
    void radioShuffleAtPercent0UsesQueueShuffle();
    void explicitRadioActiveTakesPrecedenceOverRadioShuffleRoll();
    void radioMidQueueAdvancesLinearly();
    void radioManualAppendMidQueueAdvancesBeforeProvider();
    void radioAtEndInjectsProviderPickOnAutoAdvance();
    void radioAtEndInjectsProviderPickOnManualNext();
    void radioJitPlaysPreparedPickWithOneProviderCallPerStep();
    void radioJitCommitsOnlyPlayedPicks();
    void radioJitDeclinedPickIsReplacedByFreshPick();
    void previousPassesMissingFiles();
    void laterRequestEndsTheSearchForAnEarlierSong();
    void radioProviderReplacementDropsPreparedPick();
    void radioEmptyProviderFallsBackToEndOfQueue();
    void radioInactiveLeavesShuffleUntouched();
    void libraryShuffleDrawsOncePerStep();
    void radioShuffleDrawsOncePerStep();
    void libraryShufflePullRateMatchesPercent();
    void queueShuffleNextRepicksPreparedRow();
    void preparedPullYieldsToReplacedQueue();
    void preparedPullYieldsToLoweredPercent();
    void raisedShufflePercentReplacesGaplessPreload();
    void undoShowsTheRestoredCurrentSong();
    void preparedPullYieldsToShuffleModeChange();
    void preparedPullYieldsToMissingTrack();
    void providerInstalledAfterPreparingIsConsulted();
    void dsdTakeoverDefersThenStartsNatively();
    void aStartCarriesItsPosition();
    void deferredDsdTakeoverRestoresSavedPosition();
    void deferredDsdTakeoverSeeksWhenTheDeviceHasOpened();
    void deferredDsdTakeoverWithoutAutoSeekLeavesTransportToCaller();
    void declinedDsdSkipsContiguousBlockUntilPlaybackStarts();
    void stopAfterStartsUnarmed();
    void stopAfterDeadlineExpiresAfterShortDuration();
    void stopAfterDeadlineArmsWhilePlaying();
    void stopAfterSongGivesTheNextItsOwnPlayInstance();
    void stopAfterDeadlineArmsWhilePaused();
    void stopAfterDeadlineDisarmsAtQueueExhaustion();
    void stopAfterPauseDoesNotDisarm();
    void stopAfterReplacementAfterFinalConditionDoesNotTrigger();
    void stopAfterReplacementAndCancellationRestorePreparation();
    void stopAfterManualStopDisarms();
    void stopAfterManualNavigationDoesNotDecrement();
    void stopAfterBackendFinishConsumesOnce();
    void stopAfterGaplessAdvanceConsumesOnce();
    void stopAfterFinalGaplessAdvancePausesActualRow();
    void nextStartsAQueueWithoutCurrentSong();
    void stagedStartResumesStoppedSourceViaToggle();
    void pausedSilentStartDoesNotNotifyOnPlay();
    void stagedStartSurvivesQueuePreservingMutations();
    void resetQueueChangedCurrentClearsStagedStart();
    void queueResetEmitsOnceOnlyForReset();
    void insertTracksAtAdjustsCurrentIndexAndIsUndoable();
    void deduplicateQueueKeepsPlayingOccurrenceAndSupportsUndoRedo();
    void multiStepQueueUndoRedoPreservesPlayback();
    void stopAfterOrdinaryPauseResumeDoesNotDuplicateNotification();
    void stopAfterManualNavigationClearsStagedNotification();
    void stopAfterLateSuppressionCommitsPreparedShuffleRow();
    void prepareNextKeepsNestedPreparationTarget();
    void stopAfterRepeatOneCountsCompletions();
    void stopAfterFinalRepeatOneStagesCurrentRow();
    void stopAfterFinalCompletionStagesExistingRow();
    void stopAfterFinalCompletionStagesExtensionRow();
    void resetQueuePreservesDistinctOccurrences();
    void pendingPlayFollowsOccurrence();
    void supersededPlayRejectsLateResolve();
    void expiredPreparedLeaseResolvesAgain();
    void preparedQueueEditAndDeeperPushback();
    void openingPurgeFollowsAccountLeaseAndQualityChanges();
    void stopAfterFinalCompletionRejectsUnresolvableCandidate();
    void stopAfterFinalCompletionRejectsDsdPredecessor();
    void stopAfterFinalCompletionRejectsDsdCandidate();
    void stopAfterFinalCompletionRejectsSkipPlan();
    void stopAfterFinalCompletionRejectsDsdTakeoverPlan();
    void stopAfterJitRadioLeavesQueueStopped();
    void stopAfterExhaustionDisarms();
    void declinedDsdUnderRepeatAllStopsInsteadOfLooping();
    void inactiveShufflePercentPreservesGaplessHandoff();
    void radioJitCommitsOnlyAfterPlaybackAdmission();
    void radioJitExtensionAdmissionStaysOutOfQueueUntilAdmitted();
    void dsdTakeoverAcceptanceRevalidatesPathBeforeCommit();
    void patchExtensionIdentityPreservesServiceArtworkAndBackfillsDuration();
    void extensionStreamResolveBackfillsMetadataAndDoesNotEmitOnRatingEdits();
    void mergeExtensionTrackMetadataBackfillsDatesArtAndRatingsInPlace();
    void startResolvedTrackBackfillSurvivesQueueDetachAndSnapshotRelease();
    void freshServiceLikeStateReplacesExisting();
    void serviceDeferralCancellationAndNoEarlyMutation();
    void publicListingDuplicateMetadataAndArtworkPreservation();
    void mediaResolveProvisionalArtworkNeverOverwritesRealCover();
    void artworkMetadataPreservesOwnerAndVersion();
    void artworkConfidenceChangeDropsOldBytes();
    void artworkCompletionMatchesOnlyProvenAccountAndRequestedRef();
    void insertContinuationTracksPreservesPlaybackPlayNextAndUndo();
    void brokenLocalSongIsPassedOver();
    void brokenSongsThatSoundedDoNotAddUp();
    void brokenShortQueueStopsAfterOneRound();
    void brokenSongsInARowStopOnTheError();
    void failuresThatAreNotTheSongStayOnTheError();
    void appendAndPlayHonorsExplicitInsertRow();
    void stopAfterStageDefersDurableStartUntilPlay();
    void pausedRowRemovalDefersDurableStartUntilPlay();
    void pausedAndStagedResolveFailureStopsWithoutAudibleSkip();
    void audibleUserStartResolveFailureStillSkipsForward();
    void insertTracksAtPreservesPlayNextAboveCurrentAndAfterBoundary();
    void undoAndRedoStabilizeGaplessHandoffBeforeMutatingQueue();
    void seekPastEndDoesNotConsumeStopAfterCompletions();
    void transientExtensionBusyRetriesOnceBeforeSkipping();

private:
    // A natural end as the backend reports it: the preloaded row takes over
    // gaplessly, or, with nothing preloaded, the track finishes.
    void endTrackNaturally();
    // Installs a library provider that proposes "/lib-1", "/lib-2", ... and
    // records every proposal.
    void installCountingLibraryProvider(std::vector<std::string> &proposed);

    FakeBackend *m_backend = nullptr;   // owned by m_core
    std::unique_ptr<PlayerCore> m_core;
};

void PlayerCoreTest::init()
{
    m_backend = new FakeBackend;
    m_core = std::make_unique<PlayerCore>(m_backend);
}

// Joined songs share one output stream. When that stream keeps the format it was
// opened with, a song in another format starts on its own.
void PlayerCoreTest::anotherFormatReopensAnOutputThatKeepsItsOwn()
{
    auto tracks = makeTracks({"/a", "/b", "/c", "/d"});
    for (auto &track : tracks) {
        track.sampleRateHz = 44100;
        track.channels = 2;
        track.bitDepth = 16;
    }
    tracks[2].sampleRateHz = 96000;
    tracks[3].sampleRateHz = 0;
    for (const bool follows : {true, false}) {
        m_backend->followsFormats = follows;
        m_core->resetQueue(tracks);
        m_core->playAt(0);
        NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));
        m_core->playAt(1);
        NT_COMPARE(m_backend->preparedUrls.back(), follows ? fileUrl("/c") : std::string());
        if (!follows) {
            m_backend->finished();
            NT_COMPARE(m_backend->playedUrls.back(), fileUrl("/c"));
        }
        // A format that is not known is no reason for a gap.
        m_core->playAt(2);
        NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/d"));
    }
}

void PlayerCoreTest::playAtStartsTrackAndPreparesNext()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    nt::SignalSpy started(m_core.get()->currentTrackChanged);

    m_core->playAt(0);

    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->currentTrack().path, std::string("/a"));
    NT_COMPARE(started.count(), 1);
    NT_COMPARE(m_backend->playedUrls.size(), 1);
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl("/a"));
    // The gapless "next" buffer must point at the following queue row.
    NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));
}

void PlayerCoreTest::appendAndPlayJumpsToExistingEntry()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);

    m_core->appendAndPlay(makeTrack("/b"));
    NT_COMPARE(m_core->queue().size(), std::size_t(2));  // no duplicate appended
    NT_COMPARE(m_core->queueIndex(), 1);

    nt::SignalSpy aboutToAdd(m_core.get()->aboutToAddTracks);
    m_core->appendAndPlay(makeTrack("/c"));
    NT_COMPARE(aboutToAdd.count(), 1);
    NT_COMPARE(m_core->queue().size(), std::size_t(3));
    NT_COMPARE(m_core->queueIndex(), 2);
    NT_COMPARE(m_core->currentTrack().path, std::string("/c"));

    auto selected = makeTrack("/original");
    selected.localFile = LocalFileIdentity{"file", 2, {}};
    auto restored = selected;
    restored.queueOccurrenceBody = {'r','e','s','t','o','r','e','d'};
    m_core->resetQueue({restored});
    m_core->setPathResolver([](const Track &entry) -> std::string {
        return entry.queueOccurrenceBody.empty() ? entry.path : std::string("/alternate");
    });
    m_core->appendAndPlay(selected);
    NT_COMPARE(m_core->queue().size(), std::size_t(2));
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl(selected.path));
}

void PlayerCoreTest::playTracksNextInsertsAfterCurrent()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);

    m_core->playTracksNext(makeTracks({"/x", "/y"}));
    NT_COMPARE(m_core->queue().size(), std::size_t(4));
    NT_COMPARE(m_core->queue().at(1).path, std::string("/x"));
    NT_COMPARE(m_core->queue().at(2).path, std::string("/y"));
    NT_COMPARE(m_core->playNextInsertIndex(), 3);
    // A second batch lands after the first (batch ordering is preserved).
    m_core->playTracksNext(makeTracks({"/z"}));
    NT_COMPARE(m_core->queue().at(3).path, std::string("/z"));
    NT_COMPARE(m_core->playNextInsertIndex(), 4);
    // The prepared next must follow the new order.
    NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/x"));
}

void PlayerCoreTest::queueMutationStabilizesAudibleSuccessorBeforeReordering()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(0);
    m_backend->commitOnStabilize = true;

    m_core->playTracksNext(makeTracks({"/x"}));

    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->queue().at(2).path, std::string("/x"));
    NT_VERIFY(m_backend->stabilizeCalls > 0);
}

void PlayerCoreTest::removingCurrentAdvancesPlayback()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);  // playing /b
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl("/b"));

    nt::SignalSpy changed(m_core.get()->currentTrackChanged);
    m_core->removeRows({1});  // remove the track that's playing

    NT_COMPARE(m_core->queue().size(), std::size_t(2));
    NT_COMPARE(m_core->queueIndex(), 1);
    // It advances onto and plays the successor (/c) rather than leaving the
    // removed /b audio playing.
    NT_COMPARE(m_core->currentTrack().path, std::string("/c"));
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl("/c"));
    NT_COMPARE(std::get<0>(changed.last()).path, std::string("/c"));
    NT_COMPARE(std::get<1>(changed.last()), true);  // new track playing → scrobbler notified
}

void PlayerCoreTest::playNextComesBeforeShufflePicks()
{
    const auto asked = [this](bool byGaplessChange) {
        if (byGaplessChange) {
            NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/first"));
            m_backend->preparedTrackStarted();
            NT_COMPARE(m_core->currentTrack().path, std::string("/first"));
        } else {
            m_core->next();
            NT_COMPARE(m_backend->playedUrls.back(), fileUrl("/first"));
        }
        // The second song still belongs to the region, and nothing else does.
        NT_COMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 2);
        m_backend->finished();
        NT_COMPARE(m_core->currentTrack().path, std::string("/second"));
        NT_COMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 1);
    };
    m_core->setRandomTrackProvider([](int, const std::unordered_set<std::string> &) {
        return makeTracks({"/pulled"});
    });
    m_core->setLibraryShufflePercent(100);
    for (const ShuffleMode mode : {ShuffleMode::Queue, ShuffleMode::Library}) {
        for (const unsigned seed : {1u, 2u, 3u, 4u, 5u, 6u}) {
            m_core->setShuffleMode(mode);
            m_core->seedRandom(seed);
            m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d", "/e", "/f"}));
            m_core->playAt(0);
            m_core->playTracksNext(makeTracks({"/first", "/second"}));
            asked(seed % 2 == 0);
        }
    }

    // Going back leaves a trail of songs already heard. The request still wins.
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d", "/e", "/f"}));
    m_core->playAt(0);
    m_core->next();
    m_core->next();
    m_core->previous();
    m_core->playTracksNext(makeTracks({"/first", "/second"}));
    asked(false);
}

void PlayerCoreTest::removingCurrentWhilePausedStaysPausedOnNext()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);
    m_core->togglePlayPause();  // pause on /b
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);

    m_core->removeRows({1});
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->currentTrack().path, std::string("/c"));
    // Stay paused, but on the new current so the backend source matches the queue.
    NT_COMPARE(m_backend->loadedPausedUrls.back(), fileUrl("/c"));
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
}

void PlayerCoreTest::removingLastTrackClearsPlayback()
{
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);

    nt::SignalSpy cleared(m_core.get()->playbackCleared);
    m_core->removeRows({0});
    NT_VERIFY(m_core->queue().empty());
    NT_COMPARE(m_core->queueIndex(), -1);
    NT_VERIFY(m_core->currentTrack().path.empty());
    NT_COMPARE(cleared.count(), 1);
    NT_VERIFY(m_backend->stopCalls > 0);
}

void PlayerCoreTest::removalFiltersInvalidRowsAndMarksSuccessorAutomatic()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);
    nt::SignalSpy indexChanged(m_core.get()->currentIndexChanged);

    m_core->removeRows({-1, 1, 99});

    NT_COMPARE(m_core->queue().size(), std::size_t(2));
    NT_COMPARE(m_core->currentTrack().path, std::string("/c"));
    NT_COMPARE(indexChanged.count(), 1);
    NT_COMPARE(std::get<0>(indexChanged.first()), 1);
    NT_COMPARE(std::get<1>(indexChanged.first()), false);
}

void PlayerCoreTest::removingTheLastSongEndsLikeTheQueue()
{
    using State = PlaybackBackend::State;
    const auto paths = [this] {
        std::vector<std::string> result;
        for (const Track &track : m_core->queue()) result.push_back(track.path);
        return result;
    };
    const auto start = [this](int row) {
        m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d"}));
        m_core->playAt(row);
        m_backend->playedUrls.clear();
    };

    // Nothing follows, so the music stops. The rest of the queue stays.
    start(3);
    m_core->removeRows({3});
    NT_VERIFY(m_backend->playedUrls.empty());
    NT_COMPARE(m_backend->state(), State::Stopped);
    NT_COMPARE(paths(), (std::vector<std::string>{"/a", "/b", "/c"}));
    NT_COMPARE(m_core->currentTrack().path, std::string("/c"));

    // Undo brings the song back as the current one, and Play starts it.
    NT_VERIFY(m_core->undoQueueEdit());
    NT_COMPARE(paths(), (std::vector<std::string>{"/a", "/b", "/c", "/d"}));
    NT_COMPARE(m_core->queueIndex(), 3);
    NT_COMPARE(m_core->currentTrack().path, std::string("/d"));
    NT_COMPARE(m_backend->state(), State::Stopped);
    m_core->play();
    NT_COMPARE(m_backend->playedUrls, std::vector<std::string>{fileUrl("/d")});

    // Paused, the song before it is loaded and stays silent.
    start(3);
    m_core->pause();
    m_core->removeRows({3});
    NT_COMPARE(m_backend->state(), State::Paused);
    NT_COMPARE(m_core->currentTrack().path, std::string("/c"));

    // Repeat all goes on with the first song.
    m_core->setRepeatMode(RepeatMode::All);
    start(3);
    m_core->removeRows({2, 3});
    NT_COMPARE(m_backend->playedUrls, std::vector<std::string>{fileUrl("/a")});
    m_core->setRepeatMode(RepeatMode::Off);

    // Shuffle plays every song it has not played yet, wherever it stands.
    m_core->setShuffleMode(ShuffleMode::Queue);
    for (const unsigned seed : {1u, 2u, 3u, 4u, 5u, 6u}) {
        m_core->seedRandom(seed);
        start(3);
        m_core->removeRows({3});
        std::vector<std::string> heard;
        for (int i = 0; i < 6 && m_backend->state() == State::Playing; ++i) {
            heard.push_back(m_core->currentTrack().path);
            m_backend->finished();
        }
        std::ranges::sort(heard);
        NT_COMPARE(heard, (std::vector<std::string>{"/a", "/b", "/c"}));
    }
    // A song shuffle has played already is not repeated.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_core->next();
    m_backend->playedUrls.clear();
    m_core->removeRows({1});
    NT_VERIFY(m_backend->playedUrls.empty());
    NT_COMPARE(m_backend->state(), State::Stopped);
    m_core->setShuffleMode(ShuffleMode::Off);

    // A Radio session goes on with a new pick.
    m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) { return makeTracks({"/pick"}); });
    m_core->setRadioActive(true);
    start(3);
    m_core->removeRows({3});
    NT_COMPARE(m_backend->playedUrls, std::vector<std::string>{fileUrl("/pick")});
    NT_COMPARE(paths(), (std::vector<std::string>{"/a", "/b", "/c", "/pick"}));
}

void PlayerCoreTest::removingOtherRowDoesNotRepresentCurrentTrack()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);
    nt::SignalSpy represented(m_core.get()->currentTrackChanged);

    m_core->removeRows({0});

    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_COMPARE(represented.count(), 0);
}

void PlayerCoreTest::clearKeepingCurrentDoesNotRepresentCurrentTrack()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);
    nt::SignalSpy represented(m_core.get()->currentTrackChanged);

    m_core->clearKeepingCurrent();

    NT_COMPARE(m_core->queue().size(), std::size_t(1));
    NT_COMPARE(m_core->queue().front().path, std::string("/b"));
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(represented.count(), 0);
}

void PlayerCoreTest::unresolvableTrackSkipsWithoutLeavingOldAudio()
{
    m_core->resetQueue(makeTracks({"/a", "/missing", "/c"}));
    m_core->setPathResolver([](const Track &track) -> std::string {
        return track.path == "/missing" ? std::string() : track.path;
    });
    m_core->playAt(0);

    nt::SignalSpy unresolvable(m_core.get()->trackUnresolvable);
    m_core->playAt(1);

    NT_COMPARE(unresolvable.count(), 1);
    NT_COMPARE(std::get<0>(unresolvable.first()).path, std::string("/missing"));
    NT_COMPARE(m_core->queueIndex(), 2);
    NT_COMPARE(m_core->currentTrack().path, std::string("/c"));
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl("/c"));
}

void PlayerCoreTest::allUnresolvableRepeatQueueStops()
{
    m_core->resetQueue(makeTracks({"/missing-a", "/missing-b"}));
    m_core->setPathResolver([](const Track &) -> std::string { return {}; });
    m_core->setRepeatMode(RepeatMode::All);

    m_core->playAt(0);

    NT_VERIFY(m_backend->playedUrls.empty());
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
    NT_COMPARE(m_backend->stopCalls, 1);
}

void PlayerCoreTest::nextAtEndDoesNotRestartCurrent()
{
    m_core->resetQueue(makeTracks({"/only"}));
    m_core->playAt(0);
    const std::size_t playsBefore = m_backend->playedUrls.size();

    m_core->next();

    NT_COMPARE(m_backend->playedUrls.size(), playsBefore);
    NT_COMPARE(m_core->queueIndex(), 0);
}

void PlayerCoreTest::playControlsRestartCurrentAfterBackendError()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    NT_COMPARE(m_backend->playedUrls.size(), 1);

    m_backend->fail();
    m_core->play();
    NT_COMPARE(m_backend->playedUrls.size(), 2);
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl("/a"));

    m_backend->fail();
    m_core->togglePlayPause();
    NT_COMPARE(m_backend->playedUrls.size(), 3);
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl("/a"));
}

void PlayerCoreTest::toggleWhileWaitingForOutputPauses()
{
    // Buffering carries an intent to play; toggling must withdraw it rather
    // than ask the backend to resume again.
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);
    m_backend->waitForOutput();
    m_core->togglePlayPause();
    NT_COMPARE(m_backend->pauseCalls, 1);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    NT_COMPARE(m_backend->playedUrls.size(), 1);
}

void PlayerCoreTest::playPauseWhileSongIsFetched()
{
    class Resolver final : public MediaResolver {
    public:
        std::vector<Done> pending;
        bool loading = false;
        std::optional<ServiceRouteResult> trackRoute(
            const Track &track, ServiceRoutingTable::TrackUse = ServiceRoutingTable::TrackUse::Playback) const override
        {
            return ServiceRouteResult{loading ? ServiceRouteResult::Status::ConnectionsLoading
                                              : ServiceRouteResult::Status::Routed,
                                      "ext.demo", {}, "svc", track.path, {}, {}};
        }
        std::string playbackWaitReason(const Track &, const ServiceRouteResult &) const override
        {
            return loading ? "Waiting for accounts to load" : std::string();
        }
        Async::RequestId resolve(const Track &, ResolvePurpose, Done done) override
        {
            pending.push_back(std::move(done));
            return pending.size();
        }
        void cancel(Async::RequestId) override {}
        void finish()
        {
            Async::Result<PlayableSource> result;
            result.status = Async::Status::Ok;
            PlayableSource source;
            source.url = "https://example.invalid/stream";
            source.extensionId = "ext.demo";
            result.value = std::move(source);
            auto done = std::move(pending.back());
            pending.pop_back();
            done(std::move(result));
        }
    } resolver;
    m_core->setMediaResolver(&resolver);
    const auto clearResolver = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });
    const Track local = makeTrack("/before");
    const Track service = makeTrack(MediaRef{"ext.demo", "fetched"}.toUri());

    // A queued song that is being fetched.
    m_core->resetQueue({service});
    m_core->playAt(0);
    m_core->togglePlayPause();
    resolver.finish();
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    m_core->playAt(0);
    m_core->togglePlayPause();
    m_core->togglePlayPause();
    resolver.finish();
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);

    // A chosen song that waits for its accounts. The song before it stays out of the way.
    m_core->resetQueue({local, service}, 0, 1);
    m_core->playAt(0);
    const auto played = m_backend->playedUrls.size();
    resolver.loading = true;
    m_core->playAt(1, true, false, /*explicitJump=*/true);
    m_core->togglePlayPause();
    m_core->play();
    NT_COMPARE(m_backend->playedUrls.size(), played);
    m_core->togglePlayPause();
    resolver.loading = false;
    m_core->serviceRoutingChanged();
    resolver.finish();
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);

    // A Radio pick that is not in the queue yet.
    m_core->setRadioProvider([&](int, const std::unordered_set<std::string> &) { return std::vector<Track>{service}; });
    m_core->setRadioActive(true);
    m_core->resetQueue({local}, 0, 1);
    m_core->playAt(0);
    m_core->next();
    m_core->togglePlayPause();
    resolver.finish();
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
}

void PlayerCoreTest::gaplessAdvanceMovesIndexWithoutReveal()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);

    nt::SignalSpy indexChanged(m_core.get()->currentIndexChanged);
    nt::SignalSpy started(m_core.get()->currentTrackChanged);
    m_backend->preparedTrackStarted();

    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_COMPARE(indexChanged.count(), 1);
    NT_COMPARE(std::get<1>(indexChanged.last()), false);  // not user-initiated
    NT_COMPARE(started.count(), 1);
    NT_COMPARE(std::get<1>(started.last()), true);  // scrobbler notified
    // End of queue: prepared next cleared.
    NT_COMPARE(m_backend->preparedUrls.back(), std::string());
}

void PlayerCoreTest::stopAfterAlbumFollowsTheQueue()
{
    using State = PlaybackBackend::State;
    const auto songs = [](const std::string &album, int count) {
        std::vector<Track> tracks;
        for (int i = 1; i <= count; ++i) {
            tracks.push_back(makeTrack("/" + album + std::to_string(i)));
            tracks.back().albumTitle = album;
        }
        return tracks;
    };
    const auto start = [&] {
        std::vector<Track> queue = songs("one", 4);
        std::ranges::copy(songs("two", 2), std::back_inserter(queue));
        m_core->resetQueue(queue);
        m_core->playAt(0);
    };
    const auto remaining = [this] { return m_core->stopAfterStatus().remainingCompletions; };
    // Plays on by itself and returns the songs that were heard to their end.
    const auto playOut = [this] {
        std::vector<std::string> heard;
        while (m_backend->state() == State::Playing && heard.size() < 20) {
            heard.push_back(m_core->currentTrack().path);
            if (heard.size() % 2 && !m_backend->preparedUrls.back().empty()) m_backend->preparedTrackStarted();
            else m_backend->finished();
        }
        return heard;
    };

    // A skipped song does not carry the stop into the next album.
    start();
    m_core->armStopAfterAlbum();
    NT_COMPARE(remaining(), 4);
    m_core->next();
    NT_COMPARE(remaining(), 3);
    NT_COMPARE(playOut(), (std::vector<std::string>{"/one2", "/one3", "/one4"}));
    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);

    // Songs added to play next are heard before the rest of the album.
    start();
    m_core->armStopAfterAlbum();
    m_core->playTracksNext(songs("extra", 2));
    NT_COMPARE(remaining(), 6);
    m_core->removeRows({3});
    NT_COMPARE(playOut(), (std::vector<std::string>{"/one1", "/extra1", "/extra2", "/one3", "/one4"}));

    // Songs without an album title are not an album.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_core->armStopAfterAlbum();
    NT_COMPARE(remaining(), 1);

    // Leaving the album gives up the stop.
    start();
    m_core->armStopAfterAlbum();
    m_core->playAt(4, true, false, /*explicitJump=*/true);
    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);

    // Repeat One waits until the album is over, and holds again after the stop is given up.
    m_core->setRepeatMode(RepeatMode::One);
    start();
    m_core->armStopAfterAlbum();
    NT_COMPARE(playOut(), (std::vector<std::string>{"/one1", "/one2", "/one3", "/one4"}));
    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    start();
    m_core->armStopAfterAlbum();
    m_core->cancelStopAfter();
    m_backend->finished();
    NT_COMPARE(m_core->currentTrack().path, std::string("/one1"));
    m_core->armStopAfterAlbum();
    m_core->playAt(4, true, false, /*explicitJump=*/true);
    m_backend->finished();
    NT_COMPARE(m_core->currentTrack().path, std::string("/two1"));

    // The end is the end of the queue as it is then, without the player's own additions.
    start();
    m_core->setRepeatMode(RepeatMode::All);
    m_core->armStopAfterQueueEnd();
    NT_COMPARE(remaining(), 6);
    m_core->playAt(4, true, false, /*explicitJump=*/true);
    NT_COMPARE(remaining(), 2);
    m_core->appendTracks(makeTracks({"/added"}));
    m_core->injectTracks(makeTracks({"/autoplay"}));
    NT_COMPARE(remaining(), 3);
    NT_COMPARE(playOut(), (std::vector<std::string>{"/two1", "/two2", "/added"}));

    // Shuffle stops once every song of the album was heard.
    for (const unsigned seed : {1u, 2u, 3u, 4u}) {
        m_core->setShuffleMode(ShuffleMode::Queue);
        m_core->seedRandom(seed);
        start();
        m_core->armStopAfterAlbum();
        const auto heard = playOut();
        const std::unordered_set<std::string> all(heard.begin(), heard.end());
        for (const char *path : {"/one1", "/one2", "/one3", "/one4"}) NT_VERIFY(all.contains(path));
        NT_VERIFY(heard.back().starts_with("/one"));
    }

    // A last song that cannot be played ends the album too.
    m_core->setShuffleMode(ShuffleMode::Off);
    m_core->setRepeatMode(RepeatMode::One);
    start();
    m_core->armStopAfterAlbum();
    for (int i = 0; i < 3; ++i) m_backend->finished();
    NT_COMPARE(m_core->currentTrack().path, std::string("/one4"));
    nt::SignalSpy stopped(m_core.get()->stopAfterTriggered);
    m_backend->failWith("decode_error");
    NT_TRY_COMPARE_WITH_TIMEOUT(stopped.count(), 1, 1000);
    NT_COMPARE(m_core->currentTrack().path, std::string("/one4"));
    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);

    // The next round of Repeat All does not bring back a song that was heard.
    m_core->setRepeatMode(RepeatMode::All);
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->resetQueue(songs("one", 2));
    m_core->playAt(0);
    m_core->armStopAfterAlbum();
    m_backend->finished();
    NT_COMPARE(remaining(), 1);
    m_core->setRepeatMode(RepeatMode::One);
    m_core->appendTracks(songs("two", 1));
    NT_COMPARE(remaining(), 1);
    NT_COMPARE(playOut(), (std::vector<std::string>{"/one2"}));

    // Shuffle adds no songs of its own on the way to the stop.
    int drawn = 0;
    m_core->setRandomTrackProvider([&drawn](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack("/library" + std::to_string(++drawn))};
    });
    m_core->setLibraryShufflePercent(100);
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->resetQueue(songs("one", 3));
    m_core->playAt(0);
    m_core->armStopAfterAlbum();
    NT_COMPARE(playOut().size(), std::size_t(3));
    NT_COMPARE(m_core->queue().size(), std::size_t(3));
}

void PlayerCoreTest::finishedAtEndOfQueueStops()
{
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);

    const int stopsBefore = m_backend->stopCalls;
    m_backend->finished();
    NT_COMPARE(m_backend->stopCalls, stopsBefore + 1);
    NT_COMPARE(m_core->queueIndex(), 0);  // queue position survives end-of-queue

    // With more rows, finished advances instead.
    m_core->resetQueue(makeTracks({"/a", "/b"}), 0, 1);
    m_backend->finished();
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl("/b"));
}

void PlayerCoreTest::trackFinishedEmittedOnBackendFinish()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}), 0, 1);
    m_core->playAt(0);

    nt::SignalSpy finished(m_core.get()->trackFinished);
    m_backend->finished();   // /a played out; auto-advance to /b

    NT_COMPARE(finished.count(), 1);
    NT_COMPARE(std::get<0>(finished.last()).path, std::string("/a"));
    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));

    // End-of-queue finish (no successor) still reports the outgoing track ended.
    finished.clear();
    m_backend->finished();
    NT_COMPARE(finished.count(), 1);
    NT_COMPARE(std::get<0>(finished.last()).path, std::string("/b"));
}

void PlayerCoreTest::trackFinishedEmittedOnGaplessAdvance()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);

    nt::SignalSpy finished(m_core.get()->trackFinished);
    m_backend->preparedTrackStarted();   // gapless takeover; finished() never fires

    NT_COMPARE(finished.count(), 1);
    NT_COMPARE(std::get<0>(finished.last()).path, std::string("/a"));
    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
}

void PlayerCoreTest::backendFinishMarksNonGaplessAdvanceAutomatic()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    nt::SignalSpy indexChanged(m_core.get()->currentIndexChanged);

    m_backend->finished();

    NT_COMPARE(indexChanged.count(), 1);
    NT_COMPARE(std::get<0>(indexChanged.first()), 1);
    NT_COMPARE(std::get<1>(indexChanged.first()), false);

    indexChanged.clear();
    m_core->next();
    NT_COMPARE(indexChanged.count(), 0); // final-row Next is a no-op

    m_core->playAt(0);
    indexChanged.clear();
    m_core->next();
    NT_COMPARE(indexChanged.count(), 1);
    NT_COMPARE(std::get<0>(indexChanged.first()), 1);
    NT_COMPARE(std::get<1>(indexChanged.first()), true);
}

void PlayerCoreTest::largeQueueEditsStayQuick()
{
    constexpr int kRows = 8000;
    std::vector<std::string> paths;
    for (int i = 0; i < kRows; ++i) paths.push_back("/" + std::to_string(i));
    const auto order = [this] {
        std::vector<std::string> ids;
        for (const Track &track : m_core->queue()) ids.push_back(track.queueOccurrenceId);
        return ids;
    };
    m_core->resetQueue(makeTracks(paths), 0, 1);
    std::vector<int> all;
    std::vector<int> scattered;
    for (int row = 1; row < kRows; ++row) {
        all.push_back(row);
        if (row % 3 != 0) scattered.push_back(row);
    }

    // Each edit and its undo and redo take milliseconds. The limit leaves room
    // for a busy computer, and work that grows with the square of the queue
    // length exceeds it many times over.
    const std::vector<std::function<void()>> edits{
        [&] { m_core->insertTracksAt(1, makeTracks(paths)); },
        [&] { m_core->playTracksNext(makeTracks(paths)); },
        [&] { m_core->appendTracks(makeTracks(paths)); },
        [&] { m_core->moveRows(all, 0); },
        [&] { m_core->moveRows(scattered, kRows); },
        [&] { m_core->removeRows(all); },
        [&] { m_core->removeRows(scattered); },
    };
    for (const auto &edit : edits) {
        const auto before = order();
        ElapsedTimer elapsed;
        elapsed.start();
        edit();
        const auto after = order();
        NT_VERIFY(after != before);
        NT_COMPARE(std::unordered_set<std::string>(after.begin(), after.end()).size(), after.size());
        NT_VERIFY(m_core->undoQueueEdit());
        NT_VERIFY(order() == before);
        NT_VERIFY(m_core->redoQueueEdit());
        NT_VERIFY(order() == after);
        NT_VERIFY(m_core->undoQueueEdit());
        NT_VERIFY(order() == before);
        NT_VERIFY(elapsed.elapsed() < 2000);
    }
}

void PlayerCoreTest::explicitJumpCollapsesPlayNext()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d"}));
    m_core->playAt(0);
    m_core->playTracksNext(makeTracks({"/x"}));
    NT_COMPARE(m_core->playNextInsertIndex(), 2);

    m_core->playAt(3, true, false, /*explicitJump=*/true);
    NT_COMPARE(m_core->playNextInsertIndex(), 4);
}

void PlayerCoreTest::clearKeepingCurrentKeepsOnlyCurrent()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);

    m_core->clearKeepingCurrent();
    NT_COMPARE(m_core->queue().size(), std::size_t(1));
    NT_COMPARE(m_core->queue().front().path, std::string("/b"));
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
}

void PlayerCoreTest::metadataPatchUpdatesRowsWithoutQueueReset()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);

    nt::SignalSpy queueReset(m_core.get()->queueChanged);
    nt::SignalSpy rowsChanged(m_core.get()->queueTracksChanged);
    nt::SignalSpy currentUpdated(m_core.get()->currentTrackUpdated);

    Track patched = makeTrack(std::string("/b"));
    patched.title = "patched b";
    m_core->patchTracksFromMetadata({patched});

    NT_COMPARE(queueReset.count(), 0);
    NT_COMPARE(rowsChanged.count(), 1);
    NT_COMPARE(std::get<0>(rowsChanged.first()), std::vector<int>{1});
    NT_COMPARE(currentUpdated.count(), 0);
    NT_COMPARE(m_core->queue().at(1).title, std::string("patched b"));

    patched = makeTrack(std::string("/a"));
    patched.title = "patched a";
    m_core->patchTracksFromMetadata({patched});

    NT_COMPARE(queueReset.count(), 0);
    NT_COMPARE(rowsChanged.count(), 2);
    NT_COMPARE(std::get<0>(rowsChanged.last()), std::vector<int>{0});
    NT_COMPARE(currentUpdated.count(), 1);
    NT_COMPARE(std::get<0>(currentUpdated.last()).title, std::string("patched a"));
}

void PlayerCoreTest::missingPatchUpdatesRowsWithoutQueueReset()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);

    nt::SignalSpy queueReset(m_core.get()->queueChanged);
    nt::SignalSpy rowsChanged(m_core.get()->queueTracksChanged);
    nt::SignalSpy currentUpdated(m_core.get()->currentTrackUpdated);

    m_core->markTracksMissing({"/a", "/b"});

    NT_COMPARE(queueReset.count(), 0);
    NT_COMPARE(rowsChanged.count(), 1);
    NT_COMPARE(std::get<0>(rowsChanged.first()), std::vector<int>({0, 1}));
    NT_VERIFY(m_core->queue().at(0).missing);
    NT_VERIFY(m_core->queue().at(1).missing);
    NT_VERIFY(m_core->currentTrack().missing);
    NT_COMPARE(currentUpdated.count(), 1);
}

void PlayerCoreTest::repeatAllWrapsAtEndOfQueue()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setRepeatMode(RepeatMode::All);
    m_core->playAt(1);

    // Auto-advance past the last track wraps to the first.
    m_backend->finished();
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->currentTrack().path, std::string("/a"));

    // A manual Next on the last track wraps too.
    m_core->playAt(1);
    m_core->next();
    NT_COMPARE(m_core->queueIndex(), 0);
}

void PlayerCoreTest::removingLoadingSongKeepsTransportIntent()
{
    // The song waits for its sound device or fills its buffer.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_backend->waitForOutput();
    m_core->removeRows({0});
    NT_COMPARE(m_backend->playedUrls, (std::vector<std::string>{fileUrl("/a"), fileUrl("/b")}));
    NT_VERIFY(m_backend->loadedPausedUrls.empty());

    // The song is being fetched from its service.
    DeferredMediaResolver resolver;
    m_core->setMediaResolver(&resolver);
    const auto clearResolver = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });
    for (const bool paused : {false, true}) {
        m_core->resetQueue({makeTrack(MediaRef{"ext.demo", "song"}.toUri()), makeTrack("/next")});
        m_core->playAt(0);
        NT_VERIFY(m_core->hasPendingServiceResolution());
        if (paused) m_core->pause();
        m_backend->playedUrls.clear();
        m_core->removeRows({0});
        NT_COMPARE(m_core->currentTrack().path, std::string("/next"));
        const std::vector<std::string> next{fileUrl("/next")};
        NT_COMPARE(paused ? m_backend->loadedPausedUrls : m_backend->playedUrls, next);
        NT_VERIFY((paused ? m_backend->playedUrls : m_backend->loadedPausedUrls).empty());
    }
}

void PlayerCoreTest::repeatAllGaplesslyPreparesFirstTrack()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setRepeatMode(RepeatMode::All);
    m_core->playAt(1);
    // On the last track the gapless buffer points at the wrap target.
    NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/a"));

    m_backend->preparedTrackStarted();
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->currentTrack().path, std::string("/a"));
}

void PlayerCoreTest::aSongAddedAtTheWrapWithdrawsTheFirstOne()
{
    for (const bool injected : {false, true}) {
        m_core->resetQueue(makeTracks({"/a", "/b"}));
        m_core->setRepeatMode(RepeatMode::All);
        const auto add = [&](const char *path) {
            const int before = m_backend->stabilizeCalls;
            if (injected) m_core->injectTracks(makeTracks({path}));
            else m_core->appendTracks(makeTracks({path}));
            return m_backend->stabilizeCalls - before;
        };
        m_core->playAt(0);
        // The second row stays next, and what plays is left alone.
        NT_COMPARE(add("/c"), 0);
        NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));

        m_core->playAt(2);
        NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/a"));
        NT_COMPARE(add("/d"), 1);
        NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/d"));

        // The first row may have begun to sound just before.
        m_core->playAt(3);
        m_backend->commitOnStabilize = true;
        NT_COMPARE(add("/e"), 1);
        NT_COMPARE(m_core->currentTrack().path, std::string("/a"));
        NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));
    }
}

void PlayerCoreTest::repeatOneReplaysCurrentTrack()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setRepeatMode(RepeatMode::One);
    m_core->playAt(0);
    // Repeat-one does not gaplessly preload anything.
    NT_COMPARE(m_backend->preparedUrls.back(), std::string());

    const int playsBefore = m_backend->playedUrls.size();
    m_backend->finished();
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_backend->playedUrls.size(), playsBefore + 1);
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl("/a"));

    // A manual Next still moves on rather than re-looping.
    m_core->next();
    NT_COMPARE(m_core->queueIndex(), 1);
}

void PlayerCoreTest::shuffleVisitsEveryTrackOnceThenStops()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->playAt(0);

    // Only one unvisited track remains, so the pick is deterministic.
    m_core->next();
    NT_COMPARE(m_core->queueIndex(), 1);

    // Both tracks have played and repeat is off: Next is a no-op.
    m_core->next();
    NT_COMPARE(m_core->queueIndex(), 1);
}

void PlayerCoreTest::shufflePreviousRetracesHistory()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->playAt(0);

    m_core->next();
    const int second = m_core->queueIndex();
    NT_VERIFY(second != 0);

    // Previous walks the shuffle history back to the starting track.
    m_core->previous();
    NT_COMPARE(m_core->queueIndex(), 0);
}

void PlayerCoreTest::shuffleNextReplaysForwardAfterPrevious()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d"}));
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->playAt(0);

    m_core->next();
    const int first = m_core->queueIndex();
    m_core->next();
    const int second = m_core->queueIndex();
    NT_VERIFY(first != 0);
    NT_VERIFY(second != first);

    // Retrace all the way back to the starting track.
    m_core->previous();
    NT_COMPARE(m_core->queueIndex(), first);
    m_core->previous();
    NT_COMPARE(m_core->queueIndex(), 0);

    // Next now replays the exact same forward order it just retraced, rather than
    // re-rolling a fresh shuffle pick: shuffle navigation is linear in memory.
    m_core->next();
    NT_COMPARE(m_core->queueIndex(), first);
    m_core->next();
    NT_COMPARE(m_core->queueIndex(), second);
}

void PlayerCoreTest::shuffleManualPickRefreshesBucketAndPreservesPrevious()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->playAt(0);
    m_core->next();
    NT_COMPARE(m_core->queueIndex(), 1);

    // Exhausted before the manual pick: without a bucket refresh, this would
    // leave no eligible next track.
    m_core->playAt(0, true, false, /*explicitJump=*/true);
    NT_COMPARE(m_core->queueIndex(), 0);
    m_core->next();
    NT_COMPARE(m_core->queueIndex(), 1);

    // The manual pick also becomes a normal navigation step for Previous.
    m_core->playAt(0, true, false, /*explicitJump=*/true);
    m_core->previous();
    NT_COMPARE(m_core->queueIndex(), 1);
}

void PlayerCoreTest::shuffleAppendAndPlayRefreshesBucket()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->playAt(0);
    m_core->next();
    NT_COMPARE(m_core->queueIndex(), 1);

    m_core->appendAndPlay(makeTrack("/a"));
    NT_COMPARE(m_core->queue().size(), std::size_t(2));
    NT_COMPARE(m_core->queueIndex(), 0);
    m_core->next();
    NT_COMPARE(m_core->queueIndex(), 1);

    m_core->appendAndPlay(makeTrack("/c"));
    NT_COMPARE(m_core->queue().size(), std::size_t(3));
    NT_COMPARE(m_core->queueIndex(), 2);
    m_core->next();
    NT_VERIFY(m_core->queueIndex() != 2);
}

void PlayerCoreTest::shuffleBackwardJumpDoesNotBadgePlayNext()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d"}));
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->playAt(0);
    // Under shuffle the next track is a random/remembered pick, not the row after
    // current, so the play-next region is meaningless and must stay collapsed:
    // every move keeps it at current+1 so no skipped-over rows are badged.
    NT_COMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 1);

    m_core->next();
    NT_COMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 1);
    m_core->next();
    NT_COMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 1);

    // Retracing backward must not leave a stale region spanning the skipped rows.
    m_core->previous();
    NT_COMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 1);
    m_core->previous();
    NT_COMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 1);
}

void PlayerCoreTest::linearPreviousDoesNotBadgeDepartedRowAsPlayNext()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);  // playing /b, empty play-next region ends at row 2
    NT_COMPARE(m_core->playNextInsertIndex(), 2);

    // Stepping back to /a used to keep the old boundary (2), turning the just
    // departed /b — region [1, 2) — into a spurious "play next" badge.
    m_core->previous();
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 1);

    // Same with a real pending play-next batch: Previous is a manual move, so
    // like an explicit jump it clears the batch instead of mis-spanning it.
    m_core->playAt(1);
    m_core->playTracksNext(makeTracks({"/x"}));
    NT_COMPARE(m_core->playNextInsertIndex(), 3);
    m_core->previous();
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 1);
}

void PlayerCoreTest::previousAndDirectJumpEmitNavigationSignal()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(1);

    // The signal fires before the outgoing track's play event is finalized so
    // telemetry can classify Back as navigation rather than rejection.
    nt::SignalSpy navigation(m_core.get()->aboutToNavigateWithoutRejecting);
    m_core->previous();
    NT_COMPARE(navigation.count(), 1);
    m_core->next();
    NT_COMPARE(navigation.count(), 1);
    m_core->playAt(1, true, false, /*explicitJump=*/true);
    NT_COMPARE(navigation.count(), 2);
}

void PlayerCoreTest::removingOnlySongEndsItsSession()
{
    std::vector<PlaybackSessionEvent> events;
    const auto connection = m_core->playbackSessionEvent.connect([&events](const PlaybackSessionEvent &event) {
        events.push_back(event);
    });
    std::int64_t now = 1000;
    m_core->setSessionClock([&now] { return now; });
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_backend->stateChanged(PlaybackBackend::State::Playing);
    for (const std::int64_t position : {0, 500, 1000, 1500}) {
        m_backend->positionChanged(position);
        now += 500;
    }
    NT_VERIFY(!m_core->currentPlaybackSessionId().empty());

    m_core->removeRows({0, 1});
    NT_VERIFY(m_core->currentPlaybackSessionId().empty());
    NT_COMPARE(static_cast<int>(events.back().kind), static_cast<int>(PlaybackSessionEvent::Kind::Ended));
    NT_COMPARE(static_cast<int>(events.back().endReason),
               static_cast<int>(PlaybackSessionEvent::EndReason::Stopped));
    NT_VERIFY(events.back().audibleMs > 0);

    // The next song opens a session of its own and ends nothing twice.
    const auto ended = [&events] {
        return std::ranges::count_if(events, [](const PlaybackSessionEvent &event) {
            return event.kind == PlaybackSessionEvent::Kind::Ended;
        });
    };
    m_core->resetQueue(makeTracks({"/c"}));
    m_core->playAt(0);
    m_backend->stateChanged(PlaybackBackend::State::Playing);
    m_backend->positionChanged(0);
    NT_COMPARE(ended(), std::ptrdiff_t{1});
}

void PlayerCoreTest::libraryShuffleInjectsLibraryTrack()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setRandomTrackProvider([](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack(std::string("/lib"))};
    });
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);  // always inject
    m_core->playAt(0);

    // A library injection is the player's own pick, not a user edit: it must
    // announce itself via aboutToInjectLibraryTrack so a playlist-backed queue
    // can keep it queue-only, and must NOT fire the user-add aboutToAddTracks.
    nt::SignalSpy injected(m_core.get()->aboutToInjectLibraryTrack);
    nt::SignalSpy userAdd(m_core.get()->aboutToAddTracks);

    m_core->next();
    NT_COMPARE(m_core->queue().size(), std::size_t(3));
    NT_COMPARE(m_core->queue().back().path, std::string("/lib"));
    NT_COMPARE(m_core->currentTrack().path, std::string("/lib"));
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl("/lib"));
    NT_COMPARE(injected.count(), 1);
    NT_COMPARE(std::get<0>(injected.first()).path, std::string("/lib"));
    NT_COMPARE(userAdd.count(), 0);
}

void PlayerCoreTest::radioShuffleAtPercent100InjectsRadioProviderTrack()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    int radioCalls = 0;
    m_core->setRadioProvider([&radioCalls](int, const std::unordered_set<std::string> &) {
        ++radioCalls;
        return std::vector<Track>{makeTrack(std::string("/radio"))};
    });
    m_core->setShuffleMode(ShuffleMode::Radio);
    m_core->setRadioShufflePercent(100);
    m_core->playAt(0);

    nt::SignalSpy injected(m_core.get()->aboutToInjectLibraryTrack);
    nt::SignalSpy userAdd(m_core.get()->aboutToAddTracks);

    m_core->next();
    NT_VERIFY(radioCalls > 0);
    NT_COMPARE(m_core->queue().size(), std::size_t(3));
    NT_COMPARE(m_core->queue().back().path, std::string("/radio"));
    NT_COMPARE(m_core->currentTrack().path, std::string("/radio"));
    NT_COMPARE(injected.count(), 1);
    NT_COMPARE(userAdd.count(), 0);
    NT_VERIFY(!m_core->radioActive());
}

void PlayerCoreTest::radioShuffleAtPercent0UsesQueueShuffle()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    int radioCalls = 0;
    m_core->setRadioProvider([&radioCalls](int, const std::unordered_set<std::string> &) {
        ++radioCalls;
        return std::vector<Track>{makeTrack(std::string("/radio"))};
    });
    m_core->setShuffleMode(ShuffleMode::Radio);
    m_core->setRadioShufflePercent(0);
    m_core->playAt(0);

    m_core->next();
    NT_COMPARE(radioCalls, 0);
    NT_COMPARE(m_core->queue().size(), std::size_t(3));
    NT_VERIFY(m_core->currentTrack().path == std::string("/b")
            || m_core->currentTrack().path == std::string("/c"));
}

void PlayerCoreTest::explicitRadioActiveTakesPrecedenceOverRadioShuffleRoll()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    int radioCalls = 0;
    m_core->setRadioProvider([&radioCalls](int, const std::unordered_set<std::string> &) {
        ++radioCalls;
        return std::vector<Track>{makeTrack(std::string("/radio"))};
    });
    m_core->setShuffleMode(ShuffleMode::Radio);
    m_core->setRadioShufflePercent(100);
    m_core->setRadioActive(true);
    m_core->playAt(0);

    m_core->next();
    NT_COMPARE(m_core->queue().size(), std::size_t(2));
    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_VERIFY(m_core->radioActive());
}

void PlayerCoreTest::dsdTakeoverDefersThenStartsNatively()
{
    Track dsd = makeTrack(std::string("/music/test.dsf"));
    dsd.codec = "dsf";
    m_core->resetQueue({dsd});
    m_core->setPlaybackStartPlanner([](const Track &track) {
        PlayerCore::PlaybackStartPlan plan;
        if (isDsdTrack(track)) {
            plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
            plan.device = "hw:3";
        }
        return plan;
    });
    nt::SignalSpy requested(m_core.get()->dsdTakeoverRequested);
    nt::SignalSpy started(m_core.get()->currentTrackChanged);

    m_core->playAt(0);

    NT_COMPARE(requested.count(), 1);
    NT_COMPARE(started.count(), 0);
    NT_VERIFY(m_backend->playedUrls.empty());
    NT_COMPARE(m_backend->stopCalls, 1);

    m_core->resolveDsdTakeover(true);

    NT_COMPARE(started.count(), 1);
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl(dsd.path));
    NT_COMPARE(m_backend->outputModes.back(), PlaybackBackend::OutputMode::NativeDsd);
    NT_COMPARE(m_backend->outputDevices.back(), std::string("hw:3"));
}

void PlayerCoreTest::aStartCarriesItsPosition()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}), 0);
    m_core->playAtPosition(1, 42000, false);
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl("/b"));
    NT_COMPARE(m_backend->startedAtMs, std::int64_t{42000});
    NT_COMPARE(m_backend->lastSeekMs, std::int64_t{42000});

    m_backend->lastSeekMs = -1;
    m_core->playAtPosition(0, 7000, true);
    NT_COMPARE(m_backend->loadedPausedUrls.back(), fileUrl("/a"));
    NT_COMPARE(m_backend->lastSeekMs, std::int64_t{7000});
}

void PlayerCoreTest::deferredDsdTakeoverRestoresSavedPosition()
{
    Track dsd = makeTrack(std::string("/music/restore.dsf"));
    dsd.codec = "dsf";
    m_core->resetQueue({dsd});
    m_core->setPlaybackStartPlanner([](const Track &) {
        PlayerCore::PlaybackStartPlan plan;
        plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
        plan.device = "hw:999";
        return plan;
    });

    m_core->playAt(0, false, true, false);
    NT_VERIFY(m_core->setPendingDsdResumePosition(42000));
    const auto pending = m_core->pendingDsdTakeoverRequest();
    NT_VERIFY(pending.has_value());
    NT_COMPARE(pending->track.path, dsd.path);
    NT_COMPARE(pending->resumePositionMs, std::int64_t{42000});
    NT_COMPARE(m_backend->lastSeekMs, std::int64_t{-1});

    m_core->resolveDsdTakeover(true);
    NT_COMPARE(m_backend->loadedPausedUrls.size(), 1);
    NT_COMPARE(m_backend->lastSeekMs, std::int64_t{-1});
    NT_TRY_COMPARE_WITH_TIMEOUT(m_backend->lastSeekMs, std::int64_t{42000}, 1000);
    NT_VERIFY(!m_core->pendingDsdTakeoverRequest().has_value());
}

void PlayerCoreTest::deferredDsdTakeoverSeeksWhenTheDeviceHasOpened()
{
    Track dsd = makeTrack("/music/slow-device.dsf");
    dsd.codec = "dsf";
    m_core->setPlaybackStartPlanner([](const Track &) {
        PlayerCore::PlaybackStartPlan plan;
        plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
        plan.device = "hw:999";
        return plan;
    });
    m_backend->loadPausedLeavesStopped = true;
    const auto acceptAt = [&](std::int64_t positionMs) {
        m_core->resetQueue({dsd, dsd});
        m_core->playAt(0, false, true, false);
        NT_VERIFY(m_core->setPendingDsdResumePosition(positionMs));
        m_backend->lastSeekMs = -1;
        m_core->resolveDsdTakeover(true);
    };
    const auto open = [&] {
        m_backend->pause();
        m_backend->stateChanged(PlaybackBackend::State::Paused);
    };

    // The device takes longer to open than any fixed delay would allow.
    acceptAt(42000);
    NT_WAIT(400);
    NT_COMPARE(m_backend->lastSeekMs, std::int64_t{-1});
    open();
    NT_TRY_COMPARE_WITH_TIMEOUT(m_backend->lastSeekMs, std::int64_t{42000}, 1000);

    // The saved position is applied once.
    m_backend->lastSeekMs = -1;
    open();
    NT_WAIT(20);
    NT_COMPARE(m_backend->lastSeekMs, std::int64_t{-1});

    // A seek or a stop in the meantime wins.
    acceptAt(42000);
    m_core->seekTo(7000);
    open();
    NT_WAIT(20);
    NT_COMPARE(m_backend->lastSeekMs, std::int64_t{7000});
    acceptAt(42000);
    m_core->stop();
    open();
    NT_WAIT(20);
    NT_COMPARE(m_backend->lastSeekMs, std::int64_t{-1});
}

void PlayerCoreTest::deferredDsdTakeoverWithoutAutoSeekLeavesTransportToCaller()
{
    Track dsd = makeTrack(std::string("/music/restore-external.dsf"));
    dsd.codec = "dsf";
    m_core->resetQueue({dsd});
    m_core->setPlaybackStartPlanner([](const Track &) {
        PlayerCore::PlaybackStartPlan plan;
        plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
        plan.device = "hw:999";
        return plan;
    });

    m_core->playAt(0, false, true, false);
    NT_VERIFY(m_core->setPendingDsdResumePosition(42000, /*seekOnResolve=*/false));
    const auto pending = m_core->pendingDsdTakeoverRequest();
    NT_VERIFY(pending.has_value());
    NT_COMPARE(pending->resumePositionMs, std::int64_t{42000});

    m_core->resolveDsdTakeover(true);
    NT_COMPARE(m_backend->loadedPausedUrls.size(), 1);
    const std::uint64_t requestsAfterStart = m_backend->transportRequests();
    NT_WAIT(350);
    NT_COMPARE(m_backend->lastSeekMs, std::int64_t{-1});
    NT_COMPARE(m_backend->transportRequests(), requestsAfterStart);
}

void PlayerCoreTest::declinedDsdSkipsContiguousBlockUntilPlaybackStarts()
{
    Track first = makeTrack(std::string("/music/one.dsf"));
    first.codec = "dsf";
    Track second = makeTrack(std::string("/music/two.dff"));
    second.codec = "dff";
    Track pcm = makeTrack(std::string("/music/three.flac"));
    pcm.codec = "flac";
    m_core->resetQueue({first, second, pcm});
    m_core->setPlaybackStartPlanner([](const Track &track) {
        PlayerCore::PlaybackStartPlan plan;
        if (isDsdTrack(track)) {
            plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
            plan.device = "hw:3";
        }
        return plan;
    });
    nt::SignalSpy requested(m_core.get()->dsdTakeoverRequested);
    nt::SignalSpy skipped(m_core.get()->trackStartSkipped);

    m_core->playAt(0);
    m_core->resolveDsdTakeover(false);

    NT_COMPARE(requested.count(), 1);
    NT_COMPARE(skipped.count(), 2);
    NT_COMPARE(m_core->queueIndex(), 2);
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl(pcm.path));
    NT_COMPARE(m_backend->outputModes.back(), PlaybackBackend::OutputMode::Normal);

    // The suppression ends only after an actual successful playback transition.
    m_backend->stateChanged(PlaybackBackend::State::Playing);
    m_core->playAt(1);
    NT_COMPARE(requested.count(), 2);
}

void PlayerCoreTest::declinedDsdUnderRepeatAllStopsInsteadOfLooping()
{
    // Every row is DSD and the takeover is declined, so the block-skip suppresses
    // them all. Repeat All would otherwise hand decideAutoNext() an endless supply
    // of rows; the skip cascade must terminate (and not recurse a frame per row).
    Track a = makeTrack(std::string("/music/a.dsf"));
    a.codec = "dsf";
    Track b = makeTrack(std::string("/music/b.dsf"));
    b.codec = "dsf";
    m_core->resetQueue({a, b});
    m_core->setRepeatMode(RepeatMode::All);
    m_core->setPlaybackStartPlanner([](const Track &track) {
        PlayerCore::PlaybackStartPlan plan;
        if (isDsdTrack(track)) {
            plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
            plan.device = "hw:3";
        }
        return plan;
    });

    m_core->playAt(0);
    m_core->resolveDsdTakeover(false);  // must return, not hang or overflow

    NT_VERIFY(m_backend->playedUrls.empty());
    NT_VERIFY(m_backend->stopCalls > 0);
}

void PlayerCoreTest::stopAfterStartsUnarmed()
{
    const PlayerCore::StopAfterStatus status = m_core->stopAfterStatus();
    NT_COMPARE(status.mode, PlayerCore::StopAfterMode::None);
    NT_COMPARE(status.remainingMs, 0);
    NT_COMPARE(status.remainingCompletions, 0);
}

void PlayerCoreTest::stopAfterDeadlineExpiresAfterShortDuration()
{
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);
    m_backend->positionMs = 321;
    nt::SignalSpy triggered(m_core.get()->stopAfterTriggered);

    m_core->armStopAfterDuration(std::chrono::milliseconds{1100});
    NT_WAIT(100);
    NT_COMPARE(triggered.count(), 0);

    NT_TRY_COMPARE_WITH_TIMEOUT(triggered.count(), 1, 3000);
    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    NT_COMPARE(m_backend->pauseCalls, 1);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    NT_VERIFY(m_backend->hasSource());
    NT_COMPARE(m_backend->position(), 321);
}

void PlayerCoreTest::stopAfterSongGivesTheNextItsOwnPlayInstance()
{
    std::vector<std::pair<std::string, muzaiten::PlayInstanceState>> states;
    const auto connection = m_core->playInstanceChanged.connect(
        [&states](const muzaiten::PlayInstanceId &id, muzaiten::PlayInstanceState state, const std::string &) {
            states.emplace_back(id, state);
        });
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_backend->firstAudioRendered(0);
    m_backend->stateChanged(PlaybackBackend::State::Playing);
    const auto finished = m_core->playInstanceId();
    m_core->armStopAfterCompletions(1);
    m_backend->finished();

    // The next song waits, paused, with a play instance of its own.
    NT_COMPARE(m_core->queueIndex(), 1);
    const auto waiting = m_core->playInstanceId();
    NT_VERIFY(waiting != finished);
    NT_COMPARE(m_core->playInstanceOccurrenceId(), m_core->currentOccurrenceId());
    m_backend->stateChanged(PlaybackBackend::State::Paused);
    states.clear();
    m_core->play();
    m_backend->stateChanged(PlaybackBackend::State::Playing);
    NT_COMPARE(states.size(), std::size_t{1});
    NT_COMPARE(states.front().first, waiting);
    NT_COMPARE(static_cast<int>(states.front().second), static_cast<int>(muzaiten::PlayInstanceState::Audible));
}

void PlayerCoreTest::stopAfterDeadlineArmsWhilePlaying()
{
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);

    m_core->armStopAfterMinutes(0);

    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::Deadline);
    NT_VERIFY(m_core->stopAfterStatus().remainingMs >= 59000);
    NT_VERIFY(m_backend->gaplessStopPending == false);
}

void PlayerCoreTest::stopAfterDeadlineArmsWhilePaused()
{
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);
    m_core->togglePlayPause();

    m_core->armStopAfterMinutes(1441);

    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::Deadline);
    NT_VERIFY(m_core->stopAfterStatus().remainingMs <= 1440 * 60 * 1000);
    NT_VERIFY(m_core->stopAfterStatus().remainingMs >= 1439 * 60 * 1000);
}

void PlayerCoreTest::stopAfterDeadlineDisarmsAtQueueExhaustion()
{
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);
    m_core->armStopAfterMinutes(1);
    const int stopsBefore = m_backend->stopCalls;

    m_backend->finished();

    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    NT_COMPARE(m_backend->stopCalls, stopsBefore + 1);
}

void PlayerCoreTest::stopAfterPauseDoesNotDisarm()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(2);

    m_core->togglePlayPause();

    const PlayerCore::StopAfterStatus status = m_core->stopAfterStatus();
    NT_COMPARE(status.mode, PlayerCore::StopAfterMode::NaturalCompletions);
    NT_COMPARE(status.remainingCompletions, 2);
}

void PlayerCoreTest::stopAfterReplacementAfterFinalConditionDoesNotTrigger()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(1);
    m_backend->commitOnStabilize = true;
    nt::SignalSpy triggered(m_core.get()->stopAfterTriggered);

    m_core->armStopAfterCompletions(3);

    NT_COMPARE(triggered.count(), 0);
    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::NaturalCompletions);
    NT_COMPARE(m_core->stopAfterStatus().remainingCompletions, 3);
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
}

void PlayerCoreTest::stopAfterReplacementAndCancellationRestorePreparation()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(1);
    NT_VERIFY(m_backend->gaplessStopPending);
    NT_COMPARE(m_backend->preparedUrls.back(), std::string());

    m_core->armStopAfterMinutes(1);
    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::Deadline);
    NT_VERIFY(!m_backend->gaplessStopPending);
    NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));

    m_core->cancelStopAfter();
    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    NT_VERIFY(!m_backend->gaplessStopPending);
    NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));
}

void PlayerCoreTest::stopAfterManualStopDisarms()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(2);
    const int stopsBefore = m_backend->stopCalls;

    m_core->stop();

    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    NT_COMPARE(m_backend->stopCalls, stopsBefore + 1);
    NT_VERIFY(!m_backend->hasSource());
    NT_VERIFY(!m_backend->gaplessStopPending);
}

void PlayerCoreTest::stopAfterManualNavigationDoesNotDecrement()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(3);

    m_core->next();
    NT_COMPARE(m_core->stopAfterStatus().remainingCompletions, 3);
    m_core->previous();
    NT_COMPARE(m_core->stopAfterStatus().remainingCompletions, 3);
    m_core->playAt(2, true, false, /*explicitJump=*/true);
    NT_COMPARE(m_core->stopAfterStatus().remainingCompletions, 3);

    m_core->removeRows({1});
    NT_COMPARE(m_core->stopAfterStatus().remainingCompletions, 3);
}

void PlayerCoreTest::stopAfterBackendFinishConsumesOnce()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(2);

    m_backend->finished();

    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::NaturalCompletions);
    NT_COMPARE(m_core->stopAfterStatus().remainingCompletions, 1);
    NT_COMPARE(m_core->queueIndex(), 1);
}

void PlayerCoreTest::stopAfterGaplessAdvanceConsumesOnce()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(2);

    m_backend->preparedTrackStarted();

    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::NaturalCompletions);
    NT_COMPARE(m_core->stopAfterStatus().remainingCompletions, 1);
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_VERIFY(m_backend->gaplessStopPending);
}

void PlayerCoreTest::nextStartsAQueueWithoutCurrentSong()
{
    const auto next = [this](const std::vector<std::string> &paths) {
        m_core->clearAll();
        m_core->appendTracks(makeTracks(paths));
        NT_COMPARE(m_core->queueIndex(), -1);
        m_backend->playedUrls.clear();
        m_core->next();
        NT_COMPARE(m_backend->playedUrls.size(), std::size_t{1});
        NT_COMPARE(fileUrl(m_core->currentTrack().path), m_backend->playedUrls.back());
    };
    next({"/a", "/b"});
    NT_COMPARE(m_core->queueIndex(), 0);

    m_core->setRepeatMode(RepeatMode::All);
    next({"/a", "/b"});
    NT_COMPARE(m_core->queueIndex(), 0);

    for (const RepeatMode repeat : {RepeatMode::Off, RepeatMode::All}) {
        m_core->setRepeatMode(repeat);
        for (const ShuffleMode mode : {ShuffleMode::Queue, ShuffleMode::Library, ShuffleMode::Radio}) {
            m_core->setShuffleMode(mode);
            next({"/a", "/b"});
            next({"/only"});
        }
    }

    // At the end of a queue Next still does nothing.
    m_core->setRepeatMode(RepeatMode::Off);
    m_backend->playedUrls.clear();
    m_core->next();
    NT_VERIFY(m_backend->playedUrls.empty());
}

void PlayerCoreTest::stopAfterFinalGaplessAdvancePausesActualRow()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(0);
    nt::SignalSpy currentChanged(m_core.get()->currentTrackChanged);
    nt::SignalSpy triggered(m_core.get()->stopAfterTriggered);

    m_core->armStopAfterCompletions(1);
    m_backend->preparedTrackStarted();

    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    NT_COMPARE(m_backend->pauseCalls, 1);
    NT_COMPARE(triggered.count(), 1);
    NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/c"));
    NT_COMPARE(std::get<0>(currentChanged.last()).path, std::string("/b"));
    NT_COMPARE(std::get<1>(currentChanged.last()), false);

    currentChanged.clear();
    m_core->play();

    NT_COMPARE(currentChanged.count(), 1);
    NT_COMPARE(std::get<0>(currentChanged.last()).path, std::string("/b"));
    NT_COMPARE(std::get<1>(currentChanged.last()), true);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
}

void PlayerCoreTest::stagedStartResumesStoppedSourceViaToggle()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_backend->loadPausedLeavesStopped = true;
    nt::SignalSpy currentChanged(m_core.get()->currentTrackChanged);

    m_core->armStopAfterCompletions(1);
    m_backend->finished();

    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
    NT_COMPARE(std::get<1>(currentChanged.last()), false);

    currentChanged.clear();
    m_core->togglePlayPause();

    NT_COMPARE(currentChanged.count(), 1);
    NT_COMPARE(std::get<0>(currentChanged.last()).path, std::string("/b"));
    NT_COMPARE(std::get<1>(currentChanged.last()), true);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
}

void PlayerCoreTest::pausedSilentStartDoesNotNotifyOnPlay()
{
    m_core->resetQueue(makeTracks({"/a"}));
    nt::SignalSpy currentChanged(m_core.get()->currentTrackChanged);

    m_core->playAt(0, /*notifyScrobbler=*/false, /*startPaused=*/true);
    NT_COMPARE(currentChanged.count(), 1);
    NT_VERIFY(!std::get<1>(currentChanged.last()));
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    currentChanged.clear();

    m_core->play();

    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(currentChanged.count(), 0);
}

void PlayerCoreTest::stagedStartSurvivesQueuePreservingMutations()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    nt::SignalSpy currentChanged(m_core.get()->currentTrackChanged);

    m_core->armStopAfterCompletions(1);
    m_backend->finished();
    currentChanged.clear();

    m_core->clearKeepingCurrent();
    m_core->play();

    NT_COMPARE(currentChanged.count(), 1);
    NT_COMPARE(std::get<0>(currentChanged.last()).path, std::string("/b"));
    NT_COMPARE(std::get<1>(currentChanged.last()), true);

    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(1);
    m_backend->finished();
    currentChanged.clear();

    m_core->resetQueue(makeTracks({"/a", "/b"}), 1, 2);
    m_core->play();

    NT_COMPARE(currentChanged.count(), 1);
    NT_COMPARE(std::get<0>(currentChanged.last()).path, std::string("/b"));
    NT_COMPARE(std::get<1>(currentChanged.last()), true);
}

void PlayerCoreTest::resetQueueChangedCurrentClearsStagedStart()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    nt::SignalSpy currentChanged(m_core.get()->currentTrackChanged);

    m_core->armStopAfterCompletions(1);
    m_backend->finished();
    currentChanged.clear();

    m_core->resetQueue(makeTracks({"/a", "/c"}), 1, 2);
    m_core->play();

    NT_COMPARE(currentChanged.count(), 0);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
}

void PlayerCoreTest::queueResetEmitsOnceOnlyForReset()
{
    nt::SignalSpy resetSpy(m_core.get()->queueReset);
    nt::SignalSpy changedSpy(m_core.get()->queueChanged);

    m_core->resetQueue(makeTracks({std::string("/a")}));
    NT_COMPARE(resetSpy.count(), 1);
    NT_COMPARE(changedSpy.count(), 0);

    m_core->appendTracks(makeTracks({std::string("/b")}));
    NT_COMPARE(resetSpy.count(), 1);
    NT_COMPARE(changedSpy.count(), 1);

    m_core->clearAll();
    NT_COMPARE(resetSpy.count(), 1);
    NT_COMPARE(changedSpy.count(), 2);

    m_core->resetQueue(makeTracks({std::string("/c")}));
    NT_COMPARE(resetSpy.count(), 2);
}

void PlayerCoreTest::stopAfterOrdinaryPauseResumeDoesNotDuplicateNotification()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    nt::SignalSpy currentChanged(m_core.get()->currentTrackChanged);

    m_core->togglePlayPause();
    m_core->togglePlayPause();

    NT_COMPARE(currentChanged.count(), 0);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
}

void PlayerCoreTest::stopAfterManualNavigationClearsStagedNotification()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(0);
    nt::SignalSpy currentChanged(m_core.get()->currentTrackChanged);

    m_core->armStopAfterCompletions(1);
    m_backend->finished();

    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_COMPARE(std::get<1>(currentChanged.last()), false);

    currentChanged.clear();
    m_core->playAt(2, true, false, /*explicitJump=*/true);
    NT_COMPARE(currentChanged.count(), 1);
    NT_COMPARE(std::get<0>(currentChanged.last()).path, std::string("/c"));
    NT_COMPARE(std::get<1>(currentChanged.last()), true);

    m_core->play();
    NT_COMPARE(currentChanged.count(), 1);
}

void PlayerCoreTest::prepareNextKeepsNestedPreparationTarget()
{
    bool reentered = false;
    m_core->setRadioActive(true);
    m_core->setRadioProvider([&reentered, this](int, const std::unordered_set<std::string> &) {
        if (!reentered) {
            reentered = true;
            m_core->resetQueue(makeTracks({"/a", "/b"}), 0, 1);
            m_core->prepareNext();
            return std::vector<Track>{makeTrack(std::string("/stale"))};
        }
        return std::vector<Track>{};
    });
    m_core->resetQueue(makeTracks({"/a"}), 0, 1);
    m_core->playAt(0);

    NT_VERIFY(reentered);
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->currentTrack().path, std::string("/a"));
    NT_COMPARE(m_backend->currentSource(), fileUrl("/a"));
    NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));

    m_backend->preparedTrackStarted();

    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_COMPARE(m_backend->currentSource(), fileUrl("/b"));
}

void PlayerCoreTest::stopAfterLateSuppressionCommitsPreparedShuffleRow()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->playAt(2);
    m_backend->commitOnSuppression = true;
    nt::SignalSpy triggered(m_core.get()->stopAfterTriggered);

    m_core->armStopAfterCompletions(1);

    NT_COMPARE(triggered.count(), 1);
    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    NT_VERIFY(!m_backend->preparedUrlAtSuppression.empty());
    NT_COMPARE(m_core->currentTrack().path, muzaiten::native::localPathFromFileUrl(m_backend->preparedUrlAtSuppression).value_or(""));
    const std::string restoredPath = muzaiten::native::localPathFromFileUrl(m_backend->preparedUrlAtSuppression).value_or("") == std::string("/a")
        ? std::string("/b") : std::string("/a");
    NT_COMPARE(m_backend->preparedUrls.back(), fileUrl(restoredPath));
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
}

void PlayerCoreTest::stopAfterRepeatOneCountsCompletions()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setRepeatMode(RepeatMode::One);
    m_core->playAt(0);
    m_core->armStopAfterCompletions(2);
    const int playsBefore = m_backend->playedUrls.size();

    m_backend->finished();
    NT_COMPARE(m_core->stopAfterStatus().remainingCompletions, 1);
    NT_COMPARE(m_backend->playedUrls.size(), playsBefore + 1);

    m_backend->finished();
    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    NT_COMPARE(m_backend->playedUrls.size(), playsBefore + 1);
}

void PlayerCoreTest::stopAfterFinalRepeatOneStagesCurrentRow()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setRepeatMode(RepeatMode::One);
    m_core->playAt(0);
    nt::SignalSpy triggered(m_core.get()->stopAfterTriggered);
    const int stopsBefore = m_backend->stopCalls;

    m_core->armStopAfterCompletions(1);
    m_backend->finished();

    NT_COMPARE(triggered.count(), 1);
    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->currentTrack().path, std::string("/a"));
    NT_COMPARE(m_backend->loadedPausedUrls.back(), fileUrl("/a"));
    NT_COMPARE(m_backend->loadedPausedPositions.back(), 0);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    NT_COMPARE(m_backend->stopCalls, stopsBefore);
}

void PlayerCoreTest::stopAfterFinalCompletionStagesExistingRow()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->setRadioActive(true);
    m_core->playAt(0);
    std::vector<std::string> queueBefore;
    for (const Track &track : m_core->queue()) {
        queueBefore.push_back((track.path));
    }
    nt::SignalSpy currentChanged(m_core.get()->currentTrackChanged);
    const int outputModesBefore = m_backend->outputModes.size();

    m_core->armStopAfterCompletions(1);
    m_backend->finished();

    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    std::vector<std::string> queueAfter;
    for (const Track &track : m_core->queue()) {
        queueAfter.push_back((track.path));
    }
    NT_COMPARE(queueAfter, queueBefore);
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_COMPARE(m_backend->loadedPausedUrls.back(), fileUrl("/b"));
    NT_COMPARE(m_backend->loadedPausedPositions.back(), 0);
    NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/c"));
    NT_COMPARE(m_backend->outputModes.size(), outputModesBefore + 1);
    NT_COMPARE(m_backend->outputModes.back(), PlaybackBackend::OutputMode::Normal);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    NT_COMPARE(std::get<0>(currentChanged.last()).path, std::string("/b"));
    NT_VERIFY(!std::get<1>(currentChanged.last()));

    currentChanged.clear();
    m_core->play();

    NT_COMPARE(currentChanged.count(), 1);
    NT_COMPARE(std::get<0>(currentChanged.last()).path, std::string("/b"));
    NT_VERIFY(std::get<1>(currentChanged.last()));
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
    NT_VERIFY(m_core->radioActive());
}

void PlayerCoreTest::resetQueuePreservesDistinctOccurrences()
{
    auto rows = makeTracks({"/repeated", "/repeated", "/repeated", "/last"});
    rows[0].queueOccurrenceId = rows[1].queueOccurrenceId = "first";
    rows[1].queueOccurrenceBody = {'d','u','p','l','i','c','a','t','e'};
    rows[3].queueOccurrenceId = "last";
    m_core->resetQueue(rows, 1, 3);
    const auto &restored = m_core->queue();
    NT_COMPARE(restored.size(), rows.size());
    NT_COMPARE(restored[0].queueOccurrenceId, rows[0].queueOccurrenceId);
    NT_COMPARE(restored[3].queueOccurrenceId, rows[3].queueOccurrenceId);
    NT_COMPARE(restored[1].queueOccurrenceBody, rows[1].queueOccurrenceBody);
    std::unordered_set<std::string> ids;
    for (std::size_t i = 0; i < restored.size(); ++i) {
        NT_COMPARE(restored[i].path, rows[i].path);
        NT_VERIFY(!restored[i].queueOccurrenceId.empty());
        ids.insert((restored[i].queueOccurrenceId));
    }
    NT_COMPARE(ids.size(), rows.size());
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->playNextInsertIndex(), 3);
}

void PlayerCoreTest::pendingPlayFollowsOccurrence()
{
    // A pending Play must start the same occurrence after its row shifts.
    // Rejects fencing the callback with the queue revision or original row.
    DeferredMediaResolver resolver;
    m_core->setMediaResolver(&resolver);
    const auto detach = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });
    const auto uri = MediaRef{"example.provider", "repeat"}.toUri();
    m_core->resetQueue(makeTracks({"/before", uri, uri, "/after"}));
    const auto id = m_core->queue().at(1).queueOccurrenceId;
    NT_VERIFY(id.starts_with("occurrence_"));
    NT_VERIFY(id != m_core->queue().at(2).queueOccurrenceId);
    m_core->appendTracks({m_core->queue().at(1)});
    NT_VERIFY(id != m_core->queue().back().queueOccurrenceId);
    m_core->playAt(1);
    NT_COMPARE(resolver.requests.at(0).purpose, ResolvePurpose::Play);
    NT_COMPARE(resolver.requests.at(0).track.queueOccurrenceId, id);
    m_core->appendTracks(makeTracks({"/another"}));
    m_core->removeRows({0});
    m_core->moveRows({3}, 0);
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_VERIFY(!resolver.cancelled.contains(1));
    resolver.complete(0);
    NT_COMPARE(m_backend->playedUrls.size(), 1);
    NT_COMPARE(m_core->currentTrack().queueOccurrenceId, id);
    NT_COMPARE(m_core->currentOccurrenceId(), id);
    NT_VERIFY(m_core->playbackSessionGeneration() > 0);
}

void PlayerCoreTest::supersededPlayRejectsLateResolve()
{
    // Both removing the target and selecting another row revoke a pending Play.
    // A resolver that delivers after cancellation must leave the backend alone.
    DeferredMediaResolver resolver;
    m_core->setMediaResolver(&resolver);
    const auto detach = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });
    const auto uri = MediaRef{"example.provider", "late"}.toUri();
    m_core->resetQueue(makeTracks({uri, "/local", uri}));
    m_core->playAt(0);
    m_core->removeRows({0});
    NT_VERIFY(resolver.cancelled.contains(1));
    // The song behind the removed one plays, and the late reply changes nothing.
    NT_COMPARE(m_backend->playedUrls, std::vector<std::string>{fileUrl("/local")});
    resolver.complete(0);
    NT_COMPARE(m_backend->playedUrls, std::vector<std::string>{fileUrl("/local")});
    m_backend->playedUrls.clear();

    m_core->playAt(1);
    const int pending = resolver.requests.size() - 1;
    m_core->playAt(0);
    NT_VERIFY(resolver.cancelled.contains(pending + 1));
    resolver.complete(pending);
    NT_COMPARE(m_backend->playedUrls, std::vector<std::string>{fileUrl(std::string("/local"))});
}

void PlayerCoreTest::expiredPreparedLeaseResolvesAgain()
{
    // A service handle enters the safety window before the outgoing track
    // ends. The backend must receive only the explicitly resolved successor.
    DeferredMediaResolver resolver;
    std::int64_t now = nowEpochMs();
    m_core->setMediaResolver(&resolver);
    m_core->setClock([&] { return now; });
    const auto detach = nt::makeScopeGuard([this] {
        m_core->setClock({});
        m_core->setMediaResolver(nullptr);
    });
    const auto uri = MediaRef{"example.provider", "next"}.toUri();
    m_core->resetQueue(makeTracks({"/local", uri}));
    m_core->playAt(0);
    NT_COMPARE(resolver.requests.at(0).purpose, ResolvePurpose::PrepareNext);
    resolver.complete(0, now + 30250);
    NT_VERIFY(m_backend->preparedUrls.back().empty());
    now += 260;
    m_backend->finished();
    NT_COMPARE(resolver.requests.size(), 2);
    NT_COMPARE(resolver.requests.at(1).purpose, ResolvePurpose::Revalidate);
    NT_COMPARE(m_core->currentTrack().path, std::string("/local"));
    NT_COMPARE(m_backend->playedUrls.size(), 1);
    resolver.complete(1);
    NT_COMPARE(m_core->currentTrack().path, uri);
    NT_COMPARE(m_backend->playedUrls.size(), 2);
}

void PlayerCoreTest::preparedQueueEditAndDeeperPushback()
{
    struct Resolver final : MediaResolver {
        std::vector<ResolvePurpose> purposes;
        std::vector<int> depths;
        std::vector<std::string> issued, released;
        int maxDepth = 3;
        int nextId = 0;
        int reads = 0;
        Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
        {
            purposes.push_back(purpose);
            const int id = ++nextId;
            PlayableSource source;
            source.url = "http://127.0.0.1:9/" + std::to_string(id);
            source.local = false;
            source.extensionId = "example.provider";
            source.mediaPath = track.path;
            source.queueOccurrenceId = track.queueOccurrenceId;
            source.expiresAtMs = nowEpochMs() + 60000;
            source.representation.mode = StreamRepresentation::Mode::Ranged;
            source.representation.contentLength = 100000;
            source.representation.etag = "\"v1\"";
            source.lease = {source.extensionId, "lease-" + std::to_string(id),
                            track.queueOccurrenceId, "acct", 1, 1, source.expiresAtMs};
            source.connectionId = "acct";
            issued.push_back((source.lease.leaseId));
            done({static_cast<Async::RequestId>(id), 0, Async::Status::Ok, source, {}});
            return static_cast<Async::RequestId>(id);
        }
        Async::RequestId prefetch(const Track &, int depth, const QualityPolicy &, Done done) override
        {
            depths.push_back(depth);
            done({0, 0, Async::Status::Failed, {}, {"capacity_exhausted", "Capacity full"}});
            return 0;
        }
        PrefetchLimits prefetchLimits(const Track &) const override { return {maxDepth, 0}; }
        std::optional<std::uint64_t> beginRead(const PlayableSource &, bool) override { return ++reads; }
        void endRead(const std::string &, std::uint64_t) override {}
        void releaseLease(const MediaLease &lease) override { released.push_back((lease.leaseId)); }
        void cancel(Async::RequestId) override {}
    } resolver;
    const auto detach = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });
    m_backend->simulateOpenings = true;
    m_core->setMediaResolver(&resolver);
    const auto ext = [](const std::string &item) {
        return makeTrack(MediaRef{"example.provider", item}.toUri());
    };
    m_core->resetQueue({makeTrack(std::string("/local")), ext(std::string("one")),
                        ext(std::string("two")), ext(std::string("three"))});
    m_core->playAt(0);
    NT_COMPARE(resolver.purposes, std::vector<ResolvePurpose>{ResolvePurpose::PrepareNext});
    const std::string oldLease = resolver.issued.front();
    const std::string openingKey = m_backend->preparedOpeningKey;
    NT_VERIFY(!openingKey.empty());
    m_backend->serviceOpeningReady(openingKey);
    NT_TRY_COMPARE_WITH_TIMEOUT(resolver.depths.size(), 1, 1000);
    NT_COMPARE(resolver.depths.front(), 2);
    m_backend->serviceOpeningReady(openingKey);
    NT_WAIT(10);
    NT_COMPARE(resolver.depths.size(), 1);

    resolver.maxDepth = 1;
    m_core->insertTracksAt(1, {ext(std::string("replacement"))});
    NT_VERIFY(std::ranges::contains(resolver.released, oldLease));
    NT_VERIFY(m_backend->preparedOpeningKey != openingKey);
    m_backend->serviceOpeningReady(m_backend->preparedOpeningKey);
    NT_WAIT(10);
    NT_COMPARE(resolver.depths.size(), 1);

    ElapsedTimer elapsed;
    elapsed.start();
    m_core->next();
    NT_VERIFY(elapsed.elapsed() < 100);
    m_core->stop();
    for (const std::string &lease : resolver.issued) NT_VERIFY(std::ranges::contains(resolver.released, lease));
}

void PlayerCoreTest::openingPurgeFollowsAccountLeaseAndQualityChanges()
{
    struct Resolver final : MediaResolver {
        LeaseInvalidated invalidated;
        Async::RequestId resolve(const Track &, ResolvePurpose, Done) override { return 0; }
        void cancel(Async::RequestId) override {}
        void setLeaseInvalidatedCallback(LeaseInvalidated callback) override
        {
            invalidated = std::move(callback);
        }
    } resolver;
    m_core->setMediaResolver(&resolver);
    const auto detach = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });
    for (const std::string &reason : {std::string("connection_replaced"), std::string("signed_out"),
                                   std::string("extension_disabled"), std::string("connection_removed"),
                                   std::string("lease_invalidated")}) {
        resolver.invalidated("example.provider", "acct",
                             reason == std::string_view("lease_invalidated") ? std::string("lease-1") : std::string{},
                             reason);
        const auto &call = m_backend->purgedOpenings.back();
        NT_COMPARE(call.extension, std::string("example.provider"));
        NT_COMPARE(call.connection, std::string("acct"));
        NT_COMPARE(call.lease, reason == std::string_view("lease_invalidated")
            ? std::string("lease-1") : std::string{});
    }
    NT_COMPARE(m_backend->purgedOpenings.size(), 5);
    QualityPolicy strict;
    strict.mode = QualityPolicy::Mode::Strict;
    m_core->setQualityPolicy(strict);
    NT_COMPARE(m_backend->purgedOpenings.size(), 6);
    NT_VERIFY(m_backend->purgedOpenings.back().extension.empty());
}

void PlayerCoreTest::stopAfterFinalCompletionStagesExtensionRow()
{
    FakeMediaResolver resolver;
    m_core->setMediaResolver(&resolver);
    const std::string extension = MediaRef{"example.provider", "next"}.toUri();
    m_core->resetQueue({makeTrack("/a"), makeTrack(extension)});
    m_core->playAt(0);
    nt::SignalSpy currentChanged(m_core.get()->currentTrackChanged);

    m_core->armStopAfterCompletions(1);
    m_backend->finished();

    NT_COMPARE(m_core->currentTrack().path, extension);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    NT_COMPARE(m_backend->loadedPausedUrls.back(), std::string(std::string("https://example.invalid/stream")));
    NT_VERIFY(!currentChanged.empty());
    NT_VERIFY(!std::get<1>(currentChanged.last()));

    currentChanged.clear();
    m_core->play();

    NT_COMPARE(currentChanged.count(), 1);
    NT_COMPARE(std::get<0>(currentChanged.last()).path, extension);
    NT_VERIFY(std::get<1>(currentChanged.last()));
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
    m_core->setMediaResolver(nullptr);
}

void PlayerCoreTest::stopAfterFinalCompletionRejectsUnresolvableCandidate()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setPathResolver([](const Track &track) -> std::string {
        return track.path == "/b" ? std::string() : track.path;
    });
    m_core->playAt(0);
    const int stopsBefore = m_backend->stopCalls;

    m_core->armStopAfterCompletions(1);
    m_backend->finished();

    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->currentTrack().path, std::string("/a"));
    NT_COMPARE(m_core->queue().size(), std::size_t(2));
    NT_COMPARE(m_backend->stopCalls, stopsBefore + 1);
    NT_VERIFY(m_backend->loadedPausedUrls.empty());
}

void PlayerCoreTest::stopAfterFinalCompletionRejectsDsdPredecessor()
{
    Track predecessor = makeTrack(std::string("/a.dsf"));
    predecessor.codec = "dsf";
    m_core->resetQueue({predecessor, makeTrack(std::string("/b"))});
    m_core->playAt(0);
    const int stopsBefore = m_backend->stopCalls;

    m_core->armStopAfterCompletions(1);
    m_backend->finished();

    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->currentTrack().path, std::string("/a.dsf"));
    NT_COMPARE(m_backend->stopCalls, stopsBefore + 1);
    NT_VERIFY(m_backend->loadedPausedUrls.empty());
}

void PlayerCoreTest::stopAfterFinalCompletionRejectsDsdCandidate()
{
    Track candidate = makeTrack(std::string("/b.dsf"));
    candidate.codec = "dsf";
    m_core->resetQueue({makeTrack(std::string("/a")), candidate});
    m_core->playAt(0);
    const int stopsBefore = m_backend->stopCalls;

    m_core->armStopAfterCompletions(1);
    m_backend->finished();

    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->currentTrack().path, std::string("/a"));
    NT_COMPARE(m_backend->stopCalls, stopsBefore + 1);
    NT_VERIFY(m_backend->loadedPausedUrls.empty());
}

void PlayerCoreTest::stopAfterFinalCompletionRejectsSkipPlan()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setPlaybackStartPlanner([](const Track &track) {
        PlayerCore::PlaybackStartPlan plan;
        if (track.path == std::string("/b")) {
            plan.action = PlayerCore::PlaybackStartPlan::Action::Skip;
        }
        return plan;
    });
    m_core->playAt(0);
    const int stopsBefore = m_backend->stopCalls;

    m_core->armStopAfterCompletions(1);
    m_backend->finished();

    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->currentTrack().path, std::string("/a"));
    NT_COMPARE(m_backend->stopCalls, stopsBefore + 1);
    NT_VERIFY(m_backend->loadedPausedUrls.empty());
}

void PlayerCoreTest::stopAfterFinalCompletionRejectsDsdTakeoverPlan()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setPlaybackStartPlanner([](const Track &track) {
        PlayerCore::PlaybackStartPlan plan;
        if (track.path == std::string("/b")) {
            plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
            plan.device = "hw:3";
        }
        return plan;
    });
    m_core->playAt(0);
    nt::SignalSpy requested(m_core.get()->dsdTakeoverRequested);
    const int stopsBefore = m_backend->stopCalls;

    m_core->armStopAfterCompletions(1);
    m_backend->finished();

    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->currentTrack().path, std::string("/a"));
    NT_COMPARE(m_backend->stopCalls, stopsBefore + 1);
    NT_VERIFY(m_backend->loadedPausedUrls.empty());
    NT_COMPARE(requested.count(), 0);
}

void PlayerCoreTest::stopAfterJitRadioLeavesQueueStopped()
{
    m_core->resetQueue(makeTracks({"/a"}));
    int commits = 0;
    m_core->setRadioProvider(
        [](int, const std::unordered_set<std::string> &) { return std::vector<Track>{makeTrack(std::string("/radio"))}; },
        [&commits](const Track &) {
            ++commits;
            return true;
        });
    m_core->setRadioActive(true);
    m_core->playAt(0);
    m_core->armStopAfterCompletions(1);
    const int stopsBefore = m_backend->stopCalls;
    const int queueSizeBefore = m_core->queue().size();

    m_backend->finished();

    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    NT_COMPARE(m_core->queue().size(), queueSizeBefore);
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_VERIFY(m_core->radioActive());
    NT_COMPARE(m_backend->stopCalls, stopsBefore + 1);
    NT_VERIFY(!m_backend->hasSource());
    NT_COMPARE(commits, 0);
}

void PlayerCoreTest::stopAfterExhaustionDisarms()
{
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(1);
    const int stopsBefore = m_backend->stopCalls;

    m_backend->finished();

    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_backend->stopCalls, stopsBefore + 1);
}

void PlayerCoreTest::radioMidQueueAdvancesLinearly()
{
    // Radio active but not at the queue end: queued rows keep priority, so a
    // gapless advance plays the plain next row — no provider pull, no injection.
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    int radioCalls = 0;
    m_core->setRadioProvider([&radioCalls](int, const std::unordered_set<std::string> &) {
        ++radioCalls;
        return std::vector<Track>{makeTrack(std::string("/radio"))};
    });
    m_core->setRadioActive(true);
    m_core->playAt(0);

    nt::SignalSpy injected(m_core.get()->aboutToInjectLibraryTrack);
    m_backend->preparedTrackStarted();

    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_COMPARE(m_core->queue().size(), std::size_t(3));
    NT_COMPARE(injected.count(), 0);
    NT_COMPARE(radioCalls, 0);
}

void PlayerCoreTest::radioManualAppendMidQueueAdvancesBeforeProvider()
{
    // A user-appended row during active radio is ordinary queue material at
    // enqueue time. Auto-advance consumes it before asking the provider for the
    // next radio pick; provider pulls resume only once the queue end is reached.
    m_core->resetQueue(makeTracks({"/seed"}));
    int radioCalls = 0;
    m_core->setRadioProvider([&radioCalls](int, const std::unordered_set<std::string> &) {
        ++radioCalls;
        return std::vector<Track>{makeTrack(std::string("/radio"))};
    });
    m_core->setRadioActive(true);
    m_core->playAt(0);
    m_core->appendTracks(makeTracks({"/manual"}));
    radioCalls = 0;

    nt::SignalSpy injected(m_core.get()->aboutToInjectLibraryTrack);
    m_backend->finished();

    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->currentTrack().path, std::string("/manual"));
    NT_COMPARE(m_core->queue().size(), std::size_t(2));
    NT_COMPARE(injected.count(), 0);

    const int callsBeforeQueueEnd = radioCalls;
    m_backend->finished();

    NT_COMPARE(m_core->queue().size(), std::size_t(3));
    NT_COMPARE(m_core->currentTrack().path, std::string("/radio"));
    NT_COMPARE(injected.count(), 1);
    NT_VERIFY(radioCalls > callsBeforeQueueEnd);
}

void PlayerCoreTest::radioAtEndInjectsProviderPickOnAutoAdvance()
{
    // At the queue end, a natural finish pulls a radio pick and injects it via
    // aboutToInjectLibraryTrack (queue-only semantics), exactly like shuffle.
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack(std::string("/radio"))};
    });
    m_core->setRadioActive(true);
    m_core->playAt(0);

    nt::SignalSpy injected(m_core.get()->aboutToInjectLibraryTrack);
    nt::SignalSpy userAdd(m_core.get()->aboutToAddTracks);
    m_backend->finished();

    NT_COMPARE(m_core->queue().size(), std::size_t(2));
    NT_COMPARE(m_core->currentTrack().path, std::string("/radio"));
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl("/radio"));
    NT_COMPARE(injected.count(), 1);
    NT_COMPARE(std::get<0>(injected.first()).path, std::string("/radio"));
    NT_COMPARE(userAdd.count(), 0);  // radio picks are never user edits
}

void PlayerCoreTest::radioAtEndInjectsProviderPickOnManualNext()
{
    // Manual Next at the queue end must also route through the radio provider,
    // even with shuffle off (the branch next() would otherwise clamp on).
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack(std::string("/radio"))};
    });
    m_core->setRadioActive(true);
    m_core->playAt(0);

    nt::SignalSpy injected(m_core.get()->aboutToInjectLibraryTrack);
    m_core->next();

    NT_COMPARE(m_core->queue().size(), std::size_t(2));
    NT_COMPARE(m_core->currentTrack().path, std::string("/radio"));
    NT_COMPARE(injected.count(), 1);
}

void PlayerCoreTest::radioJitPlaysPreparedPickWithOneProviderCallPerStep()
{
    // Caller-visible claim: each just-in-time radio step asks the provider
    // once, and the pick prepared ahead of the boundary is the one played, at
    // a natural end and on an explicit Next alike. Rejects asking again at
    // the boundary, which discards the prepared pick and plays a second one.
    m_core->resetQueue(makeTracks({"/a"}));
    std::vector<std::string> proposed;
    m_core->setRadioProvider([&proposed](int, const std::unordered_set<std::string> &) {
        proposed.push_back(std::string("/radio-") + std::to_string(proposed.size() + 1));
        return std::vector<Track>{makeTrack(proposed.back())};
    });
    m_core->setRadioActive(true);
    m_core->playAt(0);
    NT_COMPARE(proposed.size(), 1);

    m_backend->finished();
    m_core->next();
    m_backend->finished();
    m_core->next();

    std::vector<std::string> played;
    for (int row = 1; row < m_core->queue().size(); ++row) {
        played.push_back((m_core->queue().at(row).path));
    }
    NT_COMPARE(played, std::vector<std::string>(proposed.begin(), proposed.begin() + 4));
    // Four played picks, plus the one prepared after the last of them.
    NT_COMPARE(proposed.size(), 5);
}

void PlayerCoreTest::radioJitCommitsOnlyPlayedPicks()
{
    // Caller-visible claim: the owner is asked to commit exactly the radio
    // picks that enter the queue. A pick prepared for a boundary the queue
    // no longer has is dropped uncommitted. Rejects committing a pick that
    // never plays.
    m_core->resetQueue(makeTracks({"/a"}));
    std::vector<std::string> proposed;
    std::vector<std::string> committed;
    m_core->setRadioProvider(
        [&proposed](int, const std::unordered_set<std::string> &) {
            proposed.push_back(std::string("/radio-") + std::to_string(proposed.size() + 1));
            return std::vector<Track>{makeTrack(proposed.back())};
        },
        [&committed](const Track &pick) {
            committed.push_back((pick.path));
            return true;
        });
    m_core->setRadioActive(true);
    m_core->playAt(0);
    m_core->appendTracks(makeTracks({"/manual"}));

    m_backend->finished();
    NT_COMPARE(m_core->currentTrack().path, std::string("/manual"));
    m_backend->finished();

    NT_COMPARE(m_core->currentTrack().path, std::string("/radio-2"));
    NT_COMPARE(proposed, (std::vector<std::string>{"/radio-1", "/radio-2", "/radio-3"}));
    NT_COMPARE(committed, std::vector<std::string>{"/radio-2"});
}

void PlayerCoreTest::previousPassesMissingFiles()
{
    std::unordered_set<std::string> missing;
    m_core->setPathResolver([&missing](const Track &track) {
        return missing.contains(track.path) ? std::string() : track.path;
    });
    m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d"}));
    m_core->playAt(3);
    missing = {"/b", "/c"};
    m_core->previous();
    NT_COMPARE(m_core->currentTrack().path, std::string("/a"));
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl("/a"));

    // With shuffle on, Previous walks back through the songs that were heard.
    missing.clear();
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d"}));
    m_core->playAt(0);
    std::vector<std::string> heard{m_core->currentTrack().path};
    for (int i = 0; i < 3; ++i) {
        m_core->next();
        heard.push_back(m_core->currentTrack().path);
    }
    missing = {heard.at(1), heard.at(2)};
    m_core->previous();
    NT_COMPARE(m_core->currentTrack().path, heard.at(0));

    // Next returns to the song that Previous left.
    m_core->next();
    NT_COMPARE(m_core->currentTrack().path, heard.at(3));

    // With nothing playable before it, the current song starts again.
    m_core->setShuffleMode(ShuffleMode::Off);
    m_core->resetQueue(makeTracks({"/x", "/y"}));
    m_core->playAt(1);
    missing = {"/x"};
    m_core->previous();
    NT_COMPARE(m_core->currentTrack().path, std::string("/y"));
}

void PlayerCoreTest::laterRequestEndsTheSearchForAnEarlierSong()
{
    // Previous looks past more missing songs than it does in one go.
    std::vector<std::string> paths{"/first"};
    for (int i = 0; i < 40; ++i) paths.push_back("/gone" + std::to_string(i));
    paths.push_back("/last");
    bool missing = false;
    m_core->setPathResolver([&missing](const Track &track) {
        return missing && track.path.starts_with("/gone") ? std::string() : track.path;
    });
    const int last = static_cast<int>(paths.size()) - 1;
    const std::vector<std::pair<std::string, std::function<void()>>> requests{
        {"pause", [&] { m_core->pause(); }}, {"seek", [&] { m_core->seekTo(1000); }}, {"stop", [&] { m_core->stop(); }}};
    for (const auto &[name, request] : requests) {
        missing = false;
        m_core->resetQueue(makeTracks(paths));
        m_core->playAt(last);
        missing = true;
        const auto played = m_backend->playedUrls.size();
        m_core->previous();
        request();
        NT_WAIT(50);
        NT_VERIFY2(m_backend->playedUrls.size() == played, name);
    }

    missing = false;
    m_core->resetQueue(makeTracks(paths));
    m_core->playAt(last);
    missing = true;
    m_core->previous();
    NT_TRY_COMPARE(m_core->currentTrack().path, std::string("/first"));
}

void PlayerCoreTest::radioJitDeclinedPickIsReplacedByFreshPick()
{
    // Caller-visible claim: when the owner declines the prepared pick (its
    // session changed since), the boundary plays a fresh pick instead.
    // Rejects playing a declined pick, and rejects stopping when a fresh pick
    // is available.
    m_core->resetQueue(makeTracks({"/a"}));
    std::vector<std::string> proposed;
    std::vector<std::string> committed;
    m_core->setRadioProvider(
        [&proposed](int, const std::unordered_set<std::string> &) {
            proposed.push_back(std::string("/radio-") + std::to_string(proposed.size() + 1));
            return std::vector<Track>{makeTrack(proposed.back())};
        },
        [&committed](const Track &pick) {
            committed.push_back((pick.path));
            return pick.path != "/radio-1";
        });
    m_core->setRadioActive(true);
    m_core->playAt(0);

    m_core->next();

    NT_COMPARE(m_core->queue().size(), std::size_t(2));
    NT_COMPARE(m_core->currentTrack().path, std::string("/radio-2"));
    NT_COMPARE(committed, (std::vector<std::string>{"/radio-1", "/radio-2"}));
}

void PlayerCoreTest::radioProviderReplacementDropsPreparedPick()
{
    // Caller-visible claim: a pick belongs to the provider that proposed it.
    // After the provider is replaced, the boundary asks the new one. Rejects
    // playing a pick from a session that has been replaced.
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack(std::string("/old-session"))};
    });
    m_core->setRadioActive(true);
    m_core->playAt(0);
    m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack(std::string("/new-session"))};
    });

    m_backend->finished();

    NT_COMPARE(m_core->currentTrack().path, std::string("/new-session"));
}

void PlayerCoreTest::radioEmptyProviderFallsBackToEndOfQueue()
{
    // A provider that yields nothing falls through to the normal end-of-queue
    // behaviour: the pipeline stops, queue position survives.
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) { return std::vector<Track>{}; });
    m_core->setRadioActive(true);
    m_core->playAt(0);

    const int stopsBefore = m_backend->stopCalls;
    m_backend->finished();

    NT_COMPARE(m_backend->stopCalls, stopsBefore + 1);
    NT_COMPARE(m_core->queue().size(), std::size_t(1));
    NT_COMPARE(m_core->queueIndex(), 0);
}

void PlayerCoreTest::radioInactiveLeavesShuffleUntouched()
{
    // With radio inactive, a radio provider installed but idle must not interfere
    // with the existing library-shuffle injection path.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    int radioCalls = 0;
    m_core->setRadioProvider([&radioCalls](int, const std::unordered_set<std::string> &) {
        ++radioCalls;
        return std::vector<Track>{makeTrack(std::string("/radio"))};
    });
    m_core->setRandomTrackProvider([](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack(std::string("/lib"))};
    });
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);
    m_core->playAt(0);

    m_core->next();
    NT_COMPARE(m_core->currentTrack().path, std::string("/lib"));
    NT_COMPARE(radioCalls, 0);
}

void PlayerCoreTest::endTrackNaturally()
{
    if (!m_backend->preparedUrls.empty() && !m_backend->preparedUrls.back().empty()) {
        m_backend->preparedTrackStarted();
    } else {
        m_backend->finished();
    }
}

void PlayerCoreTest::installCountingLibraryProvider(std::vector<std::string> &proposed)
{
    m_core->setRandomTrackProvider([&proposed](int, const std::unordered_set<std::string> &) {
        proposed.push_back(std::string("/lib-") + std::to_string(proposed.size() + 1));
        return std::vector<Track>{makeTrack(proposed.back())};
    });
}

void PlayerCoreTest::libraryShuffleDrawsOncePerStep()
{
    // Caller-visible claim: each library-shuffle step asks the library for one
    // track, the one prepared ahead of the boundary, and plays it, on an
    // explicit Next and at a natural end alike. Rejects drawing again at the
    // boundary, which discards the prepared track and queries twice per step.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    std::vector<std::string> proposed;
    installCountingLibraryProvider(proposed);
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);
    m_core->playAt(0);
    NT_COMPARE(proposed.size(), 1);

    for (int step = 0; step < 6; ++step) {
        const std::string prepared = proposed.back();
        if (step % 2 == 0) {
            m_core->next();
        } else {
            endTrackNaturally();
        }
        NT_COMPARE(m_core->currentTrack().path, prepared);
        // The played track, plus the one prepared after it.
        NT_COMPARE(proposed.size(), step + 2);
    }
}

void PlayerCoreTest::radioShuffleDrawsOncePerStep()
{
    // Caller-visible claim: ambient Radio shuffle asks the radio provider once
    // per step and commits the pick it prepared. Rejects a second proposal at
    // the boundary that replaces the prepared one.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    std::vector<std::string> proposed;
    std::vector<std::string> committed;
    m_core->setRadioProvider(
        [&proposed](int, const std::unordered_set<std::string> &) {
            proposed.push_back(std::string("/radio-") + std::to_string(proposed.size() + 1));
            return std::vector<Track>{makeTrack(proposed.back())};
        },
        [&committed](const Track &pick) {
            committed.push_back((pick.path));
            return true;
        });
    m_core->setShuffleMode(ShuffleMode::Radio);
    m_core->setRadioShufflePercent(100);
    m_core->playAt(0);
    NT_COMPARE(proposed.size(), 1);

    for (int step = 0; step < 6; ++step) {
        if (step % 2 == 0) {
            m_core->next();
        } else {
            endTrackNaturally();
        }
        NT_COMPARE(proposed.size(), step + 2);
    }
    NT_COMPARE(committed, std::vector<std::string>(proposed.begin(), proposed.begin() + 6));
}

void PlayerCoreTest::libraryShufflePullRateMatchesPercent()
{
    // Caller-visible claim: Library shuffle pulls a library track on the
    // configured share of steps, on explicit Next and at natural ends alike.
    // Rejects rolling twice per step: re-rolling only a prepared queue advance
    // pulls on p + (1 - p) p of Next steps (0.51 at 30%), and re-rolling only a
    // prepared pull pulls on p * p of natural ends (0.09). The seed makes the
    // 1,000 steps of each kind reproducible; the bound sits 5 standard
    // deviations from 0.30.
    for (const bool joined : {true, false}) {
        m_backend->followsFormats = joined;
        std::vector<Track> queue;
        for (int row = 0; row < 8; ++row) {
            queue.push_back(makeTrack(std::string("/q") + std::to_string(row)));
            // Neighbours in different formats cannot be joined by such an output.
            if (!joined) queue.back().sampleRateHz = row % 2 == 0 ? 44100 : 48000;
        }
        m_core->resetQueue(queue);
        std::vector<std::string> proposed;
        installCountingLibraryProvider(proposed);
        m_core->seedRandom(20261019);
        m_core->setRepeatMode(RepeatMode::All);
        m_core->setShuffleMode(ShuffleMode::Library);
        m_core->setLibraryShufflePercent(30);
        m_core->playAt(0);

        constexpr int stepsPerKind = 1000;
        int nextPulls = 0;
        int naturalPulls = 0;
        for (int step = 0; step < 2 * stepsPerKind; ++step) {
            const std::size_t sizeBefore = m_core->queue().size();
            const bool explicitNext = step % 2 == 0;
            if (explicitNext) {
                m_core->next();
            } else {
                endTrackNaturally();
            }
            if (m_core->queue().size() > sizeBefore) {
                ++(explicitNext ? nextPulls : naturalPulls);
            }
        }
        const double nextRate = double(nextPulls) / stepsPerKind;
        const double naturalRate = double(naturalPulls) / stepsPerKind;
        NT_VERIFY2(nextRate > 0.23 && nextRate < 0.37, std::to_string(nextRate).c_str());
        NT_VERIFY2(naturalRate > 0.23 && naturalRate < 0.37, std::to_string(naturalRate).c_str());
    }
}

void PlayerCoreTest::queueShuffleNextRepicksPreparedRow()
{
    // Caller-visible claim: an explicit Next under queue shuffle rolls a fresh
    // row rather than playing the row preloaded for a natural end. Rejects
    // reusing the prepared row on Next.
    std::vector<Track> queue;
    for (int row = 0; row < 10; ++row) {
        queue.push_back(makeTrack(std::string("/q") + std::to_string(row)));
    }
    m_core->resetQueue(queue);
    m_core->seedRandom(7);
    m_core->setRepeatMode(RepeatMode::All);
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->playAt(0);

    int repicked = 0;
    for (int step = 0; step < 40; ++step) {
        const std::string prepared = m_backend->preparedUrls.back();
        m_core->next();
        if (fileUrl(m_core->currentTrack().path) != prepared) {
            ++repicked;
        }
    }
    NT_VERIFY(repicked > 0);
}

void PlayerCoreTest::preparedPullYieldsToReplacedQueue()
{
    // Caller-visible claim: a library track prepared for a queue that has
    // since been replaced is not played; the boundary draws for the queue it
    // advances. Rejects playing the stale pull.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    std::vector<std::string> proposed;
    installCountingLibraryProvider(proposed);
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);
    m_core->playAt(0);
    NT_COMPARE(proposed, std::vector<std::string>{"/lib-1"});

    m_core->resetQueue(makeTracks({"/a", "/c"}), 0);
    m_core->next();

    NT_COMPARE(m_core->currentTrack().path, std::string("/lib-2"));
}

void PlayerCoreTest::preparedPullYieldsToLoweredPercent()
{
    // Caller-visible claim: lowering the pull chance applies to the very next
    // step. Rejects playing a pull rolled under the previous chance.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    std::vector<std::string> proposed;
    installCountingLibraryProvider(proposed);
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);
    m_core->playAt(0);
    NT_COMPARE(proposed, std::vector<std::string>{"/lib-1"});

    m_core->setLibraryShufflePercent(0);
    m_core->next();

    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_COMPARE(m_core->queue().size(), std::size_t(2));
}

void PlayerCoreTest::undoShowsTheRestoredCurrentSong()
{
    int cleared = 0;
    const auto connection = m_core->playbackCleared.connect([&cleared] { ++cleared; });
    const auto start = [this] {
        m_core->resetQueue(makeTracks({"/a", "/b"}));
        m_core->playAt(1);
    };
    const std::vector<std::function<void()>> edits{
        [&] { m_core->removeRows({0, 1}); },
        [&] { m_core->clearAll(); },
    };
    for (const auto &edit : edits) {
        start();
        edit();
        NT_VERIFY(m_core->currentTrack().path.empty());
        NT_VERIFY(m_core->undoQueueEdit());
        NT_COMPARE(m_core->queueIndex(), 1);
        NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
        NT_COMPARE(m_core->currentTrack().queueOccurrenceId, m_core->currentOccurrenceId());
        // Showing the song does not start it.
        NT_COMPARE(static_cast<int>(m_backend->state()), static_cast<int>(PlaybackBackend::State::Stopped));

        cleared = 0;
        NT_VERIFY(m_core->redoQueueEdit());
        NT_VERIFY(m_core->currentTrack().path.empty());
        NT_COMPARE(cleared, 1);
    }

    // A replaced queue comes back with the song that was current in it.
    m_core->resetQueue(makeTracks({"/a", "/b"}), 0, 1);
    m_core->presentTrack(m_core->queue().at(0));
    m_core->resetQueue(makeTracks({"/x"}), 0, 1, PlayerCore::QueueResetIntent::IntentionalReplace, {}, true);
    m_core->presentTrack(m_core->queue().at(0));
    NT_VERIFY(m_core->undoQueueEdit());
    NT_COMPARE(m_core->currentTrack().path, std::string("/a"));
    NT_VERIFY(m_core->redoQueueEdit());
    NT_COMPARE(m_core->currentTrack().path, std::string("/x"));

    // A song that plays stays on display and is not interrupted.
    start();
    m_core->removeRows({0});
    const auto played = m_backend->playedUrls.size();
    nt::SignalSpy changed(m_core->currentTrackChanged);
    NT_VERIFY(m_core->undoQueueEdit());
    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_COMPARE(changed.size(), 0);
    NT_COMPARE(m_backend->playedUrls.size(), played);
}

void PlayerCoreTest::raisedShufflePercentReplacesGaplessPreload()
{
    // Library shuffle: raising 0% -> 100% must clear the preloaded queue track
    // so both natural gapless boundaries and manual Next apply the new chance
    // with a single provider draw.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    std::vector<std::string> proposed;
    installCountingLibraryProvider(proposed);
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(0);
    m_core->playAt(0);
    NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));
    NT_VERIFY(proposed.empty());

    m_core->setLibraryShufflePercent(100);
    NT_VERIFY(m_backend->preparedUrls.back().empty());
    NT_COMPARE(proposed, std::vector<std::string>{"/lib-1"});

    endTrackNaturally();
    NT_COMPARE(m_core->currentTrack().path, std::string("/lib-1"));
    NT_COMPARE(m_core->queue().size(), std::size_t(3));
    NT_COMPARE(proposed, (std::vector<std::string>{"/lib-1", "/lib-2"}));

    // Lowering 100% -> 0% re-preloads an in-queue row for a natural transition
    // without drawing again.
    m_core->setLibraryShufflePercent(0);
    NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));
    endTrackNaturally();
    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_COMPARE(m_core->queue().size(), std::size_t(3));
    NT_COMPARE(proposed, (std::vector<std::string>{"/lib-1", "/lib-2"}));

    // Manual Next parity on 0% -> 100%.
    proposed.clear();
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(0);
    m_core->playAt(0);
    NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));
    m_core->setLibraryShufflePercent(100);
    m_core->next();
    NT_COMPARE(m_core->currentTrack().path, std::string("/lib-1"));
    NT_COMPARE(proposed, (std::vector<std::string>{"/lib-1", "/lib-2"}));

    // Radio shuffle: raising 0% -> 100% must clear the preloaded queue track
    // and commit the radio pick at the natural boundary.
    std::vector<std::string> radioProposed;
    std::vector<std::string> radioCommitted;
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setRadioProvider(
        [&radioProposed](int, const std::unordered_set<std::string> &) {
            radioProposed.push_back(std::string("/radio-") + std::to_string(radioProposed.size() + 1));
            return std::vector<Track>{makeTrack(radioProposed.back())};
        },
        [&radioCommitted](const Track &pick) {
            radioCommitted.push_back((pick.path));
            return true;
        });
    m_core->setShuffleMode(ShuffleMode::Radio);
    m_core->setRadioShufflePercent(0);
    m_core->playAt(0);
    NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));
    NT_VERIFY(radioProposed.empty());

    m_core->setRadioShufflePercent(100);
    NT_VERIFY(m_backend->preparedUrls.back().empty());
    NT_COMPARE(radioProposed, std::vector<std::string>{"/radio-1"});
    NT_VERIFY(radioCommitted.empty());

    endTrackNaturally();
    NT_COMPARE(m_core->currentTrack().path, std::string("/radio-1"));
    NT_COMPARE(m_core->queue().size(), std::size_t(3));
    NT_COMPARE(radioProposed, (std::vector<std::string>{"/radio-1", "/radio-2"}));
    NT_COMPARE(radioCommitted, std::vector<std::string>{"/radio-1"});
}

void PlayerCoreTest::preparedPullYieldsToShuffleModeChange()
{
    // Caller-visible claim: leaving Library shuffle stops library pulls at
    // once. Rejects playing a pull prepared under Library shuffle.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    std::vector<std::string> proposed;
    installCountingLibraryProvider(proposed);
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);
    m_core->playAt(0);
    NT_COMPARE(proposed, std::vector<std::string>{"/lib-1"});

    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->next();

    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_COMPARE(m_core->queue().size(), std::size_t(2));
}

void PlayerCoreTest::preparedPullYieldsToMissingTrack()
{
    // Caller-visible claim: a prepared library track that went missing, or no
    // longer resolves to a file, is replaced by a fresh draw at the boundary.
    // Rejects playing (and then skipping) the vanished track.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    std::vector<std::string> proposed;
    installCountingLibraryProvider(proposed);
    std::unordered_set<std::string> vanished;
    m_core->setPathResolver([&vanished](const Track &track) -> std::string {
        return vanished.contains((track.path)) ? std::string() : track.path;
    });
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);
    m_core->playAt(0);
    NT_COMPARE(proposed, std::vector<std::string>{"/lib-1"});

    m_core->markTracksMissing({"/lib-1"});
    m_core->next();
    NT_COMPARE(m_core->currentTrack().path, std::string("/lib-2"));
    NT_COMPARE(proposed, (std::vector<std::string>{"/lib-1", "/lib-2", "/lib-3"}));

    vanished.insert(std::string("/lib-3"));
    nt::SignalSpy unresolvable(m_core.get()->trackUnresolvable);
    endTrackNaturally();
    NT_COMPARE(m_core->currentTrack().path, std::string("/lib-4"));
    NT_COMPARE(unresolvable.count(), 0);
    NT_VERIFY(std::ranges::none_of(m_core->queue(), [](const Track &track) {
        return track.path == std::string("/lib-3");
    }));
}

void PlayerCoreTest::providerInstalledAfterPreparingIsConsulted()
{
    // Caller-visible claim: a provider that arrives after the step was
    // prepared (a Radio shuffle session finishing in the background, a library
    // opening) takes part in that step. Rejects keeping to the queue because
    // the step was prepared while no provider could pull.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setShuffleMode(ShuffleMode::Radio);
    m_core->setRadioShufflePercent(100);
    m_core->playAt(0);

    m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack(std::string("/radio"))};
    });
    m_core->next();
    NT_COMPARE(m_core->currentTrack().path, std::string("/radio"));

    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);
    m_core->playAt(0);
    m_core->setRandomTrackProvider([](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack(std::string("/lib"))};
    });
    m_core->next();
    NT_COMPARE(m_core->currentTrack().path, std::string("/lib"));
}

void PlayerCoreTest::inactiveShufflePercentPreservesGaplessHandoff()
{
    // Changing a shuffle percentage that does not govern the active mode must
    // preserve the already-valid gapless preload and let preparedTrackStarted
    // commit without stopping or restarting the successor.
    const auto verifyPreserved = [&](ShuffleMode mode, bool radioActive, auto mutateInactive) {
        m_backend->playedUrls.clear();
        m_backend->preparedUrls.clear();
        m_backend->stopCalls = 0;
        m_core->setRadioActive(false);
        m_core->setRadioProvider({});
        m_core->setShuffleMode(mode);
        m_core->setLibraryShufflePercent(0);
        m_core->setRadioShufflePercent(0);
        m_core->resetQueue(makeTracks({"/a", "/b"}));
        if (radioActive) {
            m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
                return std::vector<Track>{makeTrack(std::string("/radio-unused"))};
            });
            m_core->setRadioActive(true);
        }
        m_core->playAt(0);
        NT_COMPARE(m_backend->playedUrls.size(), 1);
        NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));
        NT_COMPARE(m_backend->stopCalls, 0);

        mutateInactive();
        m_backend->preparedTrackStarted();

        NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
        NT_COMPARE(m_core->queueIndex(), 1);
        NT_COMPARE(m_backend->stopCalls, 0);
        NT_COMPARE(m_backend->playedUrls.size(), 1);
    };

    verifyPreserved(ShuffleMode::Off, false, [&] {
        m_core->setLibraryShufflePercent(100);
        m_core->setRadioShufflePercent(100);
    });
    verifyPreserved(ShuffleMode::Library, false, [&] {
        m_core->setRadioShufflePercent(100);
    });
    verifyPreserved(ShuffleMode::Radio, false, [&] {
        m_core->setLibraryShufflePercent(100);
    });
    verifyPreserved(ShuffleMode::Library, true, [&] {
        m_core->setLibraryShufflePercent(100);
        m_core->setRadioShufflePercent(100);
    });
    verifyPreserved(ShuffleMode::Off, true, [&] {
        m_core->setRadioActive(false);
        m_core->setRadioProvider({});
    });
    verifyPreserved(ShuffleMode::Queue, true, [&] {
        m_core->setRadioActive(false);
        m_core->setRadioProvider({});
    });
    int replacementProviderCalls = 0;
    verifyPreserved(ShuffleMode::Library, true, [&] {
        m_core->setLibraryShufflePercent(100);
        m_core->setRadioProvider([&replacementProviderCalls](int, const std::unordered_set<std::string> &) {
            ++replacementProviderCalls;
            return std::vector<Track>{makeTrack(std::string("/radio-replacement"))};
        });
        NT_COMPARE(replacementProviderCalls, 0);
    });
    // After /b starts at queue end, prepareNext() consults the new provider once.
    NT_COMPARE(replacementProviderCalls, 1);
    verifyPreserved(ShuffleMode::Off, false, [&] {
        m_core->appendTracks(makeTracks({"/c"}));
    });

    // Control: stopping Radio when Library shuffle at 100% takes over must pull
    // once from the library rather than silently committing the preloaded queue row.
    {
        std::vector<std::string> stopProposed;
        m_backend->playedUrls.clear();
        m_backend->preparedUrls.clear();
        m_backend->stopCalls = 0;
        m_core->setRadioActive(false);
        m_core->setRepeatMode(RepeatMode::Off);
        m_core->setShuffleMode(ShuffleMode::Library);
        m_core->setLibraryShufflePercent(100);
        installCountingLibraryProvider(stopProposed);
        m_core->resetQueue(makeTracks({"/a", "/b"}));
        m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
            return std::vector<Track>{makeTrack(std::string("/radio-unused"))};
        });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));
        NT_VERIFY(stopProposed.empty());

        m_core->setRadioActive(false);
        m_core->setRadioProvider({});
        m_backend->preparedTrackStarted();
        NT_COMPARE(m_core->currentTrack().path, std::string("/lib-1"));
        NT_COMPARE(stopProposed, (std::vector<std::string>{"/lib-1", "/lib-2"}));
        m_core->setRandomTrackProvider({});
        m_core->setLibraryShufflePercent(0);
    }

    // Control: replacing the Radio provider at queue end discards a stale prepared
    // radio pick and consults the newly installed provider at the boundary.
    {
        m_core->setRadioActive(false);
        m_core->setRepeatMode(RepeatMode::Off);
        m_core->setShuffleMode(ShuffleMode::Off);
        m_core->resetQueue(makeTracks({"/a"}));
        m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
            return std::vector<Track>{makeTrack(std::string("/radio-stale"))};
        });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
            return std::vector<Track>{makeTrack(std::string("/radio-fresh"))};
        });
        endTrackNaturally();
        NT_COMPARE(m_core->currentTrack().path, std::string("/radio-fresh"));
    }

    // Synchronous trackFinished handler removing the prepared successor must
    // abort the armed gapless handoff rather than indexing past queue end.
    {
        m_backend->playedUrls.clear();
        m_backend->preparedUrls.clear();
        m_backend->stopCalls = 0;
        m_core->setRadioActive(false);
        m_core->setRepeatMode(RepeatMode::Off);
        m_core->setShuffleMode(ShuffleMode::Queue);
        m_core->resetQueue(makeTracks({"/a", "/b"}));
        m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
            return std::vector<Track>{makeTrack(std::string("/radio-unused"))};
        });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));

        m_core->setRadioActive(false);
        m_core->setRadioProvider({});
        int finishedSignals = 0;
        auto conn = m_core->trackFinished.connectScoped([this, &finishedSignals](const Track &) {
                ++finishedSignals;
                m_core->removeRows({1});
            });
        m_backend->preparedTrackStarted();
        conn.disconnect();

        NT_COMPARE(finishedSignals, 1);
        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        NT_COMPARE(m_core->queueIndex(), 0);
        NT_COMPARE(m_core->currentTrack().path, std::string("/a"));
        NT_VERIFY(!m_backend->hasSource());
    }

    // Synchronous trackFinished handler calling resetQueue() without playAt()
    // must stop the already-started gapless successor rather than leaving it
    // playing; calling resetQueue() + playAt() must retain playback control.
    {
        m_backend->playedUrls.clear();
        m_backend->preparedUrls.clear();
        m_backend->stopCalls = 0;
        m_core->setRadioActive(false);
        m_core->setRepeatMode(RepeatMode::Off);
        m_core->setShuffleMode(ShuffleMode::Queue);
        m_core->resetQueue(makeTracks({"/a", "/b"}));
        m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
            return std::vector<Track>{makeTrack(std::string("/radio-unused"))};
        });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));

        m_core->setRadioActive(false);
        m_core->setRadioProvider({});
        auto conn = m_core->trackFinished.connectScoped([this](const Track &) {
                m_core->resetQueue(makeTracks({"/x"}));
            });
        m_backend->preparedTrackStarted();
        conn.disconnect();

        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        NT_COMPARE(m_core->queue().front().path, std::string("/x"));
        NT_COMPARE(m_core->queueIndex(), -1);
        NT_VERIFY(m_backend->stopCalls >= 1);
        NT_VERIFY(!m_backend->hasSource());
    }
    {
        m_backend->playedUrls.clear();
        m_backend->preparedUrls.clear();
        m_backend->stopCalls = 0;
        m_core->setRadioActive(false);
        m_core->setRepeatMode(RepeatMode::Off);
        m_core->setShuffleMode(ShuffleMode::Queue);
        m_core->resetQueue(makeTracks({"/a", "/b"}));
        m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
            return std::vector<Track>{makeTrack(std::string("/radio-unused"))};
        });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));

        m_core->setRadioActive(false);
        m_core->setRadioProvider({});
        auto conn = m_core->trackFinished.connectScoped([this](const Track &) {
                m_core->resetQueue(makeTracks({"/x"}));
                m_core->playAt(0);
            });
        m_backend->preparedTrackStarted();
        conn.disconnect();

        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        NT_COMPARE(m_core->queueIndex(), 0);
        NT_COMPARE(m_core->currentTrack().path, std::string("/x"));
        NT_COMPARE(m_backend->stopCalls, 0);
        NT_COMPARE(m_backend->playedUrls.back(), fileUrl("/x"));
    }

    // Synchronous trackFinished handler calling resetQueue([/x, /y], 0) without
    // issuing a playback command must preserve cursor index 0 and stop the
    // outgoing completion without advancing to /y, on both gapless and finished paths.
    for (const bool gaplessPath : {true, false}) {
        m_backend->playedUrls.clear();
        m_backend->preparedUrls.clear();
        m_backend->stopCalls = 0;
        m_core->setRadioActive(false);
        m_core->setRepeatMode(RepeatMode::Off);
        m_core->setShuffleMode(ShuffleMode::Off);
        m_core->resetQueue(makeTracks({"/a", "/b"}));
        m_core->playAt(0);
        NT_COMPARE(m_backend->playedUrls, std::vector<std::string>{fileUrl("/a")});
        NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));

        int finishedSignals = 0;
        auto conn = m_core->trackFinished.connectScoped([this, &finishedSignals](const Track &) {
                ++finishedSignals;
                m_core->resetQueue(makeTracks({"/x", "/y"}), 0);
            });
        if (gaplessPath) {
            m_backend->onGaplessTrackAdvanced();
            NT_COMPARE(m_backend->currentSource(), fileUrl("/b"));
            m_backend->preparedTrackStarted();
        } else {
            m_backend->finished();
        }
        conn.disconnect();

        NT_COMPARE(finishedSignals, 1);
        NT_COMPARE(m_core->queue().size(), std::size_t(2));
        NT_COMPARE(m_core->queue().at(0).path, std::string("/x"));
        NT_COMPARE(m_core->queue().at(1).path, std::string("/y"));
        NT_COMPARE(m_core->queueIndex(), 0);
        NT_COMPARE(m_backend->playedUrls, std::vector<std::string>{fileUrl("/a")});
        NT_COMPARE(m_backend->stopCalls, 1);
        NT_VERIFY(!m_backend->hasSource());
    }

    // Ordinary completion with an acquired PrepareNext extension lease must
    // release that prepared lease when a direct trackFinished handler resets
    // the queue with an explicit cursor, without advancing or leaking leases.
    {
        struct LeasingMediaResolver final : MediaResolver {
            int nextLeaseNumber = 0;
            std::vector<MediaLease> releasedLeases;
            Async::RequestId resolve(const Track &track, ResolvePurpose, Done done) override
            {
                Async::Result<PlayableSource> result;
                result.status = Async::Status::Ok;
                PlayableSource source;
                source.url = "https://example.invalid/stream";
                source.local = false;
                source.extensionId = "example.provider";
                source.mediaPath = track.path;
                source.queueOccurrenceId = track.queueOccurrenceId;
                source.lease = MediaLease{
                    "example.provider",
                    "lease-" + std::to_string(++nextLeaseNumber),
                    track.queueOccurrenceId,
                    {},
                    0,
                    1,
                    0,
                };
                result.value = std::move(source);
                done(std::move(result));
                return static_cast<Async::RequestId>(nextLeaseNumber);
            }
            void cancel(Async::RequestId) override {}
            void releaseLease(const MediaLease &lease) override { releasedLeases.push_back(lease); }
            std::optional<std::uint64_t> beginRead(const PlayableSource &, bool) override { return 1; }
        };

        LeasingMediaResolver resolver;
        m_core->setMediaResolver(&resolver);
        const auto detach = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

        const std::string extUri = MediaRef{"example.provider", "next"}.toUri();
        m_backend->playedUrls.clear();
        m_backend->preparedUrls.clear();
        m_backend->stopCalls = 0;
        m_core->setRadioActive(false);
        m_core->setRepeatMode(RepeatMode::Off);
        m_core->setShuffleMode(ShuffleMode::Off);
        m_core->resetQueue(makeTracks({"/a", extUri}));
        m_core->playAt(0);
        NT_COMPARE(resolver.nextLeaseNumber, 1);
        NT_VERIFY(resolver.releasedLeases.empty());

        int finishedSignals = 0;
        auto conn = m_core->trackFinished.connectScoped([this, &finishedSignals](const Track &) {
                ++finishedSignals;
                m_core->resetQueue(makeTracks({"/x", "/y"}), 0);
            });
        m_backend->finished();
        conn.disconnect();

        NT_COMPARE(finishedSignals, 1);
        NT_COMPARE(m_core->queueIndex(), 0);
        NT_COMPARE(m_backend->playedUrls, std::vector<std::string>{fileUrl("/a")});
        NT_COMPARE(m_backend->stopCalls, 1);
        NT_VERIFY(!m_backend->hasSource());
        // Lease must be released at completion before detaching the resolver.
        NT_COMPARE(resolver.releasedLeases.size(), 1);
        NT_COMPARE(resolver.releasedLeases.front().leaseId, std::string("lease-1"));

        // Control: resetQueue + playAt with a new extension successor releases
        // the old prepared lease and preserves the newly acquired one.
        m_backend->playedUrls.clear();
        m_backend->stopCalls = 0;
        resolver.releasedLeases.clear();
        m_core->resetQueue(makeTracks({"/a", extUri}));
        m_core->playAt(0);
        NT_COMPARE(resolver.nextLeaseNumber, 2);
        NT_VERIFY(resolver.releasedLeases.empty());

        const std::string extUri2 = MediaRef{"example.provider", "next2"}.toUri();
        auto connPlay = m_core->trackFinished.connectScoped([this, extUri2](const Track &) {
                m_core->resetQueue(makeTracks(std::vector<std::string>{"/x", extUri2}), 0);
                m_core->playAt(0);
            });
        m_backend->finished();
        connPlay.disconnect();

        NT_COMPARE(m_core->queueIndex(), 0);
        NT_COMPARE(m_core->currentTrack().path, std::string("/x"));
        NT_COMPARE(m_backend->stopCalls, 0);
        NT_COMPARE(resolver.nextLeaseNumber, 3);
        NT_COMPARE(resolver.releasedLeases.size(), 1);
        NT_COMPARE(resolver.releasedLeases.front().leaseId, std::string("lease-2"));
    }

    // Synchronous trackFinished handler appending the pre-resolved library pick
    // must invalidate the fallback proposal so the next play selects a fresh track
    // instead of duplicating /lib in the queue.
    {
        m_backend->playedUrls.clear();
        m_backend->preparedUrls.clear();
        m_backend->stopCalls = 0;
        m_core->setRadioActive(false);
        m_core->setRepeatMode(RepeatMode::Off);
        m_core->setShuffleMode(ShuffleMode::Library);
        m_core->setLibraryShufflePercent(100);
        m_core->setRandomTrackProvider([](int, const std::unordered_set<std::string> &exclude) {
            if (!exclude.contains("/lib")) {
                return std::vector<Track>{makeTrack(std::string("/lib"))};
            }
            return std::vector<Track>{makeTrack(std::string("/fresh"))};
        });
        m_core->resetQueue(makeTracks({"/a", "/b"}));
        m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
            return std::vector<Track>{makeTrack(std::string("/radio-unused"))};
        });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        NT_COMPARE(m_backend->preparedUrls.back(), fileUrl("/b"));

        m_core->setRadioActive(false);
        m_core->setRadioProvider({});
        auto conn = m_core->trackFinished.connectScoped([this](const Track &) {
                m_core->appendTracks(makeTracks({"/lib"}));
            });
        m_backend->preparedTrackStarted();
        conn.disconnect();

        std::vector<std::string> queuePaths;
        for (const Track &t : m_core->queue()) queuePaths.push_back((t.path));
        NT_COMPARE(queuePaths, (std::vector<std::string>{"/a", "/b", "/lib", "/fresh"}));
        NT_COMPARE(m_core->currentTrack().path, std::string("/fresh"));
        m_core->setRandomTrackProvider({});
        m_core->setLibraryShufflePercent(0);
    }

    // When active Radio yields no pick at queue end and falls through to
    // Library shuffle, raising Library percentage from 0% to 100% must
    // re-evaluate and pull from the library instead of stopping.
    std::vector<std::string> proposed;
    m_core->setRadioActive(false);
    m_core->setRepeatMode(RepeatMode::Off);
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(0);
    m_core->resetQueue(makeTracks({"/a"}));
    installCountingLibraryProvider(proposed);
    m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) { return std::vector<Track>{}; });
    m_core->setRadioActive(true);
    m_core->playAt(0);
    NT_VERIFY(proposed.empty());

    m_core->setLibraryShufflePercent(100);
    NT_COMPARE(proposed, std::vector<std::string>{"/lib-1"});
    endTrackNaturally();
    NT_COMPARE(m_core->currentTrack().path, std::string("/lib-1"));
    NT_COMPARE(m_core->queue().size(), std::size_t(2));
}

void PlayerCoreTest::radioJitCommitsOnlyAfterPlaybackAdmission()
{
    m_core->resetQueue(makeTracks({"/seed"}));
    std::vector<std::string> committed;
    const std::vector<Track> candidates = {
        makeTrack(std::string("/skip.flac")),
        makeTrack(std::string("/dsd-decline.dsf")),
        makeTrack(std::string("/ok.flac")),
        makeTrack(std::string("/dsd-accept.dsf")),
    };
    m_core->setRadioProvider(
        [&candidates](int, const std::unordered_set<std::string> &exclude) {
            for (const Track &candidate : candidates) {
                if (!exclude.contains(candidate.path)) {
                    return std::vector<Track>{candidate};
                }
            }
            return std::vector<Track>{};
        },
        [&committed](const Track &pick) {
            committed.push_back((pick.path));
            return true;
        });
    m_core->setPlaybackStartPlanner([](const Track &track) {
        PlayerCore::PlaybackStartPlan plan;
        if (track.path == std::string_view("/skip.flac")) {
            plan.action = PlayerCore::PlaybackStartPlan::Action::Skip;
            plan.reason = "policy skip";
        } else if (track.path.ends_with(".dsf")) {
            plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
            plan.device = "hw:0,0";
        }
        return plan;
    });
    m_core->setRadioActive(true);
    m_core->playAt(0);

    // /skip.flac skips without committing; cascade moves to /dsd-decline.dsf
    // and defers without committing either.
    m_backend->finished();
    NT_VERIFY(m_core->pendingDsdTakeoverRequest().has_value());
    NT_COMPARE(std::string(m_core->pendingDsdTakeoverRequest()->track.path), std::string("/dsd-decline.dsf"));
    NT_VERIFY(committed.empty());
    NT_COMPARE(m_core->queue().size(), std::size_t(1));

    // Declining /dsd-decline.dsf skips it without committing and commits /ok.flac once.
    m_core->resolveDsdTakeover(false);
    NT_COMPARE(m_core->currentTrack().path, std::string("/ok.flac"));
    NT_COMPARE(committed, std::vector<std::string>{"/ok.flac"});
    NT_COMPARE(m_core->queue().size(), std::size_t(2));
    m_backend->stateChanged(PlaybackBackend::State::Playing);

    // Next boundary: because rejected picks were not committed or queued,
    // /skip.flac skips again and /dsd-decline.dsf is still eligible; accepting
    // it now commits cleanly once and switches to native DSD.
    m_core->next();
    NT_VERIFY(m_core->pendingDsdTakeoverRequest().has_value());
    NT_COMPARE(std::string(m_core->pendingDsdTakeoverRequest()->track.path), std::string("/dsd-decline.dsf"));
    NT_COMPARE(committed, std::vector<std::string>{"/ok.flac"});
    m_core->resolveDsdTakeover(true);
    NT_COMPARE(m_core->currentTrack().path, std::string("/dsd-decline.dsf"));
    NT_COMPARE(m_backend->outputModes.back(), PlaybackBackend::OutputMode::NativeDsd);
    NT_COMPARE(m_backend->outputDevices.back(), std::string("hw:0,0"));
    NT_COMPARE(committed, (std::vector<std::string>{"/ok.flac", "/dsd-decline.dsf"}));
    NT_COMPARE(m_core->queue().size(), std::size_t(3));
    m_backend->stateChanged(PlaybackBackend::State::Playing);

    // Superseding a deferred DSD takeover via stop() leaves it uncommitted.
    m_core->next();
    NT_VERIFY(m_core->pendingDsdTakeoverRequest().has_value());
    NT_COMPARE(std::string(m_core->pendingDsdTakeoverRequest()->track.path), std::string("/dsd-accept.dsf"));
    m_core->stop();
    NT_VERIFY(!m_core->pendingDsdTakeoverRequest().has_value());
    m_core->resolveDsdTakeover(true);
    NT_COMPARE(committed, (std::vector<std::string>{"/ok.flac", "/dsd-decline.dsf"}));
    NT_COMPARE(m_core->queue().size(), std::size_t(3));
}

void PlayerCoreTest::radioJitExtensionAdmissionStaysOutOfQueueUntilAdmitted()
{
    class AdmissionMediaResolver final : public MediaResolver {
    public:
        struct ResolveReq {
            Async::RequestId id = 0;
            Track track;
            ResolvePurpose purpose;
            Done done;
        };
        struct AdmitReq {
            PlaybackSessionEvent event;
            AdmissionDone done;
        };
        std::vector<ResolveReq> resolveRequests;
        std::vector<AdmitReq> admitRequests;
        std::unordered_set<Async::RequestId> cancelledRequests;
        std::vector<std::string> releasedLeaseIds;
        bool requireAdmission = true;

        Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
        {
            const Async::RequestId id = ++m_nextId;
            resolveRequests.push_back({id, track, purpose, std::move(done)});
            return id;
        }
        void cancel(Async::RequestId id) override { cancelledRequests.insert(id); }
        bool requiresPlaybackAdmission(const Track &) const override { return requireAdmission; }
        void admitPlayback(const PlaybackSessionEvent &event, AdmissionDone done) override
        {
            admitRequests.push_back({event, std::move(done)});
        }
        void releaseLease(const MediaLease &lease) override
        {
            if (lease.valid()) {
                releasedLeaseIds.push_back((lease.leaseId));
            }
        }

        void completeResolveOk(int idx, const std::string &leaseId, const std::string &url = std::string("https://example.invalid/ext"))
        {
            auto req = std::move(resolveRequests[idx]);
            Async::Result<PlayableSource> res;
            res.status = Async::Status::Ok;
            PlayableSource src;
            src.url = url;
            src.local = false;
            src.extensionId = "ext.demo";
            src.mediaPath = req.track.path;
            src.queueOccurrenceId = req.track.queueOccurrenceId;
            src.lease.extensionId = "ext.demo";
            src.lease.leaseId = leaseId;
            src.lease.occurrenceId = req.track.queueOccurrenceId;
            res.value = std::move(src);
            req.done(std::move(res));
        }

        void completeResolveFail(int idx, const std::string &code = std::string("resolve_failed"),
                                 const std::string &message = std::string("upstream unavailable"))
        {
            auto req = std::move(resolveRequests[idx]);
            Async::Result<PlayableSource> res;
            res.status = Async::Status::Failed;
            res.error.code = code;
            res.error.message = message;
            req.done(std::move(res));
        }

        void completeAdmit(int idx, bool ok, const std::string &problem = {})
        {
            auto req = std::move(admitRequests[idx]);
            req.done(ok, problem);
        }

    private:
        Async::RequestId m_nextId = 0;
    };

    AdmissionMediaResolver resolver;
    m_core->setMediaResolver(&resolver);
    const auto clearResolver = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

    const auto extTrack = [](const std::string &id) {
        Track t = makeTrack(MediaRef{"ext.demo", id}.toUri());
        return t;
    };

    // (a) Resolver failure with no fallback: track never enters queue, 0 commits.
    {
        std::vector<std::string> committed;
        const std::vector<Track> candidates = {extTrack(std::string("fail-only"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back((pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_backend->finished();
        NT_COMPARE(resolver.resolveRequests.size(), 1);
        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        NT_VERIFY(committed.empty());

        resolver.completeResolveFail(0);
        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        NT_VERIFY(committed.empty());
        NT_VERIFY(m_backend->playedUrls.empty());
        NT_COMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
    }

    // (a2) Resolver failure with local fallback: rejected extension track stays
    // out of the queue and fallback plays and commits cleanly.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        std::vector<std::string> committed;
        const std::vector<Track> candidates = {
            extTrack(std::string("fail-fallback")),
            makeTrack(std::string("/local-fallback.flac")),
        };
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back((pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_backend->finished();
        NT_COMPARE(resolver.resolveRequests.size(), 1);
        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        NT_VERIFY(committed.empty());

        resolver.completeResolveFail(0);
        NT_COMPARE(m_core->queue().size(), std::size_t(2));
        NT_COMPARE(m_core->queue().at(1).path, std::string("/local-fallback.flac"));
        NT_COMPARE(committed, std::vector<std::string>{"/local-fallback.flac"});
        NT_COMPARE(m_backend->playedUrls, std::vector<std::string>{fileUrl(std::string("/local-fallback.flac"))});
    }

    // (b) Durable admission failure: row stays out of queue, 0 commits, lease released.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        resolver.releasedLeaseIds.clear();
        std::vector<std::string> committed;
        const std::vector<Track> candidates = {extTrack(std::string("admit-fail"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back((pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_backend->finished();
        NT_COMPARE(resolver.resolveRequests.size(), 1);
        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        resolver.completeResolveOk(0, std::string("lease-admit-fail"));
        NT_COMPARE(resolver.admitRequests.size(), 1);
        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        NT_VERIFY(committed.empty());
        NT_VERIFY(resolver.releasedLeaseIds.empty());

        resolver.completeAdmit(0, false, std::string("report storage unavailable"));
        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        NT_VERIFY(committed.empty());
        NT_COMPARE(resolver.releasedLeaseIds, std::vector<std::string>{"lease-admit-fail"});
        NT_VERIFY(m_backend->playedUrls.empty());
        NT_COMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
    }

    // (c1) Radio stopped while async resolve is in-flight: request cancelled,
    // late resolve success releases lease and never inserts or plays.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        resolver.cancelledRequests.clear();
        resolver.releasedLeaseIds.clear();
        std::vector<std::string> committed;
        const std::vector<Track> candidates = {extTrack(std::string("stop-mid-resolve"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back((pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_backend->finished();
        NT_COMPARE(resolver.resolveRequests.size(), 1);
        const Async::RequestId reqId = resolver.resolveRequests.front().id;
        NT_COMPARE(m_core->queue().size(), std::size_t(1));

        m_core->setRadioActive(false);
        NT_VERIFY(resolver.cancelledRequests.contains(reqId));

        // Simulate late callback delivery after radio stopped.
        resolver.completeResolveOk(0, std::string("lease-late-stop"));
        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        NT_VERIFY(committed.empty());
        NT_COMPARE(resolver.releasedLeaseIds, std::vector<std::string>{"lease-late-stop"});
        NT_VERIFY(m_backend->playedUrls.empty());
    }

    // (c2) Radio provider replaced while async durable admission is in-flight:
    // late admission success releases lease, commits zero picks, and emits one
    // matching Ended report for the durably-started session.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        resolver.releasedLeaseIds.clear();
        std::vector<std::string> committed;
        std::vector<PlaybackSessionEvent> sessionEvents;
        auto eventConn = m_core->playbackSessionEvent.connectScoped(
            [&sessionEvents](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });
        const auto disconnectEvents = nt::makeScopeGuard([&] { eventConn.disconnect(); });

        const std::vector<Track> candidates = {extTrack(std::string("replace-mid-admit"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back((pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_backend->finished();
        NT_COMPARE(resolver.resolveRequests.size(), 1);
        resolver.completeResolveOk(0, std::string("lease-late-replace"));
        NT_COMPARE(resolver.admitRequests.size(), 1);
        const std::string startedSessionId = (resolver.admitRequests.front().event.sessionId);
        NT_VERIFY(!startedSessionId.empty());
        NT_COMPARE(m_core->queue().size(), std::size_t(1));

        sessionEvents.clear();
        m_core->setRadioProvider({});
        resolver.completeAdmit(0, true);
        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        NT_VERIFY(committed.empty());
        NT_COMPARE(resolver.releasedLeaseIds, std::vector<std::string>{"lease-late-replace"});
        NT_VERIFY(m_backend->playedUrls.empty());

        std::vector<PlaybackSessionEvent> matchingEnded;
        for (const PlaybackSessionEvent &ev : std::as_const(sessionEvents)) {
            if (ev.sessionId == startedSessionId && ev.kind == PlaybackSessionEvent::Kind::Ended) {
                matchingEnded.push_back(ev);
            }
        }
        NT_COMPARE(matchingEnded.size(), 1);
        NT_COMPARE(matchingEnded.front().endReason, PlaybackSessionEvent::EndReason::Replaced);
        NT_COMPARE(matchingEnded.front().eventSeq, 2u);
    }

    // (c3) Manual queue row appended while async durable admission is in-flight:
    // clears pending admission/tracker immediately and settles late admission
    // success with one matching Ended report without touching the manual row.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        resolver.releasedLeaseIds.clear();
        std::vector<std::string> committed;
        std::vector<PlaybackSessionEvent> sessionEvents;
        auto eventConn = m_core->playbackSessionEvent.connectScoped(
            [&sessionEvents](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });
        const auto disconnectEvents = nt::makeScopeGuard([&] { eventConn.disconnect(); });

        const std::vector<Track> candidates = {extTrack(std::string("queue-edit-mid-admit"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back((pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_backend->finished();
        NT_COMPARE(resolver.resolveRequests.size(), 1);
        resolver.completeResolveOk(0, std::string("lease-queue-edit"));
        NT_COMPARE(resolver.admitRequests.size(), 1);
        const std::string startedSessionId = (resolver.admitRequests.front().event.sessionId);
        NT_VERIFY(!startedSessionId.empty());

        sessionEvents.clear();
        m_core->appendTracks(makeTracks({"/manual-added"}));
        NT_COMPARE(m_core->queue().size(), std::size_t(2));
        NT_COMPARE(m_core->queue().at(1).path, std::string("/manual-added"));

        resolver.completeAdmit(0, true);
        NT_COMPARE(m_core->queue().size(), std::size_t(2));
        NT_COMPARE(m_core->queue().at(1).path, std::string("/manual-added"));
        NT_VERIFY(committed.empty());
        NT_COMPARE(resolver.releasedLeaseIds, std::vector<std::string>{"lease-queue-edit"});
        NT_VERIFY(m_backend->playedUrls.empty());

        std::vector<PlaybackSessionEvent> matchingEnded;
        for (const PlaybackSessionEvent &ev : std::as_const(sessionEvents)) {
            if (ev.sessionId == startedSessionId && ev.kind == PlaybackSessionEvent::Kind::Ended) {
                matchingEnded.push_back(ev);
            }
        }
        NT_COMPARE(matchingEnded.size(), 1);
        NT_COMPARE(matchingEnded.front().endReason, PlaybackSessionEvent::EndReason::Replaced);
        NT_COMPARE(matchingEnded.front().eventSeq, 2u);
    }

    // (c4) Radio pick commit callback refuses after durable admission succeeds:
    // releases lease, keeps row out of queue, and emits one matching Ended report.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        resolver.releasedLeaseIds.clear();
        std::vector<PlaybackSessionEvent> sessionEvents;
        auto eventConn = m_core->playbackSessionEvent.connectScoped(
            [&sessionEvents](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });
        const auto disconnectEvents = nt::makeScopeGuard([&] { eventConn.disconnect(); });

        const std::vector<Track> candidates = {extTrack(std::string("commit-refused"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [](const Track &) { return false; });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_backend->finished();
        NT_COMPARE(resolver.resolveRequests.size(), 1);
        resolver.completeResolveOk(0, std::string("lease-commit-refused"));
        NT_COMPARE(resolver.admitRequests.size(), 1);
        const std::string startedSessionId = (resolver.admitRequests.front().event.sessionId);
        NT_VERIFY(!startedSessionId.empty());

        sessionEvents.clear();
        resolver.completeAdmit(0, true);
        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        NT_COMPARE(resolver.releasedLeaseIds, std::vector<std::string>{"lease-commit-refused"});
        NT_VERIFY(m_backend->playedUrls.empty());

        std::vector<PlaybackSessionEvent> matchingEnded;
        for (const PlaybackSessionEvent &ev : std::as_const(sessionEvents)) {
            if (ev.sessionId == startedSessionId && ev.kind == PlaybackSessionEvent::Kind::Ended) {
                matchingEnded.push_back(ev);
            }
        }
        NT_COMPARE(matchingEnded.size(), 1);
        NT_COMPARE(matchingEnded.front().endReason, PlaybackSessionEvent::EndReason::Skipped);
        NT_COMPARE(matchingEnded.front().eventSeq, 2u);
    }

    // (c5) Superseded admission that fails (ok=false) emits no Ended report
    // and never disturbs a newer playing session.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        resolver.releasedLeaseIds.clear();
        std::vector<PlaybackSessionEvent> sessionEvents;
        auto eventConn = m_core->playbackSessionEvent.connectScoped(
            [&sessionEvents](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });
        const auto disconnectEvents = nt::makeScopeGuard([&] { eventConn.disconnect(); });

        const std::vector<Track> candidates = {extTrack(std::string("superseded-admit-fail"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [](const Track &) { return true; });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_backend->finished();
        NT_COMPARE(resolver.resolveRequests.size(), 1);
        resolver.completeResolveOk(0, std::string("lease-superseded-fail"));
        NT_COMPARE(resolver.admitRequests.size(), 1);
        const std::string supersededSessionId = (resolver.admitRequests.front().event.sessionId);

        m_core->appendTracks(makeTracks({"/new-active"}));
        m_core->playAt(1);
        sessionEvents.clear();

        resolver.completeAdmit(0, false, std::string("storage unavailable"));
        NT_COMPARE(resolver.releasedLeaseIds, std::vector<std::string>{"lease-superseded-fail"});
        NT_COMPARE(m_core->currentTrack().path, std::string("/new-active"));
        NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
        for (const PlaybackSessionEvent &ev : std::as_const(sessionEvents)) {
            NT_VERIFY2(ev.sessionId != supersededSessionId,
                     "Failed durable admission must not Ended");
            NT_VERIFY2(ev.kind != PlaybackSessionEvent::Kind::Ended,
                     "Stale failed admission must not disturb newer session");
        }
    }

    // (c6) Direct currentIndexChanged listener removes the media resolver during
    // final commit: withdrawn source never reaches the backend, and the durably
    // admitted session emits one matching Ended report.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        resolver.releasedLeaseIds.clear();
        std::vector<PlaybackSessionEvent> sessionEvents;
        auto eventConn = m_core->playbackSessionEvent.connectScoped(
            [&sessionEvents](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });
        const auto disconnectEvents = nt::makeScopeGuard([&] { eventConn.disconnect(); });

        const std::vector<Track> candidates = {extTrack(std::string("resolver-removed-on-index"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [](const Track &) { return true; });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_backend->finished();
        NT_COMPARE(resolver.resolveRequests.size(), 1);
        resolver.completeResolveOk(0, std::string("lease-resolver-removed"),
                                   std::string("https://example.invalid/withdrawn"));
        NT_COMPARE(resolver.admitRequests.size(), 1);
        const std::string startedSessionId = (resolver.admitRequests.front().event.sessionId);
        NT_VERIFY(!startedSessionId.empty());

        bool detachedInIndexSignal = false;
        auto indexConn = m_core->currentIndexChanged.connectScoped([this, &detachedInIndexSignal](int index, bool) {
                if (index == 1 && !detachedInIndexSignal) {
                    detachedInIndexSignal = true;
                    m_core->setMediaResolver(nullptr);
                }
            });
        const auto restoreResolver = nt::makeScopeGuard([&] {
            indexConn.disconnect();
            m_core->setMediaResolver(&resolver);
        });

        sessionEvents.clear();
        resolver.completeAdmit(0, true);
        NT_VERIFY(detachedInIndexSignal);
        NT_VERIFY(m_backend->playedUrls.empty());

        std::vector<PlaybackSessionEvent> matchingEnded;
        for (const PlaybackSessionEvent &ev : std::as_const(sessionEvents)) {
            if (ev.sessionId == startedSessionId && ev.kind == PlaybackSessionEvent::Kind::Ended) {
                matchingEnded.push_back(ev);
            }
        }
        NT_COMPARE(matchingEnded.size(), 1);
        NT_COMPARE(matchingEnded.front().endReason, PlaybackSessionEvent::EndReason::Replaced);
        NT_COMPARE(matchingEnded.front().eventSeq, 2u);
    }

    // (c7) Direct PlaybackSessionTracker::eventReady listener starts, admits,
    // and publishes a second session when the first settles: the second session
    // survives settlement intact and emits Ended when stopped.
    {
        PlaybackSessionTracker tracker;
        const Track firstTrack = extTrack(std::string("reentrant-first"));
        const Track secondTrack = extTrack(std::string("reentrant-second"));
        PlayableSource firstSource;
        firstSource.connectionId = "conn-1";
        PlayableSource secondSource;
        secondSource.connectionId = "conn-2";

        tracker.stage(firstTrack, firstSource, true, 1);
        const PlaybackSessionEvent firstStart = tracker.prepareDurableStart();
        NT_VERIFY(tracker.isAdmitting());

        std::string secondSessionId;
        std::vector<PlaybackSessionEvent> events;
        auto conn = tracker.eventReady.connectScoped([&](const PlaybackSessionEvent &ev) {
                events.push_back(ev);
                if (ev.sessionId == firstStart.sessionId
                    && ev.kind == PlaybackSessionEvent::Kind::Ended
                    && secondSessionId.empty()) {
                    tracker.stage(secondTrack, secondSource, true, 2);
                    const PlaybackSessionEvent secondStart = tracker.prepareDurableStart();
                    secondSessionId = (secondStart.sessionId);
                    tracker.publishDurableStart(secondStart);
                }
            });
        const auto disconnectTracker = nt::makeScopeGuard([&] { conn.disconnect(); });

        tracker.settleAdmittedStart(firstStart, PlaybackSessionEvent::EndReason::Replaced);
        NT_VERIFY(!secondSessionId.empty());
        NT_COMPARE(tracker.currentSessionId(), secondSessionId);
        NT_VERIFY(tracker.hasSession());
        NT_VERIFY(!tracker.isAdmitting());

        tracker.end(PlaybackSessionEvent::EndReason::Stopped);
        NT_VERIFY(tracker.currentSessionId().empty());
        int firstEnded = 0;
        int secondEnded = 0;
        for (const PlaybackSessionEvent &ev : std::as_const(events)) {
            if (ev.kind != PlaybackSessionEvent::Kind::Ended) continue;
            if (ev.sessionId == firstStart.sessionId) ++firstEnded;
            if (ev.sessionId == secondSessionId) ++secondEnded;
        }
        NT_COMPARE(firstEnded, 1);
        NT_COMPARE(secondEnded, 1);
    }

    // (d) Control: async resolve + async admission succeed -> row enters queue,
    // commits once, plays, and keeps its active lease.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        resolver.releasedLeaseIds.clear();
        std::vector<std::string> committed;
        const std::vector<Track> candidates = {extTrack(std::string("admit-ok"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back((pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_backend->finished();
        NT_COMPARE(resolver.resolveRequests.size(), 1);
        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        resolver.completeResolveOk(0, std::string("lease-admit-ok"),
                                   std::string("https://example.invalid/admit-ok"));
        NT_COMPARE(resolver.admitRequests.size(), 1);
        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        NT_VERIFY(committed.empty());

        resolver.completeAdmit(0, true);
        NT_COMPARE(m_core->queue().size(), std::size_t(2));
        NT_COMPARE(m_core->queue().at(1).path, candidates.front().path);
        NT_COMPARE(committed, std::vector<std::string>{(candidates.front().path)});
        NT_VERIFY(resolver.releasedLeaseIds.empty());
        NT_COMPARE(m_backend->playedUrls, std::vector<std::string>{std::string(std::string("https://example.invalid/admit-ok"))});
    }
}

void PlayerCoreTest::dsdTakeoverAcceptanceRevalidatesPathBeforeCommit()
{
    bool dsdResolvable = true;
    m_core->setPathResolver([&dsdResolvable](const Track &track) -> std::string {
        if (track.path.ends_with(".dsf") && !dsdResolvable) {
            return {};
        }
        return track.path;
    });
    m_core->setPlaybackStartPlanner([](const Track &track) {
        PlayerCore::PlaybackStartPlan plan;
        if (track.path.ends_with(".dsf")) {
            plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
            plan.device = "hw:0,0";
        }
        return plan;
    });

    // (a) Withdrawn path with no fallback: accepting DSD takeover does not
    // grow the queue, does not commit, and never sends the stale URL to the backend.
    {
        dsdResolvable = true;
        std::vector<std::string> committed;
        const std::vector<Track> candidates = {makeTrack(std::string("/withdrawn-only.dsf"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back((pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_backend->finished();
        NT_VERIFY(m_core->pendingDsdTakeoverRequest().has_value());
        NT_COMPARE(std::string(m_core->pendingDsdTakeoverRequest()->track.path), std::string("/withdrawn-only.dsf"));
        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        NT_VERIFY(committed.empty());

        nt::SignalSpy unresolvableSpy(m_core.get()->trackUnresolvable);
        dsdResolvable = false;
        m_core->resolveDsdTakeover(true);

        NT_COMPARE(unresolvableSpy.count(), 1);
        NT_COMPARE(std::get<0>(unresolvableSpy.first()).path, std::string("/withdrawn-only.dsf"));
        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        NT_VERIFY(committed.empty());
        NT_VERIFY(m_backend->playedUrls.empty());
        NT_COMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
    }

    // (b) Withdrawn path with playable fallback: skips the stale DSD pick
    // without committing or sending its URL, and plays/commits the fallback.
    {
        dsdResolvable = true;
        std::vector<std::string> committed;
        const std::vector<Track> candidates = {
            makeTrack(std::string("/withdrawn-dsd.dsf")),
            makeTrack(std::string("/live-fallback.flac")),
        };
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back((pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_backend->finished();
        NT_VERIFY(m_core->pendingDsdTakeoverRequest().has_value());
        NT_COMPARE(m_core->queue().size(), std::size_t(1));

        dsdResolvable = false;
        m_core->resolveDsdTakeover(true);

        NT_COMPARE(m_core->queue().size(), std::size_t(2));
        NT_COMPARE(m_core->queue().at(1).path, std::string("/live-fallback.flac"));
        NT_COMPARE(committed, std::vector<std::string>{"/live-fallback.flac"});
        NT_COMPARE(m_backend->playedUrls, std::vector<std::string>{fileUrl(std::string("/live-fallback.flac"))});
    }
}

void PlayerCoreTest::insertTracksAtAdjustsCurrentIndexAndIsUndoable()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);
    NT_VERIFY(!m_core->canUndoQueueEdit());

    m_core->insertTracksAt(1, makeTracks({"/x", "/y"}));
    NT_COMPARE(m_core->queue().size(), std::size_t(5));
    NT_COMPARE(m_core->queue().at(0).path, std::string("/a"));
    NT_COMPARE(m_core->queue().at(1).path, std::string("/x"));
    NT_COMPARE(m_core->queue().at(2).path, std::string("/y"));
    NT_COMPARE(m_core->queue().at(3).path, std::string("/b"));
    NT_COMPARE(m_core->queueIndex(), 3);
    NT_VERIFY(m_core->canUndoQueueEdit());

    NT_VERIFY(m_core->undoQueueEdit());
    NT_COMPARE(m_core->queue().size(), std::size_t(3));
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->currentTrack().path, std::string("/b"));
    NT_VERIFY(m_core->canRedoQueueEdit());

    NT_VERIFY(m_core->redoQueueEdit());
    NT_COMPARE(m_core->queue().size(), std::size_t(5));
    NT_COMPARE(m_core->queueIndex(), 3);
    NT_COMPARE(m_core->queue().at(1).path, std::string("/x"));
}

void PlayerCoreTest::deduplicateQueueKeepsPlayingOccurrenceAndSupportsUndoRedo()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/a", "/c", "/b"}));
    m_core->playAt(2); // currently playing the SECOND "/a"

    const int removed = m_core->deduplicateQueue();
    NT_COMPARE(removed, 2);
    NT_COMPARE(m_core->queue().size(), std::size_t(3));
    NT_COMPARE(m_core->queue().at(0).path, std::string("/b"));
    NT_COMPARE(m_core->queue().at(1).path, std::string("/a"));
    NT_COMPARE(m_core->queue().at(2).path, std::string("/c"));
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->currentTrack().path, std::string("/a"));

    NT_COMPARE(m_core->deduplicateQueue(), 0);

    NT_VERIFY(m_core->undoQueueEdit());
    NT_COMPARE(m_core->queue().size(), std::size_t(5));
    NT_COMPARE(m_core->queueIndex(), 2);

    NT_VERIFY(m_core->redoQueueEdit());
    NT_COMPARE(m_core->queue().size(), std::size_t(3));
    NT_COMPARE(m_core->queueIndex(), 1);
}

void PlayerCoreTest::multiStepQueueUndoRedoPreservesPlayback()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d"}));
    m_core->playAt(1); // playing /b
    const std::size_t playsBefore = m_backend->playedUrls.size();

    m_core->moveRows({0, 2}, 4); // [/b, /d, /a, /c], current /b at 0
    NT_COMPARE(m_core->queue().at(0).path, std::string("/b"));
    NT_COMPARE(m_core->queueIndex(), 0);

    m_core->removeRows({1}); // [/b, /a, /c]
    NT_COMPARE(m_core->queue().size(), std::size_t(3));

    NT_VERIFY(m_core->undoQueueEdit()); // back to [/b, /d, /a, /c]
    NT_COMPARE(m_core->queue().size(), std::size_t(4));
    NT_COMPARE(m_core->queue().at(1).path, std::string("/d"));
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_backend->playedUrls.size(), playsBefore);

    NT_VERIFY(m_core->undoQueueEdit()); // back to [/a, /b, /c, /d], current /b at 1
    NT_COMPARE(m_core->queue().at(0).path, std::string("/a"));
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_backend->playedUrls.size(), playsBefore);

    NT_VERIFY(!m_core->undoQueueEdit());
    NT_VERIFY(m_core->redoQueueEdit());
    NT_COMPARE(m_core->queue().at(0).path, std::string("/b"));
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_backend->playedUrls.size(), playsBefore);
}

void PlayerCoreTest::patchExtensionIdentityPreservesServiceArtworkAndBackfillsDuration()
{
    class ArtworkMediaResolver final : public MediaResolver {
    public:
        Async::RequestId resolve(const Track &track, ResolvePurpose, Done done) override
        {
            Async::Result<PlayableSource> result;
            result.status = Async::Status::Ok;
            PlayableSource src;
            src.url = "https://example.invalid/stream";
            src.mediaPath = track.path;
            src.queueOccurrenceId = track.queueOccurrenceId;
            src.connectionId = track.extensionConnectionId;
            src.listingId = track.extensionListingId;
            src.artwork.ref = track.extensionArtworkRef;
            src.artwork.width = track.extensionArtworkWidth;
            src.artwork.height = track.extensionArtworkHeight;
            result.value = std::move(src);
            done(result);
            return ++m_req;
        }
        void cancel(Async::RequestId) override {}
        bool sourceIsCurrent(const PlayableSource &) const override { return true; }
    private:
        Async::RequestId m_req = 0;
    };

    ArtworkMediaResolver resolver;
    m_core->setMediaResolver(&resolver);

    Track ext;
    ext.path = MediaRef{"org.muzaiten.ytm", "abc123"}.toUri();
    ext.title = "Stream Song";
    ext.artistName = "Stream Artist";
    ext.durationMs = 0;
    ext.extensionConnectionId = "conn-1";
    ext.extensionArtworkRef = "art-ref-1";
    ext.extensionArtworkWidth = 600;
    ext.extensionArtworkHeight = 600;

    m_core->resetQueue({ext});
    m_core->playAt(0);
    NT_VERIFY(m_core->currentServiceArtworkSource() != nullptr);
    NT_COMPARE(std::string(m_core->currentServiceArtworkSource()->artwork.ref), std::string("art-ref-1"));

    // Simulate rating an un-admitted playing extension track, which assigns
    // localCatalogue + extensionListingId onto the queue row mid-playback.
    LocalCatalogueIdentity identity;
    identity.recording = "recording_01testrec";
    identity.observedRecording = identity.recording;
    identity.canonicalRecording = identity.recording;
    m_core->patchExtensionIdentity(ext.path, identity, "listing_01testlist",
                                   PlayerCore::ExtensionIdentityScope{.publicScope = false, .connectionId = "conn-1"});

    NT_VERIFY(m_core->currentServiceArtworkSource() != nullptr);
    NT_COMPARE(std::string(m_core->currentServiceArtworkSource()->artwork.ref), std::string("art-ref-1"));
    NT_COMPARE(std::string(m_core->currentServiceArtworkSource()->listingId), std::string("listing_01testlist"));
    NT_COMPARE(m_core->currentTrack().extensionListingId, std::string("listing_01testlist"));

    // Cross-account and cross-scope path-equal rows must never receive another account's ID.
    Track acctARow = ext;
    acctARow.localCatalogue.reset();
    acctARow.extensionListingId.clear();
    acctARow.extensionConnectionId = "conn-account-a";
    Track acctBRow = ext;
    acctBRow.localCatalogue.reset();
    acctBRow.extensionListingId.clear();
    acctBRow.extensionConnectionId = "conn-account-b";
    Track publicRow = ext;
    publicRow.localCatalogue.reset();
    publicRow.extensionListingId.clear();
    publicRow.extensionConnectionId.clear();
    publicRow.extensionListing = TrackListingIdentity{
        .service = "youtube-music",
        .key = "track-1",
        .accountScoped = false,
    };
    m_core->resetQueue({acctARow, acctBRow, publicRow});
    LocalCatalogueIdentity acctAId;
    acctAId.recording = "recording_01accounta";
    acctAId.observedRecording = acctAId.recording;
    acctAId.canonicalRecording = acctAId.recording;
    m_core->patchExtensionIdentity(ext.path, acctAId, "listing_01accounta",
                                   PlayerCore::ExtensionIdentityScope{.publicScope = false,
                                                                      .connectionId = "conn-account-a"});
    NT_VERIFY(m_core->queue().at(0).localCatalogue.has_value());
    NT_COMPARE(m_core->queue().at(0).localCatalogue->recording, std::string("recording_01accounta"));
    NT_COMPARE(m_core->queue().at(0).extensionListingId, std::string("listing_01accounta"));
    NT_VERIFY(!m_core->queue().at(1).localCatalogue.has_value());
    NT_VERIFY(m_core->queue().at(1).extensionListingId.empty());
    NT_VERIFY(!m_core->queue().at(2).localCatalogue.has_value());
    NT_VERIFY(m_core->queue().at(2).extensionListingId.empty());

    // Restore original single-row queue for the duration backfill check below.
    m_core->resetQueue({ext});
    m_core->playAt(0);
    m_core->patchExtensionIdentity(ext.path, identity, "listing_01testlist",
                                   PlayerCore::ExtensionIdentityScope{.publicScope = false, .connectionId = "conn-1"});

    // Duration resolved by the backend backfills the playing row without resetting playback.
    const std::size_t playsBefore = m_backend->playedUrls.size();
    m_core->backfillCurrentTrackDuration(215000);
    NT_COMPARE(m_core->currentTrack().durationMs, 215000LL);
    NT_COMPARE(m_core->queue().at(0).durationMs, 215000LL);
    NT_COMPARE(m_backend->playedUrls.size(), playsBefore);

    m_core->setMediaResolver(nullptr);
}

void PlayerCoreTest::extensionStreamResolveBackfillsMetadataAndDoesNotEmitOnRatingEdits()
{
    class BackfillMediaResolver final : public MediaResolver {
    public:
        Async::RequestId resolve(const Track &track, ResolvePurpose, Done done) override
        {
            Async::Result<PlayableSource> result;
            result.status = Async::Status::Ok;
            PlayableSource src;
            src.url = "file:///tmp/backfill-stream.opus";
            src.extensionId = "org.muzaiten.ytm";
            src.mediaPath = track.path;
            src.queueOccurrenceId = track.queueOccurrenceId;
            src.connectionId = track.extensionConnectionId;
            src.metadata.durationMs = 204000;
            src.metadata.album = "Backfilled Album";
            src.metadata.date = "2024";
            src.metadata.artist = "Resolved Artist";
            src.metadata.trackNumber = 3;
            src.metadata.likeStatus = "like";
            result.value = std::move(src);
            done(result);
            return ++m_req;
        }
        void cancel(Async::RequestId) override {}
        bool sourceIsCurrent(const PlayableSource &) const override { return true; }
    private:
        Async::RequestId m_req = 0;
    };

    BackfillMediaResolver resolver;
    m_core->setMediaResolver(&resolver);
    nt::SignalSpy backfillSpy(m_core.get()->extensionTrackMetadataBackfilled);

    Track ext;
    ext.path = MediaRef{"org.muzaiten.ytm", "vid-bf-1"}.toUri();
    ext.title = "Sparse Track";
    ext.artistName = "Initial Artist";
    ext.extensionConnectionId = "conn-1";

    m_core->resetQueue({ext, ext});
    m_core->playAt(0);

    NT_COMPARE(m_core->currentTrack().albumTitle, std::string("Backfilled Album"));
    NT_COMPARE(m_core->currentTrack().date, std::string("2024"));
    NT_COMPARE(m_core->currentTrack().durationMs, 204000LL);
    NT_COMPARE(m_core->currentTrack().trackNumber, 3);
    NT_COMPARE(m_core->currentTrack().extensionLikeStatus, std::string("like"));
    // Existing artistName should be preserved (only missing fields are backfilled).
    NT_COMPARE(m_core->currentTrack().artistName, std::string("Initial Artist"));
    // Both matching queue rows received the backfilled facts.
    NT_COMPARE(m_core->queue().at(0).albumTitle, std::string("Backfilled Album"));
    NT_COMPARE(m_core->queue().at(1).date, std::string("2024"));
    NT_COMPARE(backfillSpy.count(), 1);

    // Rating edits must NOT extensionTrackMetadataBackfilled.
    m_core->updateTrackRating(ext.path, 80, true, false);
    m_core->applyRatingSync(ext.path, 100);
    NT_COMPARE(backfillSpy.count(), 1);

    m_core->setMediaResolver(nullptr);
}

void PlayerCoreTest::mergeExtensionTrackMetadataBackfillsDatesArtAndRatingsInPlace()
{
    Track t1;
    t1.path = MediaRef{"org.muzaiten.ytm", "vid-merge-1"}.toUri();
    t1.title = "Track One";
    t1.artistName = "Artist A";
    t1.albumTitle = "Album X";
    t1.date = "2024";
    t1.effectiveRating0To100 = Rating::unset;

    Track t2;
    t2.path = MediaRef{"org.muzaiten.ytm", "vid-merge-2"}.toUri();
    t2.title = "Track Two";
    t2.artistName = "Artist A";
    t2.effectiveRating0To100 = Rating::unset;

    m_core->resetQueue({t1, t2});
    nt::SignalSpy changedSpy(m_core.get()->queueTracksChanged);

    Track upd1;
    upd1.path = t1.path;
    upd1.date = "2024-03-15";
    upd1.extensionAlbumKey = "MPREb_123";
    upd1.extensionArtworkRef = "art-123";
    upd1.extensionArtworkSha256 = std::string(64, 'a');
    upd1.effectiveRating0To100 = 80;
    upd1.hasUserRating = true;

    Track upd2;
    upd2.path = t2.path;
    upd2.albumTitle = "Album X";
    upd2.date = "2024-03-15";
    upd2.extensionAlbumKey = "MPREb_123";
    upd2.extensionArtworkRef = "art-123";
    upd2.extensionArtworkSha256 = std::string(64, 'a');

    const std::vector<Track> updates{upd1, upd2};

    NT_VERIFY(m_core->mergeExtensionTrackMetadata(updates));
    NT_COMPARE(changedSpy.count(), 1);
    NT_COMPARE(m_core->queue().at(0).date, std::string("2024-03-15"));
    NT_COMPARE(m_core->queue().at(0).extensionAlbumKey, std::string("MPREb_123"));
    NT_COMPARE(m_core->queue().at(0).extensionArtworkRef, std::string("art-123"));
    NT_COMPARE(m_core->queue().at(0).extensionArtworkSha256, std::string(64, 'a'));
    NT_COMPARE(m_core->queue().at(0).effectiveRating0To100, 80);
    NT_VERIFY(m_core->queue().at(0).hasUserRating);
    NT_COMPARE(m_core->queue().at(1).albumTitle, std::string("Album X"));
    NT_COMPARE(m_core->queue().at(1).date, std::string("2024-03-15"));

    // Merging the exact same metadata again is a no-op and does not redundant signals.
    NT_VERIFY(!m_core->mergeExtensionTrackMetadata(updates));
    NT_COMPARE(changedSpy.count(), 1);
}

void PlayerCoreTest::startResolvedTrackBackfillSurvivesQueueDetachAndSnapshotRelease()
{
    // Reproduces a copy-on-write detach + old-buffer release inside startResolvedTrack:
    // an external snapshot holds a shared reference to PlayerCore::queue(), then drops
    // the old buffer when queueTracksChanged/currentTrackChanged fires during metadata
    // backfill. Taking track/source by value ensures setSourceIdentity/play never
    // dereference the freed queue element.
    struct AdmittingBackfillResolver final : MediaResolver {
        bool requiresPlaybackAdmission(const Track &) const override { return true; }
        void admitPlayback(const PlaybackSessionEvent &, AdmissionDone done) override
        {
            done(true, {});
        }
        Async::RequestId resolve(const Track &track, ResolvePurpose, Done done) override
        {
            PlayableSource src;
            src.url = "http://127.0.0.1:42421/stream/" + track.title;
            src.extensionId = "org.muzaiten.ytm";
            src.mediaPath = track.path;
            src.connectionId = "conn-1";
            src.queueOccurrenceId = track.queueOccurrenceId;
            src.metadata.album = "Recovered Album";
            src.metadata.date = "2025";
            src.metadata.durationMs = 195000;
            done({1, 0, Async::Status::Ok, std::move(src), {}});
            return 1;
        }
        void cancel(Async::RequestId) override {}
        bool sourceIsCurrent(const PlayableSource &) const override { return true; }
    };

    AdmittingBackfillResolver resolver;
    m_core->setMediaResolver(&resolver);
    const auto detach = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

    Track t1;
    t1.path = MediaRef{"org.muzaiten.ytm", "vid-cow-1"}.toUri();
    t1.title = "Track1";
    t1.artistName = "Artist1";

    Track t2;
    t2.path = MediaRef{"org.muzaiten.ytm", "vid-cow-2"}.toUri();
    t2.title = "Track2";
    t2.artistName = "Artist2";

    m_core->resetQueue({t1, t2});

    // Pin a shared COW reference just like SnapshotPublisher does, and replace it
    // synchronously inside the signal handlers so the old vector buffer is freed
    // before setSourceIdentity() runs.
    std::vector<Track> snapshotQueue = m_core->queue();
    m_core->queueTracksChanged.connect([&](const std::vector<int> &) {
        snapshotQueue = m_core->queue();
    });
    m_core->currentTrackChanged.connect([&](const Track &, bool) {
        snapshotQueue = m_core->queue();
    });

    m_core->playAt(0);
    m_core->next();

    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->currentTrack().path, t2.path);
    NT_COMPARE(m_core->currentTrack().albumTitle, std::string("Recovered Album"));
    NT_COMPARE(m_core->currentTrack().date, std::string("2025"));
    NT_COMPARE(m_core->queue().at(1).albumTitle, std::string("Recovered Album"));
    NT_VERIFY(!m_backend->sourceIdentities.empty());
    NT_COMPARE(m_backend->sourceIdentities.back().first, t2.path);
    NT_COMPARE(m_backend->sourceIdentities.back().second, std::string(std::string("http://127.0.0.1:42421/stream/Track2")));
    NT_COMPARE(m_backend->playedUrls.back(), std::string(std::string("http://127.0.0.1:42421/stream/Track2")));
}

void PlayerCoreTest::freshServiceLikeStateReplacesExisting()
{
    struct LikeResolver final : MediaResolver {
        std::string nextLikeStatus;
        std::string nextConnectionId = std::string("conn-B");
        int resolveCount = 0;
        Async::RequestId resolve(const Track &track, ResolvePurpose, Done done) override
        {
            ++resolveCount;
            PlayableSource src;
            src.url = "http://127.0.0.1:42422/stream/" + std::to_string(resolveCount);
            src.extensionId = "example.ext";
            src.mediaPath = track.path;
            src.connectionId = track.extensionConnectionId.empty() ? nextConnectionId : track.extensionConnectionId;
            src.queueOccurrenceId = track.queueOccurrenceId;
            src.lease.extensionId = src.extensionId;
            src.lease.leaseId = "lease-" + std::to_string(resolveCount);
            src.lease.occurrenceId = track.queueOccurrenceId;
            src.lease.connectionId = src.connectionId;
            src.lease.expiresAtMs = nowEpochMs() + 60000;
            src.metadata.likeStatus = nextLikeStatus;
            done({static_cast<Async::RequestId>(resolveCount), 0, Async::Status::Ok, std::move(src), {}});
            return static_cast<Async::RequestId>(resolveCount);
        }
        void cancel(Async::RequestId) override {}
        bool sourceIsCurrent(const PlayableSource &) const override { return true; }
        Async::RequestId checkLease(const MediaLease &lease, CheckDone done) override
        {
            const auto reqId = static_cast<Async::RequestId>(++resolveCount);
            done({reqId, 0, Async::Status::Ok, LeaseCheckResult{lease.expiresAtMs}, {}});
            return reqId;
        }
    };

    LikeResolver resolver;
    m_core->setMediaResolver(&resolver);
    const auto detach = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

    const std::string sharedPath = MediaRef{"example.ext", "item-like"}.toUri();
    auto makeRow = [&](const std::string &connId, const std::string &likeStatus) {
        Track row;
        row.path = sharedPath;
        row.title = "Like Track";
        row.artistName = "Artist";
        row.extensionConnectionId = connId;
        row.extensionLikeStatus = likeStatus;
        return row;
    };

    // Queue the same extension URI under conn-A (row 0), conn-B (rows 1 & 2), and unpinned (row 3).
    m_core->resetQueue({
        makeRow(std::string("conn-A"), std::string("like")),
        makeRow(std::string("conn-B"), std::string("like")),
        makeRow(std::string("conn-B"), std::string("like")),
        makeRow(std::string(), std::string("like")),
    });

    nt::SignalSpy rowsSpy(m_core.get()->queueTracksChanged);
    nt::SignalSpy backfillSpy(m_core.get()->extensionTrackMetadataBackfilled);
    nt::SignalSpy updatedSpy(m_core.get()->currentTrackUpdated);

    // 1. Fresh indifferent observation from media.resolve on conn-B replaces conn-B rows only;
    //    conn-A and unpinned occurrences stay untouched and never have their connection ID rewritten.
    resolver.nextLikeStatus = std::string("indifferent");
    m_core->playAt(1);
    NT_COMPARE(m_core->currentTrack().extensionConnectionId, std::string("conn-B"));
    NT_COMPARE(m_core->currentTrack().extensionLikeStatus, std::string("indifferent"));
    NT_COMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("indifferent"));
    NT_COMPARE(m_core->queue().at(2).extensionLikeStatus, std::string("indifferent"));
    NT_COMPARE(m_core->queue().at(0).extensionConnectionId, std::string("conn-A"));
    NT_COMPARE(m_core->queue().at(0).extensionLikeStatus, std::string("like"));
    NT_COMPARE(m_core->queue().at(3).extensionConnectionId, std::string());
    NT_COMPARE(m_core->queue().at(3).extensionLikeStatus, std::string("like"));
    NT_VERIFY(rowsSpy.count() >= 1);
    NT_COMPARE(backfillSpy.count(), 1);

    // 2. mergeExtensionTrackMetadata matches by (connection, item) and replaces like state on any fresh observation.
    rowsSpy.clear();
    updatedSpy.clear();
    Track dislikeUpdate;
    dislikeUpdate.path = sharedPath;
    dislikeUpdate.extensionConnectionId = "conn-B";
    dislikeUpdate.extensionLikeStatus = "dislike";
    NT_VERIFY(m_core->mergeExtensionTrackMetadata({dislikeUpdate}));
    NT_COMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("dislike"));
    NT_COMPARE(m_core->queue().at(2).extensionLikeStatus, std::string("dislike"));
    NT_COMPARE(m_core->currentTrack().extensionLikeStatus, std::string("dislike"));
    NT_COMPARE(m_core->queue().at(0).extensionConnectionId, std::string("conn-A"));
    NT_COMPARE(m_core->queue().at(0).extensionLikeStatus, std::string("like"));
    NT_COMPARE(m_core->queue().at(3).extensionConnectionId, std::string());
    NT_COMPARE(m_core->queue().at(3).extensionLikeStatus, std::string("like"));
    NT_COMPARE(rowsSpy.count(), 1);
    NT_COMPARE(updatedSpy.count(), 1);

    Track indifferentUpdate;
    indifferentUpdate.path = sharedPath;
    indifferentUpdate.extensionConnectionId = "conn-B";
    indifferentUpdate.extensionLikeStatus = "indifferent";
    NT_VERIFY(m_core->mergeExtensionTrackMetadata({indifferentUpdate}));
    NT_COMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("indifferent"));
    NT_COMPARE(m_core->queue().at(2).extensionLikeStatus, std::string("indifferent"));
    NT_COMPARE(m_core->currentTrack().extensionLikeStatus, std::string("indifferent"));
    NT_COMPARE(m_core->queue().at(0).extensionLikeStatus, std::string("like"));

    Track likeUpdate;
    likeUpdate.path = sharedPath;
    likeUpdate.extensionConnectionId = "conn-B";
    likeUpdate.extensionLikeStatus = "like";
    NT_VERIFY(m_core->mergeExtensionTrackMetadata({likeUpdate}));
    NT_COMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("like"));
    NT_COMPARE(m_core->queue().at(2).extensionLikeStatus, std::string("like"));
    NT_COMPARE(m_core->currentTrack().extensionLikeStatus, std::string("like"));

    // 3. Partial patch without like_status (empty = unobserved) preserves existing observed state.
    Track artOnlyPatch;
    artOnlyPatch.path = sharedPath;
    artOnlyPatch.extensionConnectionId = "conn-B";
    artOnlyPatch.extensionArtworkRef = "art-ref-1";
    NT_VERIFY(m_core->mergeExtensionTrackMetadata({artOnlyPatch}));
    NT_COMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("like"));
    NT_COMPARE(m_core->currentTrack().extensionLikeStatus, std::string("like"));
    NT_VERIFY(m_core->queue().at(0).extensionArtworkRef.empty());

    // 4. Revalidate path (sibling caller of applySourceMetadata) replaces like state on conn-B only.
    rowsSpy.clear();
    updatedSpy.clear();
    backfillSpy.clear();
    resolver.nextLikeStatus = std::string("dislike");
    m_backend->serviceSourceOpenBlocked(0, true);
    NT_COMPARE(m_core->currentTrack().extensionLikeStatus, std::string("dislike"));
    NT_COMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("dislike"));
    NT_COMPARE(m_core->queue().at(2).extensionLikeStatus, std::string("dislike"));
    NT_COMPARE(m_core->queue().at(0).extensionConnectionId, std::string("conn-A"));
    NT_COMPARE(m_core->queue().at(0).extensionLikeStatus, std::string("like"));
    NT_COMPARE(m_core->queue().at(3).extensionConnectionId, std::string());
    NT_COMPARE(m_core->queue().at(3).extensionLikeStatus, std::string("like"));
    NT_COMPARE(rowsSpy.count(), 1);
    NT_COMPARE(updatedSpy.count(), 1);
    NT_COMPARE(backfillSpy.count(), 1);

    // 5. Gapless advance path (sibling caller of applySourceMetadata) also isolates conn-B from conn-A/unpinned.
    resolver.nextLikeStatus = std::string("indifferent");
    m_backend->aboutToNeedNext();
    m_core->prepareNext();
    m_backend->preparedTrackStarted();
    NT_COMPARE(m_core->queueIndex(), 2);
    NT_COMPARE(m_core->currentTrack().extensionConnectionId, std::string("conn-B"));
    NT_COMPARE(m_core->currentTrack().extensionLikeStatus, std::string("indifferent"));
    NT_COMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("indifferent"));
    NT_COMPARE(m_core->queue().at(2).extensionLikeStatus, std::string("indifferent"));
    NT_COMPARE(m_core->queue().at(0).extensionConnectionId, std::string("conn-A"));
    NT_COMPARE(m_core->queue().at(0).extensionLikeStatus, std::string("like"));
    NT_COMPARE(m_core->queue().at(3).extensionConnectionId, std::string());
    NT_COMPARE(m_core->queue().at(3).extensionLikeStatus, std::string("like"));

    // 6. When conn-A is playing, a conn-B merge update must NOT overwrite currentTrack (conn-A).
    resolver.nextLikeStatus = std::string("like");
    m_core->playAt(0);
    NT_COMPARE(m_core->currentTrack().extensionConnectionId, std::string("conn-A"));
    NT_COMPARE(m_core->currentTrack().extensionLikeStatus, std::string("like"));
    updatedSpy.clear();
    Track connBDislike;
    connBDislike.path = sharedPath;
    connBDislike.extensionConnectionId = "conn-B";
    connBDislike.extensionLikeStatus = "dislike";
    NT_VERIFY(m_core->mergeExtensionTrackMetadata({connBDislike}));
    NT_COMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("dislike"));
    NT_COMPARE(m_core->queue().at(2).extensionLikeStatus, std::string("dislike"));
    NT_COMPARE(m_core->queue().at(0).extensionConnectionId, std::string("conn-A"));
    NT_COMPARE(m_core->queue().at(0).extensionLikeStatus, std::string("like"));
    NT_COMPARE(m_core->currentTrack().extensionConnectionId, std::string("conn-A"));
    NT_COMPARE(m_core->currentTrack().extensionLikeStatus, std::string("like"));
    NT_COMPARE(updatedSpy.count(), 0);

    // 7. Resolving an unpinned row carrying an older like with NO like_status (unobserved)
    //    assigns the resolved connection, clears the unscoped like on both currentTrack and the
    //    active queue row, and publishes queueTracksChanged without touching other accounts.
    rowsSpy.clear();
    updatedSpy.clear();
    backfillSpy.clear();
    resolver.nextConnectionId = std::string("conn-B");
    resolver.nextLikeStatus.clear();
    NT_COMPARE(m_core->queue().at(3).extensionConnectionId, std::string());
    NT_COMPARE(m_core->queue().at(3).extensionLikeStatus, std::string("like"));
    m_core->playAt(3);
    NT_COMPARE(m_core->currentTrack().extensionConnectionId, std::string("conn-B"));
    NT_COMPARE(m_core->currentTrack().extensionLikeStatus, std::string());
    NT_COMPARE(m_core->queue().at(3).extensionConnectionId, std::string("conn-B"));
    NT_COMPARE(m_core->queue().at(3).extensionLikeStatus, std::string());
    NT_COMPARE(m_core->queue().at(0).extensionConnectionId, std::string("conn-A"));
    NT_COMPARE(m_core->queue().at(0).extensionLikeStatus, std::string("like"));
    NT_COMPARE(rowsSpy.count(), 1);
    NT_VERIFY(std::ranges::contains(std::get<0>(rowsSpy.at(0)), 3));
    NT_COMPARE(backfillSpy.count(), 0);

    // 8. A pin-only resolve (unpinned row with no prior like and empty metadata) still emits
    //    queueTracksChanged for the pinned row without spuriously triggering metadata backfill.
    m_core->appendTracks({makeRow(std::string(), std::string())});
    const int pinOnlyRow = m_core->queue().size() - 1;
    rowsSpy.clear();
    backfillSpy.clear();
    resolver.nextConnectionId = std::string("conn-B");
    resolver.nextLikeStatus.clear();
    m_core->playAt(pinOnlyRow);
    NT_COMPARE(m_core->currentTrack().extensionConnectionId, std::string("conn-B"));
    NT_COMPARE(m_core->currentTrack().extensionLikeStatus, std::string());
    NT_COMPARE(m_core->queue().at(pinOnlyRow).extensionConnectionId, std::string("conn-B"));
    NT_COMPARE(rowsSpy.count(), 1);
    NT_VERIFY(std::ranges::contains(std::get<0>(rowsSpy.at(0)), pinOnlyRow));
    NT_COMPARE(backfillSpy.count(), 0);

    // 9. Resolving an unpinned row carrying an older like WITH a fresh observation replaces the
    //    like state with the new observation under the resolved connection.
    m_core->appendTracks({makeRow(std::string(), std::string("like"))});
    const int freshPinRow = m_core->queue().size() - 1;
    rowsSpy.clear();
    backfillSpy.clear();
    resolver.nextConnectionId = std::string("conn-B");
    resolver.nextLikeStatus = std::string("dislike");
    m_core->playAt(freshPinRow);
    NT_COMPARE(m_core->currentTrack().extensionConnectionId, std::string("conn-B"));
    NT_COMPARE(m_core->currentTrack().extensionLikeStatus, std::string("dislike"));
    NT_COMPARE(m_core->queue().at(freshPinRow).extensionConnectionId, std::string("conn-B"));
    NT_COMPARE(m_core->queue().at(freshPinRow).extensionLikeStatus, std::string("dislike"));
    NT_COMPARE(rowsSpy.count(), 1);
    NT_VERIFY(std::ranges::contains(std::get<0>(rowsSpy.at(0)), freshPinRow));
    NT_COMPARE(backfillSpy.count(), 1);
}

void PlayerCoreTest::serviceDeferralCancellationAndNoEarlyMutation()
{
    class RouteTestResolver final : public MediaResolver {
    public:
        struct Pending {
            Async::RequestId id;
            Track track;
            Done done;
        };
        std::unordered_map<std::string, ServiceRouteResult> routesByPath;
        std::unordered_map<std::string, std::string> waitByPath;
        std::vector<Pending> pending;
        bool asyncResolve = false;

        std::optional<ServiceRouteResult> trackRoute(
            const Track &track, ServiceRoutingTable::TrackUse = ServiceRoutingTable::TrackUse::Playback) const override
        {
            if (const auto it = routesByPath.find(track.path); it != routesByPath.end())
                return it->second;
            return ServiceRouteResult{ServiceRouteResult::Status::Routed, "ext.demo",
                                      "conn-1", "svc", track.path, {}, {}};
        }
        std::string playbackWaitReason(const Track &track, const ServiceRouteResult &route) const override
        {
            if (route.status == ServiceRouteResult::Status::ConnectionsLoading) return route.message;
            return waitByPath.contains(track.path) ? waitByPath.at(track.path) : std::string();
        }
        Async::RequestId resolve(const Track &track, ResolvePurpose, Done done) override
        {
            const auto id = ++m_next;
            if (asyncResolve) {
                pending.push_back({id, track, std::move(done)});
                return id;
            }
            Async::Result<PlayableSource> res;
            res.request = id;
            res.status = Async::Status::Ok;
            PlayableSource src;
            src.url = "https://example.invalid/" + std::to_string(id);
            src.local = false;
            src.extensionId = "ext.demo";
            src.connectionId = "conn-1";
            src.mediaPath = track.path;
            src.queueOccurrenceId = track.queueOccurrenceId;
            res.value = std::move(src);
            done(std::move(res));
            return id;
        }
        void cancel(Async::RequestId) override {}

    private:
        Async::RequestId m_next = 0;
    };

    RouteTestResolver resolver;
    m_core->setMediaResolver(&resolver);
    const auto clearResolver = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

    const auto makeExt = [](const std::string &item) {
        Track t = makeTrack(MediaRef{"ext.demo", item}.toUri());
        t.title = item;
        return t;
    };
    const ServiceRouteResult loadingRoute{ServiceRouteResult::Status::ConnectionsLoading, "ext.demo",
                                          {}, "svc", {}, {}, "Waiting for accounts to load"};
    const ServiceRouteResult blockedRoute{ServiceRouteResult::Status::AccountNotSignedIn, "ext.demo",
                                          {}, "svc", {}, {}, "Sign in required."};

    // (a) Removing the deferred row cancels m_routeWait and undo does not revive it, so later routing never hijacks playback.
    {
        const Track t0 = makeTrack(std::string("/local-0"));
        const Track t1 = makeExt(std::string("loading-1"));
        resolver.routesByPath[(t1.path)] = loadingRoute;
        m_core->resetQueue({t0, t1}, 0, 1);
        m_core->playAt(1, true, false, true);
        NT_VERIFY(m_core->hasPendingServiceResolution());
        m_core->removeRows({1});
        NT_VERIFY(!m_core->hasPendingServiceResolution());
        NT_VERIFY(m_core->undoQueueEdit());
        NT_VERIFY(!m_core->hasPendingServiceResolution());
        resolver.routesByPath.erase(t1.path);
        m_core->serviceRoutingChanged();
        NT_COMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
        NT_COMPARE(m_core->queueIndex(), 0);
    }

    // (b) A deferred row keeps its wait when an edit moves it, and starts from where it landed.
    {
        const Track t0 = makeTrack(std::string("/local-a"));
        const Track t1 = makeExt(std::string("loading-move"));
        const auto defer = [&](const std::vector<Track> &tracks, int row) {
            resolver.routesByPath[(t1.path)] = loadingRoute;
            m_core->resetQueue(tracks, 0, 1);
            m_core->playAt(row, true, false, true);
            NT_VERIFY(m_core->hasPendingServiceResolution());
            return m_core->queue().at(row).queueOccurrenceId;
        };
        const auto arrive = [&] {
            resolver.routesByPath.erase(t1.path);
            m_core->serviceRoutingChanged();
        };

        auto waiting = defer({t0, t1}, 1);
        m_core->insertTracksAt(0, {makeTrack(std::string("/inserted"))});
        NT_VERIFY(m_core->hasPendingServiceResolution());
        arrive();
        NT_COMPARE(m_core->queueIndex(), 2);
        NT_COMPARE(m_core->currentOccurrenceId(), waiting);
        NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);

        waiting = defer({t0, t1}, 1);
        m_core->moveRows({1}, 0);
        NT_VERIFY(m_core->undoQueueEdit());
        m_core->moveRows({0}, 2);
        arrive();
        NT_COMPARE(m_core->queueIndex(), 0);
        NT_COMPARE(m_core->currentOccurrenceId(), waiting);

        // The same song twice: the wait stays with the occurrence that was asked for.
        waiting = defer({t0, t1, t1}, 2);
        m_core->removeRows({1});
        arrive();
        NT_COMPARE(m_core->queueIndex(), 1);
        NT_COMPARE(m_core->currentOccurrenceId(), waiting);

        // Removing or replacing the deferred row ends the wait.
        defer({t0, t1, t1}, 2);
        m_core->removeRows({2});
        NT_VERIFY(!m_core->hasPendingServiceResolution());
        defer({t0, t1}, 1);
        m_core->clearKeepingCurrent();
        NT_VERIFY(!m_core->hasPendingServiceResolution());
        defer({t0, t1}, 1);
        m_core->resetQueue({t0, t1}, 0, 1);
        NT_VERIFY(!m_core->hasPendingServiceResolution());
        resolver.routesByPath.erase(t1.path);
    }

    // (c) appendAndPlay onto an already-queued blocked row preserves playNextInsertIndex and cursor.
    {
        const Track t0 = makeTrack(std::string("/local-play"));
        const Track t1 = makeExt(std::string("blocked-pn"));
        const Track t2 = makeTrack(std::string("/local-after"));
        resolver.routesByPath[(t1.path)] = blockedRoute;
        m_core->resetQueue({t0, t1, t2}, 0, 2);
        NT_COMPARE(m_core->playNextInsertIndex(), 2);
        nt::SignalSpy blockedSpy(m_core.get()->trackStartBlocked);
        m_core->appendAndPlay(t1);
        NT_COMPARE(blockedSpy.count(), 1);
        NT_COMPARE(m_core->queueIndex(), 0);
        NT_COMPARE(m_core->playNextInsertIndex(), 2);
        resolver.routesByPath.erase(t1.path);
    }

    // (d) previous() under Shuffle onto a blocked row checks route before emitting navigation or popping history.
    {
        const Track t0 = makeExt(std::string("blocked-prev"));
        const Track t1 = makeTrack(std::string("/local-cur"));
        m_core->setShuffleMode(ShuffleMode::Queue);
        m_core->resetQueue({t0, t1}, 0, 1);
        m_core->playAt(0, true, false, true);
        m_core->playAt(1, true, false, true);
        NT_COMPARE(m_core->queueIndex(), 1);
        resolver.routesByPath[(t0.path)] = blockedRoute;
        nt::SignalSpy blockedSpy(m_core.get()->trackStartBlocked);
        nt::SignalSpy navSpy(m_core.get()->aboutToNavigateWithoutRejecting);
        m_core->previous();
        m_core->previous();
        NT_COMPARE(blockedSpy.count(), 2);
        NT_COMPARE(navSpy.count(), 0);
        NT_COMPARE(m_core->queueIndex(), 1);
        resolver.routesByPath.erase(t0.path);
        m_core->setShuffleMode(ShuffleMode::Off);
    }

    // (e) Resumed deferred auto-next goes through applyAutoNext, preserving shuffle history and collapsing play-next.
    {
        const Track t0 = makeTrack(std::string("/shuf-0"));
        const Track t1 = makeExt(std::string("shuf-loading-1"));
        resolver.routesByPath[(t1.path)] = loadingRoute;
        m_core->setShuffleMode(ShuffleMode::Queue);
        m_core->resetQueue({t0, t1}, 0, 2);
        m_core->playAt(0, true, false, false);
        m_core->next();
        NT_VERIFY(m_core->hasPendingServiceResolution());
        NT_COMPARE(m_core->queueIndex(), 0);
        resolver.routesByPath.erase(t1.path);
        m_core->serviceRoutingChanged();
        NT_COMPARE(m_core->queueIndex(), 1);
        NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
        m_core->previous();
        NT_COMPARE(m_core->queueIndex(), 0);
        m_core->setShuffleMode(ShuffleMode::Off);
    }

    // (e2) Next, Previous and shuffled navigation that had to wait keep a pause given meanwhile.
    {
        const Track local = makeTrack(std::string("/pause-local"));
        const Track ext = makeExt(std::string("pause-wait"));
        const auto expectPausedStart = [&](const std::vector<Track> &tracks, int from, int target, auto navigate) {
            resolver.routesByPath.erase(ext.path);
            m_core->resetQueue(tracks, from, from + 1);
            m_core->playAt(from, true, false, false);
            resolver.routesByPath[(ext.path)] = loadingRoute;
            navigate();
            NT_VERIFY(m_core->hasPendingServiceResolution());
            m_core->pause();
            const auto played = m_backend->playedUrls.size();
            const auto loaded = m_backend->loadedPausedUrls.size();
            resolver.routesByPath.erase(ext.path);
            m_core->serviceRoutingChanged();
            NT_COMPARE(m_core->queueIndex(), target);
            NT_COMPARE(m_backend->playedUrls.size(), played);
            NT_COMPARE(m_backend->loadedPausedUrls.size(), loaded + 1);
            NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
        };
        expectPausedStart({local, ext}, 0, 1, [this] { m_core->next(); });
        expectPausedStart({ext, local}, 1, 0, [this] { m_core->previous(); });
        m_core->setRepeatMode(RepeatMode::All);
        expectPausedStart({local, ext}, 0, 1, [this] { m_core->next(); });
        m_core->setRepeatMode(RepeatMode::Off);
        m_core->setShuffleMode(ShuffleMode::Queue);
        expectPausedStart({local, ext}, 0, 1, [this] { m_core->next(); });
        expectPausedStart({ext, local}, 0, 0, [&] {
            m_core->playAt(1, true, false, true);
            m_core->previous();
        });
        m_core->setShuffleMode(ShuffleMode::Off);
    }

    // (f) Injected async resolve failure on route block (needs_sign_in) stops with trackStartBlocked,
    //     does not record resolve_failed, and does not cascade-skip.
    {
        resolver.asyncResolve = true;
        resolver.pending.clear();
        const Track seed = makeTrack(std::string("/seed"));
        const Track pick1 = makeExt(std::string("radio-1"));
        const Track pick2 = makeTrack(std::string("/radio-fallback-2"));
        int radioCalls = 0;
        m_core->resetQueue({seed}, 0, 1);
        m_core->setRadioProvider(
            [&](int, const std::unordered_set<std::string> &exclude) {
                ++radioCalls;
                if (!exclude.contains(pick1.path)) return std::vector<Track>{pick1};
                if (!exclude.contains(pick2.path)) return std::vector<Track>{pick2};
                return std::vector<Track>{};
            });
        m_core->setRadioActive(true);
        std::vector<PlaybackSessionEvent> events;
        m_core->playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) {
            events.push_back(ev);
        });
        nt::SignalSpy blockedSpy(m_core.get()->trackStartBlocked);
        nt::SignalSpy skippedSpy(m_core.get()->trackStartSkipped);
        m_core->playAt(0, true, false, false);
        m_core->next();
        NT_COMPARE(resolver.pending.size(), 1);
        const int callsBeforeFail = radioCalls;

        resolver.routesByPath[(pick1.path)] = blockedRoute;
        auto req = std::move(resolver.pending.front());
        resolver.pending.clear();
        Async::Result<PlayableSource> fail;
        fail.request = req.id;
        fail.status = Async::Status::Failed;
        fail.error = {"needs_sign_in", "Sign in required."};
        req.done(std::move(fail));

        NT_COMPARE(blockedSpy.count(), 1);
        NT_COMPARE(skippedSpy.count(), 0);
        NT_COMPARE(radioCalls, callsBeforeFail);
        NT_COMPARE(m_core->queue().size(), std::size_t(1));
        NT_COMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
        const bool anyResolveFailed = std::ranges::any_of(events, [](const PlaybackSessionEvent &ev) {
            return ev.endReason == PlaybackSessionEvent::EndReason::ResolveFailed;
        });
        NT_VERIFY(!anyResolveFailed);
        m_core->setRadioActive(false);
        m_core->setRadioProvider({});
    }
}

void PlayerCoreTest::publicListingDuplicateMetadataAndArtworkPreservation()
{
    class PublicRouteResolver final : public MediaResolver {
    public:
        std::string nextTitle;
        std::int64_t nextDurationMs = 0;
        std::string nextDate;
        std::string nextLikeStatus;
        std::string nextIsrc;
        std::string nextArtRef;

        std::optional<ServiceRouteResult> trackRoute(
            const Track &track, ServiceRoutingTable::TrackUse = ServiceRoutingTable::TrackUse::Playback) const override
        {
            if (track.extensionListing && !track.extensionListing->accountScoped) {
                return ServiceRouteResult{
                    ServiceRouteResult::Status::Routed,
                    "ext.pub",
                    {}, // Public listings carry no account pin in route.connectionId.
                    track.extensionListing->service,
                    MediaRef{"ext.pub", track.extensionListing->key}.toUri(),
                    {},
                    {},
                };
            }
            return ServiceRouteResult{ServiceRouteResult::Status::Routed, "ext.pub",
                                      track.extensionConnectionId, "svc", track.path, {}, {}};
        }
        Async::RequestId resolve(const Track &track, ResolvePurpose, Done done) override
        {
            Async::Result<PlayableSource> res;
            res.status = Async::Status::Ok;
            PlayableSource src;
            src.url = "https://example.invalid/pub";
            src.local = false;
            src.extensionId = "ext.pub";
            src.connectionId = "conn-A"; // Active connection on a connected extension.
            src.mediaPath = MediaRef{"ext.pub", "shared-key"}.toUri();
            src.queueOccurrenceId = track.queueOccurrenceId;
            src.artwork.ref = nextArtRef;
            src.metadata.title = nextTitle;
            src.metadata.durationMs = nextDurationMs;
            src.metadata.date = nextDate;
            src.metadata.likeStatus = nextLikeStatus;
            src.metadata.isrc = nextIsrc;
            res.value = std::move(src);
            done(std::move(res));
            return 1;
        }
        void cancel(Async::RequestId) override {}
    };

    PublicRouteResolver resolver;
    m_core->setMediaResolver(&resolver);
    const auto clearResolver = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

    const TrackListingIdentity pubIdentity{
        .service = "svc",
        .key = "shared-key",
        .ownerExtension = {},
        .ownerAccount = {},
        .instance = {},
        .accountScoped = false,
    };

    Track row0;
    row0.path = MediaRef{"ext.pub", "shared-key"}.toUri();
    row0.extensionListing = pubIdentity;
    row0.extensionArtworkRef = "shared";

    Track row1;
    row1.path = "queue-occurrence:hintless-dup";
    row1.extensionListing = pubIdentity;

    m_core->resetQueue({row0, row1}, 0, 1);
    resolver.nextTitle = std::string("Resolved Display Title");
    resolver.nextDurationMs = 195000;
    resolver.nextDate = std::string("2026-05-01");
    resolver.nextLikeStatus = std::string("like");
    resolver.nextIsrc = std::string("USRC17607839");
    resolver.nextArtRef = std::string("green");
    m_core->playAt(0, true, false, false);

    // Playing public row 0 keeps its existing queue artwork hint ("shared"), stays unpinned,
    // rejects account-authenticated date/like/ISRC/artwork, and marks display-only title/duration
    // with account provenance so caches, enrichment, and public admission ignore them.
    NT_COMPARE(m_core->queue().at(0).title, std::string("Resolved Display Title"));
    NT_COMPARE(m_core->queue().at(0).durationMs, std::int64_t{195000});
    NT_COMPARE(m_core->queue().at(0).extensionAccountDisplayMask,
             std::uint32_t{Track::AccountDisplayTitle | Track::AccountDisplayDuration});
    NT_VERIFY(m_core->queue().at(0).date.empty());
    NT_VERIFY(m_core->queue().at(0).extensionLikeStatus.empty());
    NT_VERIFY(m_core->queue().at(0).isrc.empty());
    NT_COMPARE(m_core->queue().at(0).extensionArtworkRef, std::string("shared"));
    NT_VERIFY(m_core->queue().at(0).extensionConnectionId.empty());

    // Duplicate public sibling row 1 receives no fields from an account-authenticated reply and stays unpinned.
    NT_VERIFY(m_core->queue().at(1).title.empty());
    NT_COMPARE(m_core->queue().at(1).durationMs, std::int64_t{0});
    NT_VERIFY(!m_core->queue().at(1).hasAccountDisplayMetadata());
    NT_VERIFY(m_core->queue().at(1).date.empty());
    NT_VERIFY(m_core->queue().at(1).extensionLikeStatus.empty());
    NT_VERIFY(m_core->queue().at(1).isrc.empty());
    NT_VERIFY(m_core->queue().at(1).extensionArtworkRef.empty());
    NT_VERIFY(m_core->queue().at(1).extensionConnectionId.empty());
}

void PlayerCoreTest::mediaResolveProvisionalArtworkNeverOverwritesRealCover()
{
    struct ProvisionalArtResolver final : MediaResolver {
        MediaArtworkRef nextArtwork;
        std::string nextConnectionId = std::string("conn-A");

        std::optional<ServiceRouteResult> trackRoute(
            const Track &track, ServiceRoutingTable::TrackUse = ServiceRoutingTable::TrackUse::Playback) const override
        {
            if (!track.path.starts_with("muzaiten-ext:")) return std::nullopt;
            return ServiceRouteResult{ServiceRouteResult::Status::Routed, "ext.ytm",
                                      track.extensionConnectionId, "ytm", track.path, {}, {}};
        }
        Async::RequestId resolve(const Track &track, ResolvePurpose, Done done) override
        {
            Async::Result<PlayableSource> res;
            res.status = Async::Status::Ok;
            PlayableSource src;
            src.url = "https://example.invalid/stream";
            src.local = false;
            src.extensionId = "ext.ytm";
            src.connectionId = nextConnectionId;
            src.mediaPath = track.path;
            src.queueOccurrenceId = track.queueOccurrenceId;
            src.artwork = nextArtwork;
            res.value = std::move(src);
            done(std::move(res));
            return 1;
        }
        void cancel(Async::RequestId) override {}
    };

    ProvisionalArtResolver resolver;
    m_core->setMediaResolver(&resolver);
    const auto clearResolver = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

    const std::string uriReal = MediaRef{"ext.ytm", "vid-real"}.toUri();
    const std::string uriProv = MediaRef{"ext.ytm", "vid-prov"}.toUri();
    const std::string uriEmpty = MediaRef{"ext.ytm", "vid-empty"}.toUri();

    Track rowReal0;
    rowReal0.path = uriReal;
    rowReal0.title = "Real Track";
    rowReal0.extensionConnectionId = "conn-A";
    rowReal0.extensionArtworkRef = "art-real-lh3";
    rowReal0.extensionArtworkProvisional = false;

    Track rowRealSibling = rowReal0;

    Track rowProv;
    rowProv.path = uriProv;
    rowProv.title = "Provisional Track";
    rowProv.extensionConnectionId = "conn-A";
    rowProv.extensionArtworkRef = "art-hqdefault";
    rowProv.extensionArtworkProvisional = true;

    Track rowEmpty;
    rowEmpty.path = uriEmpty;
    rowEmpty.title = "Empty Art Track";
    rowEmpty.extensionConnectionId = "conn-A";

    m_core->resetQueue({rowReal0, rowRealSibling, rowProv, rowEmpty}, 0, 1);

    // 1. Provisional media.resolve fallback must never overwrite a real stored cover on
    //    either the playing row or its same-owner queue sibling.
    resolver.nextArtwork = MediaArtworkRef{"art-hqdefault", {}, 480, 360, {}, /*provisional=*/true};
    m_core->playAt(0, true, false, false);
    NT_COMPARE(m_core->currentTrack().extensionArtworkRef, std::string("art-real-lh3"));
    NT_COMPARE(m_core->currentTrack().extensionArtworkProvisional, false);
    NT_COMPARE(m_core->queue().at(0).extensionArtworkRef, std::string("art-real-lh3"));
    NT_COMPARE(m_core->queue().at(0).extensionArtworkProvisional, false);
    NT_COMPARE(m_core->queue().at(1).extensionArtworkRef, std::string("art-real-lh3"));
    NT_COMPARE(m_core->queue().at(1).extensionArtworkProvisional, false);

    // 2. Even a non-provisional unverified media.resolve thumbnail must not displace a stored
    //    real catalogue cover (media.resolve uses incomingIsFresherLive=false).
    resolver.nextArtwork = MediaArtworkRef{"art-video-frame", {}, 1280, 720, {}, /*provisional=*/false};
    m_core->playAt(1, true, false, false);
    NT_COMPARE(m_core->currentTrack().extensionArtworkRef, std::string("art-real-lh3"));
    NT_COMPARE(m_core->currentTrack().extensionArtworkProvisional, false);
    NT_COMPARE(m_core->queue().at(0).extensionArtworkRef, std::string("art-real-lh3"));
    NT_COMPARE(m_core->queue().at(1).extensionArtworkRef, std::string("art-real-lh3"));

    // 3. Re-applying the same provisional ref via media.resolve preserves provisional=true.
    resolver.nextArtwork = MediaArtworkRef{"art-hqdefault", {}, 480, 360, {}, /*provisional=*/true};
    m_core->playAt(2, true, false, false);
    NT_COMPARE(m_core->currentTrack().extensionArtworkRef, std::string("art-hqdefault"));
    NT_COMPARE(m_core->currentTrack().extensionArtworkProvisional, true);
    NT_COMPARE(m_core->queue().at(2).extensionArtworkRef, std::string("art-hqdefault"));
    NT_COMPARE(m_core->queue().at(2).extensionArtworkProvisional, true);

    // 4. A non-provisional media.resolve cover upgrades a stored provisional fallback.
    resolver.nextArtwork = MediaArtworkRef{"art-real-upgrade", {}, 544, 544, {}, /*provisional=*/false};
    m_core->playAt(2, true, false, false);
    NT_COMPARE(m_core->currentTrack().extensionArtworkRef, std::string("art-real-upgrade"));
    NT_COMPARE(m_core->currentTrack().extensionArtworkProvisional, false);
    NT_COMPARE(m_core->queue().at(2).extensionArtworkRef, std::string("art-real-upgrade"));
    NT_COMPARE(m_core->queue().at(2).extensionArtworkProvisional, false);

    // 5. An empty stored ref accepts a provisional fallback and marks it provisional=true.
    resolver.nextArtwork = MediaArtworkRef{"art-hqdefault-empty", {}, 480, 360, {}, /*provisional=*/true};
    m_core->playAt(3, true, false, false);
    NT_COMPARE(m_core->currentTrack().extensionArtworkRef, std::string("art-hqdefault-empty"));
    NT_COMPARE(m_core->currentTrack().extensionArtworkProvisional, true);
    NT_COMPARE(m_core->queue().at(3).extensionArtworkRef, std::string("art-hqdefault-empty"));
    NT_COMPARE(m_core->queue().at(3).extensionArtworkProvisional, true);
}

void PlayerCoreTest::artworkMetadataPreservesOwnerAndVersion()
{
    Track account;
    account.path = MediaRef{"ext.test", "song"}.toUri();
    account.extensionConnectionId = "a";
    account.extensionArtworkRef = "shared";
    account.extensionArtworkWidth = 1200;
    account.extensionAlbumKey = "edition-a";
    Track other = account;
    other.extensionConnectionId = "b";
    other.extensionArtworkRef.clear();
    Track pub;
    pub.path = account.path;
    pub.extensionListing = TrackListingIdentity{"test", "song", {}, {}, {}, false};
    pub.extensionArtworkRef = account.extensionArtworkRef;
    pub.extensionArtworkSha256 = std::string(64, 'd');
    pub.extensionArtworkWidth = 256;
    m_core->resetQueue({account, other, pub});
    NT_VERIFY(m_core->mergeExtensionTrackMetadata({pub}));
    NT_VERIFY(m_core->queue().at(0).extensionArtworkSha256.empty());
    NT_COMPARE(m_core->queue().at(0).extensionArtworkWidth, 1200);
    NT_COMPARE(m_core->queue().at(1).extensionArtworkSha256, pub.extensionArtworkSha256);

    Track changed = account;
    changed.extensionArtworkSha256 = std::string(64, 'a');
    NT_VERIFY(m_core->mergeExtensionTrackMetadata({changed}));
    changed.extensionArtworkSha256 = std::string(64, 'b');
    NT_VERIFY(m_core->mergeExtensionTrackMetadata({changed}));
    NT_COMPARE(m_core->queue().at(0).extensionArtworkSha256, changed.extensionArtworkSha256);
    changed.extensionArtworkWidth = 256;
    changed.extensionArtworkSha256 = std::string(64, 'c');
    NT_VERIFY(!m_core->mergeExtensionTrackMetadata({changed}));
    NT_COMPARE(m_core->queue().at(0).extensionArtworkSha256, std::string(64, 'b'));
    changed.extensionArtworkRef = "other-release";
    changed.extensionAlbumKey = "edition-b";
    NT_VERIFY(!m_core->mergeExtensionTrackMetadata({changed}));
    NT_COMPARE(m_core->queue().at(0).extensionArtworkRef, account.extensionArtworkRef);

    pub.extensionArtworkRefDead = true;
    NT_VERIFY(m_core->mergeExtensionTrackMetadata({pub}));
    NT_VERIFY(!m_core->queue().at(0).extensionArtworkRefDead);
    NT_VERIFY(m_core->queue().at(1).extensionArtworkRefDead);
    NT_VERIFY(m_core->queue().at(2).extensionArtworkRefDead);
    NT_VERIFY(m_core->queue().at(2).extensionArtworkSha256.empty());
}

void PlayerCoreTest::artworkConfidenceChangeDropsOldBytes()
{
    Track t;
    t.path = MediaRef{"ext.test", "song"}.toUri();
    t.extensionConnectionId = "a";
    t.extensionArtworkRef = "reused";
    t.extensionArtworkSha256 = std::string(64, 'a');
    t.extensionArtworkWidth = 320;
    t.extensionArtworkProvisional = true;
    m_core->resetQueue({t});
    t.extensionArtworkProvisional = false;
    t.extensionArtworkWidth = 0;
    t.extensionArtworkSha256.clear();
    NT_VERIFY(m_core->mergeExtensionTrackMetadata({t}));
    const auto &row = m_core->queue().front();
    NT_VERIFY(!row.extensionArtworkProvisional);
    NT_VERIFY(row.extensionArtworkSha256.empty());
    NT_COMPARE(row.extensionArtworkWidth, 0);
}

void PlayerCoreTest::artworkCompletionMatchesOnlyProvenAccountAndRequestedRef()
{
    using enum ExtensionArtworkUpdate::Kind;
    struct Resolver final : MediaResolver {
        std::shared_ptr<const ServiceRoutingTable> table;
        std::shared_ptr<const ServiceRoutingTable> serviceRouting() const override { return table; }
        Async::RequestId resolve(const Track &, ResolvePurpose, Done) override { return 0; }
        void cancel(Async::RequestId) override {}
    } resolver;
    ExtensionRouteEntry ext;
    ext.id = "ext.test";
    ext.valid = ext.enabled = ext.usesConnections = true;
    ext.services = {"service"};
    ext.activeConnectionId = "new-a";
    ext.activeAccountId = "account-a";
    ext.activeAccountConnectionIds = {"old-a", ext.activeConnectionId};
    ext.accountPinsByConnection = {{"old-a", ext.activeAccountId}, {"b", "account-b"}};
    resolver.table = ServiceRoutingTable::build({ext});
    m_core->setMediaResolver(&resolver);
    const auto clearResolver = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

    Track old;
    old.path = MediaRef{ext.id, "song"}.toUri();
    old.extensionConnectionId = "old-a";
    old.extensionArtworkRef = "shared";
    old.extensionAlbumKey = "release";
    Track active = old;
    active.extensionConnectionId = ext.activeConnectionId;
    Track other = old;
    other.extensionConnectionId = "b";
    Track unpinned = old;
    unpinned.extensionConnectionId.clear();
    Track pub = old;
    pub.extensionListing = TrackListingIdentity{"service", "song", {}, {}, {}, false};
    Track sibling = old;
    sibling.path = MediaRef{ext.id, "different-track"}.toUri();
    Track rotated = old;
    rotated.extensionArtworkRef = "already-newer";
    Track edition = old;
    edition.extensionAlbumKey = "other-release";
    m_core->resetQueue({old, active, other, unpinned, pub, sibling, rotated, edition}, 0);
    m_core->presentTrack(old);
    const ExtensionTrackOwnerKey owner{old.path, ExtensionCatalogue::ObservationScope::Account,
                                        ext.id, ext.activeConnectionId};
    const std::string digest(64, 'a');
    nt::SignalSpy rows(m_core.get()->queueTracksChanged);
    NT_VERIFY(m_core->updateExtensionArtwork(owner, {Digest, old.extensionArtworkRef, {}, digest, false, old.extensionAlbumKey}));
    NT_VERIFY(m_core->queue().at(7).extensionArtworkSha256.empty());
    NT_COMPARE(rows.count(), 1);
    NT_COMPARE(m_core->currentTrack().extensionArtworkSha256, digest);
    for (int i = 0; i < 7; ++i)
        NT_COMPARE(m_core->queue().at(i).extensionArtworkSha256, i < 2 ? digest : std::string{});
    NT_VERIFY(!m_core->updateExtensionArtwork(owner, {Digest, old.extensionArtworkRef, {}, std::string(64, 'b'), false, old.extensionAlbumKey}));
    NT_VERIFY(!m_core->updateExtensionArtwork(owner, {Heal, old.extensionArtworkRef, "temporary", {}, true}));
    NT_VERIFY(m_core->updateExtensionArtwork(owner, {Heal, old.extensionArtworkRef, "new", {}, false, old.extensionAlbumKey}));
    NT_COMPARE(m_core->queue().at(7).extensionArtworkRef, old.extensionArtworkRef);
    NT_VERIFY(!m_core->updateExtensionArtwork(owner, {Dead, old.extensionArtworkRef, {}, {}, false, old.extensionAlbumKey}));
    NT_VERIFY(!m_core->updateExtensionArtwork(owner, {Heal, old.extensionArtworkRef, "late", {}, false, old.extensionAlbumKey}));
    NT_COMPARE(m_core->currentTrack().extensionArtworkRef, std::string("new"));
    NT_COMPARE(m_core->queue().front().extensionConnectionId, old.extensionConnectionId);
    NT_COMPARE(m_core->queue().at(6).extensionArtworkRef, rotated.extensionArtworkRef);
    for (int i = 2; i <= 5; ++i) NT_COMPARE(m_core->queue().at(i).extensionArtworkRef, old.extensionArtworkRef);

    const ExtensionTrackOwnerKey publicOwner{old.path, ExtensionCatalogue::ObservationScope::Public, ext.id, {}};
    NT_VERIFY(m_core->updateExtensionArtwork(publicOwner, {Dead, old.extensionArtworkRef, {}, {}, false, old.extensionAlbumKey}));
    for (int i = 0; i < 7; ++i) NT_COMPARE(m_core->queue().at(i).extensionArtworkRefDead, i == 4);
    NT_VERIFY(m_core->updateExtensionArtwork(owner, {Dead, "new", {}, {}}));
    NT_VERIFY(!m_core->updateExtensionArtwork(owner, {Digest, "new", {}, digest}));
    NT_VERIFY(m_core->updateExtensionArtwork(owner, {Heal, "new", "new", {}, true}));
    NT_VERIFY(m_core->currentTrack().extensionArtworkProvisional);
    NT_VERIFY(m_core->currentTrack().extensionArtworkSha256.empty());
}

void PlayerCoreTest::insertContinuationTracksPreservesPlaybackPlayNextAndUndo()
{
    m_core->resetQueue(makeTracks({"/p1", "/p2", "/x", "/y"}), 0);
    m_core->playAt(1);
    m_core->playTracksNext(makeTracks({"/detour"}));
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->playNextInsertIndex(), 3);
    const std::string playingOcc = m_core->currentOccurrenceId();

    nt::SignalSpy idxSpy(m_core.get()->currentIndexChanged);
    nt::SignalSpy trackSpy(m_core.get()->currentTrackChanged);
    nt::SignalSpy recoSpy(m_core.get()->recommendationsAdded);
    nt::SignalSpy addSpy(m_core.get()->aboutToAddTracks);
    const int undoBefore = m_core->undoDepthForActor(PlayerCore::defaultActorId());

    // Inserting at playNextInsertIndex places continuation AFTER Play Next without absorbing it.
    const std::vector<std::string> page2Ids = m_core->insertContinuationTracksAt(3, makeTracks({"/p3", "/p4"}));
    NT_COMPARE(page2Ids.size(), std::size_t(2));
    NT_COMPARE(m_core->queue().size(), std::size_t(7));
    NT_COMPARE(m_core->queue().at(2).path, std::string("/detour"));
    NT_COMPARE(m_core->queue().at(3).path, std::string("/p3"));
    NT_COMPARE(m_core->queue().at(4).path, std::string("/p4"));
    NT_COMPARE(m_core->queue().at(5).path, std::string("/x"));
    NT_COMPARE(m_core->queue().at(6).path, std::string("/y"));
    NT_COMPARE(m_core->queue().at(3).queueOccurrenceId, page2Ids.at(0));
    NT_COMPARE(m_core->queue().at(4).queueOccurrenceId, page2Ids.at(1));
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->currentOccurrenceId(), playingOcc);
    NT_COMPARE(m_core->playNextInsertIndex(), 3);
    NT_COMPARE(idxSpy.count(), 0);
    NT_COMPARE(trackSpy.count(), 0);
    NT_COMPARE(recoSpy.count(), 0);
    NT_COMPARE(addSpy.count(), 0);
    NT_COMPARE(m_core->undoDepthForActor(PlayerCore::defaultActorId()), undoBefore);

    // Undoing the prior manual Play Next removes only /detour, never the continuation rows.
    NT_VERIFY(m_core->undoQueueEdit());
    NT_COMPARE(m_core->queue().size(), std::size_t(6));
    NT_COMPARE(m_core->queue().at(2).path, std::string("/p3"));
    NT_COMPARE(m_core->queue().at(3).path, std::string("/p4"));
    NT_COMPARE(m_core->queue().at(4).path, std::string("/x"));

    // Inserting before the actively playing row shifts both currentIndex and playNextInsertIndex cleanly.
    m_core->playAt(4); // play /x
    m_core->playTracksNext(makeTracks({"/after-x"})); // at index 5, playNextInsertIndex = 6
    const std::string xOcc = m_core->currentOccurrenceId();
    NT_COMPARE(m_core->queueIndex(), 4);
    NT_COMPARE(m_core->playNextInsertIndex(), 6);
    idxSpy.clear();
    trackSpy.clear();
    const std::vector<std::string> page3Ids = m_core->insertContinuationTracksAt(4, makeTracks({"/p5"}));
    NT_COMPARE(page3Ids.size(), std::size_t(1));
    NT_COMPARE(m_core->queue().at(4).path, std::string("/p5"));
    NT_COMPARE(m_core->queueIndex(), 5);
    NT_COMPARE(m_core->currentOccurrenceId(), xOcc);
    NT_COMPARE(m_core->playNextInsertIndex(), 7);
    NT_COMPARE(m_core->queue().at(6).path, std::string("/after-x"));
    NT_COMPARE(idxSpy.count(), 0);
    NT_COMPARE(trackSpy.count(), 0);
}

void PlayerCoreTest::brokenLocalSongIsPassedOver()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    // A broken song is not repeated either.
    m_core->setRepeatMode(RepeatMode::One);
    nt::SignalSpy skipped(m_core->trackStartSkipped);
    m_core->playAt(0);
    m_backend->failWith("decode_error");
    // Observers of the failure see it before anything else starts.
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->playbackErrorCode(), std::string("decode_error"));
    NT_TRY_COMPARE_WITH_TIMEOUT(m_core->currentTrack().path, std::string("/b"), 1000);
    NT_COMPARE(skipped.count(), std::size_t(1));
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(m_core->playbackErrorCode(), std::string());

    // The last song has nothing after it, so playback ends.
    m_core->playAt(2);
    m_backend->failWith("source_open_failed");
    NT_TRY_COMPARE_WITH_TIMEOUT(m_backend->state(), PlaybackBackend::State::Stopped, 1000);
    NT_COMPARE(skipped.count(), std::size_t(2));

    // A newer choice by the listener wins over the pending skip.
    m_core->setRepeatMode(RepeatMode::Off);
    m_core->playAt(0);
    m_backend->failWith("decode_error");
    m_core->playAt(2);
    nt::wait(30);
    NT_COMPARE(m_core->queueIndex(), 2);
    NT_COMPARE(skipped.count(), std::size_t(2));
}

void PlayerCoreTest::brokenSongsThatSoundedDoNotAddUp()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d", "/e", "/f", "/g", "/h", "/i", "/j"}));
    m_core->playAt(0);
    // Each song is heard and then breaks off, so the folder can be read.
    for (int row = 0; row < 9; ++row) {
        m_backend->failWith("decode_error");
        NT_TRY_COMPARE_WITH_TIMEOUT(m_core->queueIndex(), row + 1, 1000);
    }
}

void PlayerCoreTest::brokenShortQueueStopsAfterOneRound()
{
    m_backend->startsWithoutSound = true;
    m_core->setRepeatMode(RepeatMode::All);
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(0);
    const std::size_t before = m_backend->playedUrls.size();
    for (int row = 0; row < 2; ++row) {
        m_backend->failWith("decode_error");
        NT_TRY_COMPARE_WITH_TIMEOUT(m_core->queueIndex(), row + 1, 1000);
    }
    m_backend->failWith("decode_error");
    nt::wait(30);
    NT_COMPARE(m_core->queueIndex(), 2);
    NT_COMPARE(m_backend->playedUrls.size(), before + 2);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Error);
}

void PlayerCoreTest::brokenSongsInARowStopOnTheError()
{
    m_backend->startsWithoutSound = true;
    m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d", "/e", "/f", "/g", "/h", "/i", "/j"}));
    m_core->playAt(0);
    for (int row = 0; row < 3; ++row) {
        m_backend->failWith("decode_error");
        NT_TRY_COMPARE_WITH_TIMEOUT(m_core->queueIndex(), row + 1, 1000);
    }
    // One song that plays to its end starts the count again.
    m_backend->finished();
    NT_COMPARE(m_core->queueIndex(), 4);
    for (int row = 4; row < 9; ++row) {
        m_backend->failWith("decode_error");
        NT_TRY_COMPARE_WITH_TIMEOUT(m_core->queueIndex(), row + 1, 1000);
    }
    m_core->setRepeatMode(RepeatMode::All);
    m_backend->failWith("decode_error");
    nt::wait(30);
    NT_COMPARE(m_core->queueIndex(), 9);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Error);
    NT_COMPARE(m_core->playbackErrorCode(), std::string("decode_error"));
}

void PlayerCoreTest::failuresThatAreNotTheSongStayOnTheError()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    const auto staysPut = [&] {
        nt::wait(30);
        return m_core->queueIndex() == 0 && m_backend->state() == PlaybackBackend::State::Error;
    };
    m_core->playAt(0);
    m_backend->failWith("decode_error", PlaybackBackend::OutputFailure::Busy);
    NT_VERIFY(staysPut());
    m_core->playAt(0);
    m_backend->failWith("playback_error");
    NT_VERIFY(staysPut());
    // A song restored silently, or paused by the listener, starts nothing.
    m_core->playAt(0, true, /*startPaused=*/true);
    m_backend->failWith("decode_error");
    NT_VERIFY(staysPut());
    m_core->playAt(0);
    m_core->pause();
    m_backend->failWith("decode_error");
    NT_VERIFY(staysPut());
}

void PlayerCoreTest::appendAndPlayHonorsExplicitInsertRow()
{
    m_core->resetQueue(makeTracks({"/seed", "/gen1", "/gen2"}), 0);
    m_core->playAt(0);

    // Explicit insertRow places a new song before trailing generated recommendations and plays it immediately.
    m_core->appendAndPlay(makeTrack(std::string("/manual")), PlayerCore::defaultActorId(), 1);
    NT_COMPARE(m_core->queue().size(), std::size_t(4));
    NT_COMPARE(m_core->queue().at(1).path, std::string("/manual"));
    NT_COMPARE(m_core->queue().at(2).path, std::string("/gen1"));
    NT_COMPARE(m_core->queue().at(3).path, std::string("/gen2"));
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->currentTrack().path, std::string("/manual"));

    // An already-queued track still jumps to the existing row without duplicating.
    m_core->appendAndPlay(makeTrack(std::string("/seed")), PlayerCore::defaultActorId(), 1);
    NT_COMPARE(m_core->queue().size(), std::size_t(4));
    NT_COMPARE(m_core->queueIndex(), 0);
}

void PlayerCoreTest::stopAfterStageDefersDurableStartUntilPlay()
{
    class ReportingResolver final : public MediaResolver {
    public:
        std::vector<PlaybackSessionEvent> admittedEvents;

        Async::RequestId resolve(const Track &track, ResolvePurpose, Done done) override
        {
            Async::Result<PlayableSource> res;
            res.status = Async::Status::Ok;
            PlayableSource src;
            src.url = "https://example.invalid/staged-stream";
            src.local = false;
            src.extensionId = "ext.report";
            src.mediaPath = track.path;
            src.queueOccurrenceId = track.queueOccurrenceId;
            res.value = std::move(src);
            done(std::move(res));
            return ++m_nextId;
        }
        void cancel(Async::RequestId) override {}
        bool requiresPlaybackAdmission(const Track &) const override { return true; }
        void admitPlayback(const PlaybackSessionEvent &event, AdmissionDone done) override
        {
            admittedEvents.push_back(event);
            done(true, {});
        }

    private:
        Async::RequestId m_nextId = 0;
    };

    ReportingResolver resolver;
    m_core->setMediaResolver(&resolver);
    const auto clearResolver = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

    std::vector<PlaybackSessionEvent> sessionEvents;
    m_core->playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) {
        sessionEvents.push_back(ev);
    });
    const auto startedCount = [&] {
        return std::ranges::count_if(sessionEvents, [](const PlaybackSessionEvent &ev) {
            return ev.kind == PlaybackSessionEvent::Kind::Started;
        });
    };

    const std::string extUri = MediaRef{"ext.report", "staged-next"}.toUri();

    // Staging onto an extension row on stop-after defers durable start until Play.
    m_core->resetQueue({makeTrack(std::string("/a")), makeTrack(extUri)});
    m_core->playAt(0);
    sessionEvents.clear();
    resolver.admittedEvents.clear();

    m_core->armStopAfterCompletions(1);
    m_backend->finished();

    NT_COMPARE(m_core->currentTrack().path, extUri);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    NT_COMPARE(resolver.admittedEvents.size(), 0);
    NT_COMPARE(startedCount(), 0);
    NT_VERIFY(m_core->currentPlaybackSessionId().empty());

    // Pressing Play commits exactly one durable started event and resumes playback.
    m_core->play();
    NT_COMPARE(resolver.admittedEvents.size(), 1);
    NT_COMPARE(resolver.admittedEvents.front().kind, PlaybackSessionEvent::Kind::Started);
    NT_COMPARE(startedCount(), 1);
    NT_VERIFY(!m_core->currentPlaybackSessionId().empty());
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);

    // A staged row that is stopped without ever playing yields no started and no session.
    m_core->stop();
    sessionEvents.clear();
    resolver.admittedEvents.clear();
    m_core->resetQueue({makeTrack(std::string("/a")), makeTrack(extUri)});
    m_core->playAt(0);
    m_core->armStopAfterCompletions(1);
    m_backend->finished();
    m_core->stop();

    NT_COMPARE(resolver.admittedEvents.size(), 0);
    NT_COMPARE(sessionEvents.size(), 0);
    NT_VERIFY(m_core->currentPlaybackSessionId().empty());
}

void PlayerCoreTest::pausedRowRemovalDefersDurableStartUntilPlay()
{
    class ReportingResolver final : public MediaResolver {
    public:
        std::vector<PlaybackSessionEvent> admittedEvents;

        Async::RequestId resolve(const Track &track, ResolvePurpose, Done done) override
        {
            Async::Result<PlayableSource> res;
            res.status = Async::Status::Ok;
            PlayableSource src;
            src.url = "https://example.invalid/paused-replacement";
            src.local = false;
            src.extensionId = "ext.report";
            src.mediaPath = track.path;
            src.queueOccurrenceId = track.queueOccurrenceId;
            res.value = std::move(src);
            done(std::move(res));
            return ++m_nextId;
        }
        void cancel(Async::RequestId) override {}
        bool requiresPlaybackAdmission(const Track &) const override { return true; }
        void admitPlayback(const PlaybackSessionEvent &event, AdmissionDone done) override
        {
            admittedEvents.push_back(event);
            done(true, {});
        }

    private:
        Async::RequestId m_nextId = 0;
    };

    ReportingResolver resolver;
    m_core->setMediaResolver(&resolver);
    const auto clearResolver = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

    std::vector<PlaybackSessionEvent> sessionEvents;
    m_core->playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) {
        sessionEvents.push_back(ev);
    });
    const auto startedCount = [&] {
        return std::ranges::count_if(sessionEvents, [](const PlaybackSessionEvent &ev) {
            return ev.kind == PlaybackSessionEvent::Kind::Started;
        });
    };

    const std::string extUri = MediaRef{"ext.report", "paused-next"}.toUri();

    // Removing the paused current row loads the extension successor paused without committing started.
    m_core->resetQueue({makeTrack(std::string("/a")), makeTrack(extUri)});
    m_core->playAt(0);
    m_core->pause();
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    sessionEvents.clear();
    resolver.admittedEvents.clear();

    m_core->removeRows({0});

    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_core->currentTrack().path, extUri);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    NT_COMPARE(resolver.admittedEvents.size(), 0);
    NT_COMPARE(startedCount(), 0);
    NT_VERIFY(m_core->currentPlaybackSessionId().empty());

    // Pressing Play commits exactly one durable started event and resumes playback.
    m_core->play();
    NT_COMPARE(resolver.admittedEvents.size(), 1);
    NT_COMPARE(resolver.admittedEvents.front().kind, PlaybackSessionEvent::Kind::Started);
    NT_COMPARE(startedCount(), 1);
    NT_VERIFY(!m_core->currentPlaybackSessionId().empty());
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);

    // Stopping before Play yields no started event and no session.
    m_core->stop();
    sessionEvents.clear();
    resolver.admittedEvents.clear();
    m_core->resetQueue({makeTrack(std::string("/a")), makeTrack(extUri)});
    m_core->playAt(0);
    m_core->pause();
    m_core->removeRows({0});
    m_core->stop();

    NT_COMPARE(resolver.admittedEvents.size(), 0);
    NT_COMPARE(sessionEvents.size(), 0);
    NT_VERIFY(m_core->currentPlaybackSessionId().empty());
}

void PlayerCoreTest::pausedAndStagedResolveFailureStopsWithoutAudibleSkip()
{
    class FailingResolver final : public MediaResolver {
    public:
        std::string errorCode = std::string("upstream_unavailable");
        std::string errorMessage = std::string("network offline");
        std::optional<std::int64_t> retryAfterMs;

        Async::RequestId resolve(const Track &, ResolvePurpose, Done done) override
        {
            Async::Result<PlayableSource> res;
            res.status = Async::Status::Failed;
            res.error.code = errorCode;
            res.error.message = errorMessage;
            res.error.retryAfterMs = retryAfterMs;
            done(std::move(res));
            return ++m_nextId;
        }
        void cancel(Async::RequestId) override {}
        bool requiresPlaybackAdmission(const Track &) const override { return true; }

    private:
        Async::RequestId m_nextId = 0;
    };

    const std::string extFail = MediaRef{"ext.offline", "bad-1"}.toUri();
    const std::string localFollowing = fileUrl(std::string("/c"));

    // (1) Stop-after stage onto a failing extension row stops and presents it without playing /c.
    {
        FailingResolver resolver;
        m_core->setMediaResolver(&resolver);
        const auto clearResolver = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

        m_core->resetQueue({makeTrack(std::string("/a")), makeTrack(extFail), makeTrack(std::string("/c"))});
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_core->armStopAfterCompletions(1);
        m_backend->finished();

        NT_COMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
        NT_COMPARE(m_core->queueIndex(), 1);
        NT_COMPARE(m_core->currentTrack().path, extFail);
        NT_VERIFY(!std::ranges::contains(m_backend->playedUrls, localFollowing));
    }

    // (2) Current-row removal while paused onto a failing extension row stops and presents it without playing /c.
    {
        m_backend = new FakeBackend;
        m_core = std::make_unique<PlayerCore>(m_backend);
        FailingResolver resolver;
        m_core->setMediaResolver(&resolver);
        const auto clearResolver = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

        m_core->resetQueue({makeTrack(std::string("/a")), makeTrack(extFail), makeTrack(std::string("/c"))});
        m_core->playAt(0);
        m_core->pause();
        m_backend->playedUrls.clear();

        m_core->removeRows({0});

        NT_COMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
        NT_COMPARE(m_core->queueIndex(), 0);
        NT_COMPARE(m_core->currentTrack().path, extFail);
        NT_VERIFY(!std::ranges::contains(m_backend->playedUrls, localFollowing));
    }

    // (3) Tripped-breaker failure during a stop-after stage with a healthy successor still stops without playing /c.
    {
        m_backend = new FakeBackend;
        m_core = std::make_unique<PlayerCore>(m_backend);
        FailingResolver resolver;
        resolver.errorCode = std::string("upstream_unavailable");
        resolver.retryAfterMs = 15000;
        m_core->setMediaResolver(&resolver);
        const auto clearResolver = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

        m_core->resetQueue({makeTrack(std::string("/a")), makeTrack(extFail), makeTrack(std::string("/c"))});
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_core->armStopAfterCompletions(1);
        m_backend->finished();

        NT_COMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
        NT_COMPARE(m_core->queueIndex(), 1);
        NT_COMPARE(m_core->currentTrack().path, extFail);
        NT_VERIFY(!std::ranges::contains(m_backend->playedUrls, localFollowing));
        NT_VERIFY(m_core->isSourceBreakerOpen("ext.offline"));

        // A second stop-after stage while the breaker is already open before resolve also stops without playing /c.
        m_core->playAt(0);
        m_backend->playedUrls.clear();
        m_core->armStopAfterCompletions(1);
        m_backend->finished();

        NT_COMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
        NT_COMPARE(m_core->queueIndex(), 1);
        NT_COMPARE(m_core->currentTrack().path, extFail);
        NT_VERIFY(!std::ranges::contains(m_backend->playedUrls, localFollowing));
    }

    // (4) Explicit paused start onto a failing extension row stops and presents it without playing /c.
    {
        m_backend = new FakeBackend;
        m_core = std::make_unique<PlayerCore>(m_backend);
        FailingResolver resolver;
        m_core->setMediaResolver(&resolver);
        const auto clearResolver = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

        m_core->resetQueue({makeTrack(std::string("/a")), makeTrack(extFail), makeTrack(std::string("/c"))});
        m_core->playAt(1, /*notifyScrobbler=*/false, /*startPaused=*/true);

        NT_COMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
        NT_COMPARE(m_core->queueIndex(), 1);
        NT_COMPARE(m_core->currentTrack().path, extFail);
        NT_VERIFY(!std::ranges::contains(m_backend->playedUrls, localFollowing));
    }
}

void PlayerCoreTest::audibleUserStartResolveFailureStillSkipsForward()
{
    class FailingResolver final : public MediaResolver {
    public:
        Async::RequestId resolve(const Track &, ResolvePurpose, Done done) override
        {
            Async::Result<PlayableSource> res;
            res.status = Async::Status::Failed;
            res.error.code = "upstream_unavailable";
            res.error.message = "network offline";
            done(std::move(res));
            return ++m_nextId;
        }
        void cancel(Async::RequestId) override {}
        bool requiresPlaybackAdmission(const Track &) const override { return true; }

    private:
        Async::RequestId m_nextId = 0;
    };

    FailingResolver resolver;
    m_core->setMediaResolver(&resolver);
    const auto clearResolver = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

    const std::string extFail = MediaRef{"ext.offline", "audible-fail"}.toUri();
    m_core->resetQueue({makeTrack(extFail), makeTrack(std::string("/next"))});

    m_core->playAt(0);

    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->currentTrack().path, std::string("/next"));
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl(std::string("/next")));
}

void PlayerCoreTest::insertTracksAtPreservesPlayNextAboveCurrentAndAfterBoundary()
{
    // Queue: [/a, /b, /c, /d], playing /c at index 2, play-next /pn at index 3 (playNextInsertIndex = 4).
    m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d"}), 0);
    m_core->playAt(2);
    m_core->playTracksNext(makeTracks({"/pn"}));
    NT_COMPARE(m_core->queueIndex(), 2);
    NT_COMPARE(m_core->playNextInsertIndex(), 4);

    // 1. Inserting 3 tracks above m_queueIndex (at row 1) shifts both m_queueIndex (2->5)
    //    and m_playNextInsertIndex (4->7), keeping /pn at row 6 inside [6, 7).
    m_core->insertTracksAt(1, makeTracks({"/x1", "/x2", "/x3"}));
    NT_COMPARE(m_core->queueIndex(), 5);
    NT_COMPARE(m_core->currentTrack().path, std::string("/c"));
    NT_COMPARE(m_core->playNextInsertIndex(), 7);
    NT_COMPARE(m_core->queue().at(6).path, std::string("/pn"));

    // 2. Inserting a normal track right at playNextInsertIndex (row 7) places it AFTER
    //    the play-next block without absorbing it into the play-next region.
    m_core->insertTracksAt(7, makeTracks({"/after-pn"}));
    NT_COMPARE(m_core->queueIndex(), 5);
    NT_COMPARE(m_core->playNextInsertIndex(), 7);
    NT_COMPARE(m_core->queue().at(6).path, std::string("/pn"));
    NT_COMPARE(m_core->queue().at(7).path, std::string("/after-pn"));

    // 3. Inserting strictly inside the play-next block (row 6) expands the region end (7->8).
    m_core->insertTracksAt(6, makeTracks({"/inside-pn"}));
    NT_COMPARE(m_core->queueIndex(), 5);
    NT_COMPARE(m_core->playNextInsertIndex(), 8);
    NT_COMPARE(m_core->queue().at(6).path, std::string("/inside-pn"));
    NT_COMPARE(m_core->queue().at(7).path, std::string("/pn"));
}

void PlayerCoreTest::undoAndRedoStabilizeGaplessHandoffBeforeMutatingQueue()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}), 0);
    m_core->playAt(0);
    m_core->insertTracksAt(1, makeTracks({"/inserted"}));
    NT_COMPARE(m_core->queue().at(1).path, std::string("/inserted"));

    // 1. Undo calls stabilizeGaplessHandoff() before mutating the queue; if a sink-started
    //    handoff commits onto /inserted during stabilizeGaplessHandoff(), undo must detect
    //    that /inserted is now actively playing and refuse with UndoStatus::Conflict.
    const int stabilizesBefore = m_backend->stabilizeCalls;
    m_backend->commitOnStabilize = true;
    const auto outcome = m_core->undoQueueEditForActor(PlayerCore::defaultActorId());
    NT_COMPARE(m_backend->stabilizeCalls, stabilizesBefore + 1);
    NT_COMPARE(outcome.status, PlayerCore::UndoStatus::Conflict);
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_core->currentTrack().path, std::string("/inserted"));

    // 2. Normal undo and redo of a non-conflicting edit each call stabilizeGaplessHandoff().
    m_core->insertTracksAt(3, makeTracks({"/tail"}));
    const int beforeUndo = m_backend->stabilizeCalls;
    NT_VERIFY(m_core->undoQueueEdit());
    NT_COMPARE(m_backend->stabilizeCalls, beforeUndo + 1);
    const int beforeRedo = m_backend->stabilizeCalls;
    NT_VERIFY(m_core->redoQueueEdit());
    NT_COMPARE(m_backend->stabilizeCalls, beforeRedo + 1);
}

void PlayerCoreTest::seekPastEndDoesNotConsumeStopAfterCompletions()
{
    Track t1 = makeTrack(std::string("/t1"));
    t1.durationMs = 10000;
    Track t2 = makeTrack(std::string("/t2"));
    t2.durationMs = 10000;
    Track t3 = makeTrack(std::string("/t3"));
    t3.durationMs = 10000;

    m_core->resetQueue({t1, t2, t3}, 0);
    m_core->playAt(0);
    m_backend->durationMs = 10000;
    m_core->armStopAfterCompletions(1);
    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::NaturalCompletions);
    NT_COMPARE(m_core->stopAfterStatus().remainingCompletions, 1);

    // Seeking past the end is a user skip, not a natural completion, so stop-after stays armed.
    m_core->seekTo(12000);
    NT_COMPARE(m_core->queueIndex(), 1);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::NaturalCompletions);
    NT_COMPARE(m_core->stopAfterStatus().remainingCompletions, 1);

    // A genuine natural completion then consumes the remaining count and triggers stop-after.
    m_backend->finished();
    NT_COMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Paused);
}

void PlayerCoreTest::transientExtensionBusyRetriesOnceBeforeSkipping()
{
    struct BusyResolver final : MediaResolver {
        int calls = 0;
        int failCount = 1;
        std::string failCode = "extension_busy";
        std::optional<std::int64_t> retryAfterMs;

        Async::RequestId resolve(const Track &track, ResolvePurpose, Done done) override
        {
            const int attempt = ++calls;
            if (attempt <= failCount) {
                Async::Error err{failCode, "Extension request limit reached"};
                err.retryAfterMs = retryAfterMs;
                done({static_cast<Async::RequestId>(attempt), 0, Async::Status::Failed, {}, std::move(err)});
                return static_cast<Async::RequestId>(attempt);
            }
            PlayableSource source;
            source.url = "http://127.0.0.1:9/recovered-" + std::to_string(attempt);
            source.local = false;
            source.extensionId = "ext.busy";
            source.mediaPath = track.path;
            source.queueOccurrenceId = track.queueOccurrenceId;
            source.expiresAtMs = nowEpochMs() + 60000;
            done({static_cast<Async::RequestId>(attempt), 0, Async::Status::Ok, std::move(source), {}});
            return static_cast<Async::RequestId>(attempt);
        }
        void cancel(Async::RequestId) override {}
    };

    BusyResolver resolver;
    m_core->setMediaResolver(&resolver);
    const auto clearResolver = nt::makeScopeGuard([this] { m_core->setMediaResolver(nullptr); });

    const std::string ext1 = MediaRef{"ext.busy", "track-1"}.toUri();
    const std::string ext2 = MediaRef{"ext.busy", "track-2"}.toUri();
    m_core->resetQueue({makeTrack(ext1), makeTrack(std::string("/local-fallback"))});

    // 1. Single transient extension_busy retries once (~200ms) and plays track-1 without skipping.
    resolver.calls = 0;
    resolver.failCount = 1;
    resolver.failCode = "extension_busy";
    m_core->playAt(0);
    NT_COMPARE(resolver.calls, 1);
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_TRY_COMPARE_WITH_TIMEOUT(resolver.calls, 2, 1500);
    NT_COMPARE(m_core->queueIndex(), 0);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
    NT_VERIFY(m_backend->playedUrls.back().find("recovered-2") != std::string::npos);

    // 2. Persistent capacity_exhausted exhausts the single retry and skips forward (no infinite loop).
    m_core->resetQueue({makeTrack(ext2), makeTrack(std::string("/local-fallback"))});
    resolver.calls = 0;
    resolver.failCount = 10;
    resolver.failCode = "capacity_exhausted";
    resolver.retryAfterMs = 150;
    m_core->playAt(0);
    NT_COMPARE(resolver.calls, 1);
    NT_TRY_COMPARE_WITH_TIMEOUT(m_core->queueIndex(), 1, 1500);
    NT_COMPARE(resolver.calls, 2);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Playing);
    NT_COMPARE(m_backend->playedUrls.back(), fileUrl(std::string("/local-fallback")));

    // 3. Explicit stop() during the retry backoff cancels the pending retry cleanly.
    m_core->resetQueue({makeTrack(ext1), makeTrack(std::string("/local-fallback"))});
    resolver.calls = 0;
    resolver.failCount = 1;
    resolver.failCode = "extension_busy";
    resolver.retryAfterMs = 200;
    m_core->playAt(0);
    NT_COMPARE(resolver.calls, 1);
    m_core->stop();
    NT_WAIT(350);
    NT_COMPARE(resolver.calls, 1);
    NT_COMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
}

NT_MAIN(PlayerCoreTest)
