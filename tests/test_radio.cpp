#include "core/FoldKey.h"
#include "core/GenreTags.h"
#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "features/FeatureStore.h"
#include "features/QualityRank.h"
#include "features/SongIdentity.h"
#include "indexer/DspVersion.h"
#include "native/Json.h"
#include "native/SqliteDb.h"
#include "native/Utf8.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "reco/AffinityPool.h"
#include "reco/ArtistRadio.h"
#include "reco/RadioFilters.h"
#include "reco/RadioMix.h"
#include "reco/RadioSession.h"
#include "reco/ReasonText.h"
#include "reco/SelectedRadioLibrary.h"
#include "reco/TrackScorer.h"
#include "reco/WeightLearner.h"
#include "reco/WeightLearnerData.h"
#include "scrobble/ListenHistoryStore.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

using muzaiten::native::Json;

std::string padInt(int value, int width)
{
    std::ostringstream oss;
    oss << std::setw(width) << std::setfill('0') << value;
    return oss.str();
}

bool jsonArrayContainsString(const Json &arr, std::string_view target)
{
    if (!arr.is_array()) {
        return false;
    }
    for (const Json &elem : arr.asArray()) {
        if (muzaiten::native::getString(elem) == target) {
            return true;
        }
    }
    return false;
}

TrackScorer::Candidate makeCandidate(std::string_view path, std::string_view artistFolded,
                                     const std::vector<std::string> &genresFolded, int year = 0,
                                     int rating = -1, bool hasUserRating = false,
                                     std::string_view albumKey = {}, std::string_view songKey = {},
                                     double tempoBpm = -1.0, double energy = -1.0,
                                     std::int64_t contentGroupId = -1)
{
    TrackScorer::Candidate candidate;
    candidate.path = std::string(path);
    candidate.contentGroupId = contentGroupId;
    candidate.songKey = songKey.empty() ? ("path:" + candidate.path) : std::string(songKey);
    candidate.artistFolded = std::string(artistFolded);
    candidate.albumKey = albumKey.empty() ? (candidate.artistFolded + "\nalbum") : std::string(albumKey);
    candidate.genresFolded = genresFolded;
    candidate.year = year;
    candidate.tempoBpm = tempoBpm;
    candidate.energy = energy;
    candidate.effectiveRating0To100 = rating;
    candidate.hasUserRating = hasUserRating;
    return candidate;
}

double componentValue(const TrackScorer::Scored &scored, std::string_view name)
{
    for (const TrackScorer::Component &component : scored.components) {
        if (component.name == name) {
            return component.value;
        }
    }
    return 0.0;
}

bool hasComponent(const TrackScorer::Scored &scored, std::string_view name)
{
    for (const TrackScorer::Component &component : scored.components) {
        if (component.name == name) {
            return true;
        }
    }
    return false;
}

double componentValue(const std::vector<TrackScorer::Component> &components, std::string_view name)
{
    for (const TrackScorer::Component &component : components) {
        if (component.name == name) {
            return component.value;
        }
    }
    return 0.0;
}

bool hasComponent(const std::vector<TrackScorer::Component> &components, std::string_view name)
{
    for (const TrackScorer::Component &component : components) {
        if (component.name == name) {
            return true;
        }
    }
    return false;
}

WeightLearner::Sample learnerSample(bool earlySkip,
                                    std::initializer_list<std::pair<std::string, double>> features,
                                    double weight = 1.0)
{
    WeightLearner::Sample sample;
    sample.earlySkip = earlySkip;
    sample.weight = weight;
    for (const auto &feature : features) {
        sample.features.emplace(feature.first, feature.second);
    }
    return sample;
}

double learnedMultiplier(const WeightLearner::Result &result, std::string_view componentName)
{
    for (const WeightLearner::ComponentResult &row : result.components) {
        if (row.componentName == componentName) {
            return row.multiplier;
        }
    }
    return 1.0;
}

Track resolvePathToTrack(const std::string &path)
{
    Track track;
    track.path = path;
    track.title = path;
    return track;
}

Track playedTrack(const std::string &path, const std::string &artistName)
{
    Track track = resolvePathToTrack(path);
    track.artistName = artistName;
    return track;
}

std::vector<std::string> trackPaths(const std::vector<Track> &tracks)
{
    std::vector<std::string> paths;
    paths.reserve(tracks.size());
    for (const Track &track : tracks) {
        paths.push_back(track.path);
    }
    return paths;
}

TrackScorer::Affinity makeAffinity(int playEvents, int finished, int skipped,
                                   std::int64_t lastPlayedAtSecs, int listenCount, int baselineMax)
{
    TrackScorer::Affinity affinity;
    affinity.playEvents = playEvents;
    affinity.finished = finished;
    affinity.skipped = skipped;
    affinity.lastPlayedAtSecs = lastPlayedAtSecs;
    affinity.listenCount = listenCount;
    affinity.baselineMax = baselineMax;
    return affinity;
}

void NT_COMPARE_AFFINITY(const TrackScorer::Affinity &actual, const TrackScorer::Affinity &expected)
{
    NT_COMPARE(actual.playEvents, expected.playEvents);
    NT_COMPARE(actual.finished, expected.finished);
    NT_COMPARE(actual.skipped, expected.skipped);
    NT_COMPARE(actual.lastPlayedAtSecs, expected.lastPlayedAtSecs);
    NT_COMPARE(actual.listenCount, expected.listenCount);
    NT_COMPARE(actual.baselineMax, expected.baselineMax);
}

bool containsCandidatePath(const std::vector<TrackScorer::Candidate> &candidates, std::string_view path)
{
    for (const TrackScorer::Candidate &candidate : candidates) {
        if (candidate.path == path) {
            return true;
        }
    }
    return false;
}

template <typename K, typename V>
V mapVal(const std::unordered_map<K, V> &m, const K &k, const V &def = V{})
{
    const auto it = m.find(k);
    return it == m.end() ? def : it->second;
}

template <typename T>
bool vecContains(const std::vector<T> &v, const T &val)
{
    return std::find(v.begin(), v.end(), val) != v.end();
}

} // namespace

class RadioTest final {
public:
    NT_SUITE(RadioTest)
        NT_CASE(songKeyPrefersRecordingMbid)
        NT_CASE(songKeyFallsBackToFoldedArtistTitle)
        NT_CASE(albumGroupKeyPrefersReleaseGroupMbid)
        NT_CASE(affinityPoolSumsDuplicateSongHistory)
        NT_CASE(affinityPoolLeavesUnmappedPathsUnchanged)
        NT_CASE(affinityPoolEmptyMapIsNoOp)
        NT_CASE(rediscoveryLovedOldPasses)
        NT_CASE(rediscoveryRecentFails)
        NT_CASE(rediscoveryUnlovedFails)
        NT_CASE(rediscoveryRelaxationKicksIn)
        NT_CASE(deepCutsLikedArtistRarePasses)
        NT_CASE(deepCutsOverplayedFails)
        NT_CASE(deepCutsSkipStainedFails)
        NT_CASE(radioFiltersExcludeFlaggedCandidates)
        NT_CASE(radioFiltersDropNoLearnBeforeSongPooling)
        NT_CASE(genreOverlapDominates)
        NT_CASE(genreIdfSaturatesOnRareSharedGenre)
        NT_CASE(genreIdfPartialOnBroadSharedGenre)
        NT_CASE(genreCrowdingDampensTagSoupMatches)
        NT_CASE(genreAbsentWithNoSharedGenres)
        NT_CASE(genreAbsentWithEmptyIdfMap)
        NT_CASE(dspClapAvailabilitySuppressesGenre)
        NT_CASE(genreFallbackActivatesWhenDspClapIsIncomplete)
        NT_CASE(poorRatingCountsLessThanNone)
        NT_CASE(mixedDspClapAvailabilityFallsBackToGenre)
        NT_CASE(scoringWeightsJsonOverridesDefaults)
        NT_CASE(scoringWeightsJsonRoundTripsAllFields)
        NT_CASE(scoringWeightSpecsRoundTripThroughJson)
        NT_CASE(genreWeightSpecsAreMarkedFallbackOnly)
        NT_CASE(scoringWeightsJsonRejectsUnknownAndInvalidFields)
        NT_CASE(weightLearnerLearnsDirectionalMultipliers)
        NT_CASE(weightLearnerStrengthensVindicatedPenalties)
        NT_CASE(weightLearnerWeakensUselessPenalties)
        NT_CASE(weightLearnerDataPreservesPenaltyGradientSign)
        NT_CASE(weightLearnerIsDeterministic)
        NT_CASE(weightLearnerIgnoresPlaysCutShort)
        NT_CASE(weightLearnerClampsExtremeSuggestions)
        NT_CASE(weightLearnerRefusesSparseData)
        NT_CASE(weightLearnerRefusesSkipsWithoutAPattern)
        NT_CASE(weightLearnerScalesSamplesByWeight)
        NT_CASE(eraDecaysWithYearGap)
        NT_CASE(tempoAndEnergyUseSonicProximity)
        NT_CASE(unknownTempoOrEnergyYieldsNoComponent)
        NT_CASE(audioComponentUsesEmbeddingCosine)
        NT_CASE(unknownAudioEmbeddingYieldsNoComponent)
        NT_CASE(skipPenaltyScalesWithSkipRate)
        NT_CASE(recencyPenaltyDecaysWithTime)
        NT_CASE(noveltyAtZeroHistoryScalesWithExploration)
        NT_CASE(oneListenIsCountedOnce)
        NT_CASE(decayInactiveBeforeThreshold)
        NT_CASE(linearDecayProgression)
        NT_CASE(exponentialDecayProgression)
        NT_CASE(decayFloorsAreEnforced)
        NT_CASE(decayFloorNeverRaisesWeight)
        NT_CASE(sessionDepthDecaysBehavioralWeights)
        NT_CASE(sessionDecayPreservesSonicHierarchy)
        NT_CASE(componentsSumAndSignsMatchScore)
        NT_CASE(unratedAndUnknownYearYieldNoComponent)
        NT_CASE(mutationGenerationMovesEvenWhenNoPickResolves)
        NT_CASE(unresolvedPinnedCandidateLeavesConstraintsUntouched)
        NT_CASE(artistThrottleNeverPicksSameArtistConsecutively)
        NT_CASE(artistThrottleIgnoresFilesWithoutArtistTag)
        NT_CASE(albumCapLimitsTracksPerAlbum)
        NT_CASE(albumCapIgnoresFilesWithoutAlbumTag)
        NT_CASE(throttlesGiveWayInSmallLibraries)
        NT_CASE(songKeyDedupUsesRecordingMbid)
        NT_CASE(songKeyDedupFallsBackToArtistTitle)
        NT_CASE(albumCapUsesReleaseGroupKey)
        NT_CASE(noRepeatsWithinSession)
        NT_CASE(excludePathsAreRespected)
        NT_CASE(rollingContextDriftsGenreWindow)
        NT_CASE(rollingSonicContextUsesPlayedMean)
        NT_CASE(anchorlessInitialContextUsesScalarsAndEmbedding)
        NT_CASE(substitutedBestCopyFeedsRollingContext)
        NT_CASE(rollingAudioContextUsesSeedAndPlayedEmbeddings)
        NT_CASE(reasonForNonEmptyOnPick)
        NT_CASE(reasonComponentsRoundTripFromPick)
        NT_CASE(resolvedPickStoresReasonUnderResolvedPath)
        NT_CASE(deferredResolutionAliasesWorkerPick)
        NT_CASE(pickReasonsEnumeratesStoredComponents)
        NT_CASE(reasonSentencePicksTopPhrases)
        NT_CASE(reasonSentenceNamesAudio)
        NT_CASE(reasonSentenceNamesTempoAndEnergy)
        NT_CASE(reasonSentenceHandlesPenaltyOnly)
        NT_CASE(reasonSentenceEmptyOnEmptyInput)
        NT_CASE(reasonBreakdownFormatsSigned)
        NT_CASE(setExplorationTakesEffectOnSubsequentPicks)
        NT_CASE(batchOfFifteenRespectsThrottlesAndIsDistinct)
        NT_CASE(movingBatchMatchesRepeatedSingles)
        NT_CASE(copiedSessionContinuesOnItsOwn)
        NT_CASE(movingPendingArtistThrottlePersistsAcrossCalls)
        NT_CASE(retainPendingPathsReportsNoOpRemovalAndReorder)
        NT_CASE(movingConfirmationReplacesPendingContext)
        NT_CASE(movingPendingInvalidationDoesNotConfirm)
        NT_CASE(movingConfirmedContextSurvivesPendingReconciliation)
        NT_CASE(movingConfirmedWeightsOutliveArtistThrottle)
        NT_CASE(movingConfirmedContextPrunesAtBoundedSize)
        NT_CASE(movingWeightedContextUsesConfirmedFields)
        NT_CASE(movingWeightedContextUsesDecayedFields)
        NT_CASE(movingRestoredStateValidatesSnapshots)
        NT_CASE(movingRestoredHistoryIsBounded)
        NT_CASE(movingRestoredConfirmedRowsFilterBeforeBound)
        NT_CASE(movingPendingOnlyGhostSnapshotIsRejected)
        NT_CASE(movingAliasCollisionRejectsUnrelatedDestination)
        NT_CASE(movingSinglePermanentVectorPreservesLegacySequence)
        NT_CASE(movingAnchorsRoundRobinIsReproducible)
        NT_CASE(multiAnchorSchedulingAndExclusion)
        NT_CASE(movingConstraintStateRoundTrips)
        NT_CASE(movingStateRestoresAliasesAndRngAcrossReorderedAnchors)
        NT_CASE(movingUnresolvedAttemptsDoNotRecordState)
        NT_CASE(movingAliasRewritesPendingIdentity)
        NT_CASE(movingForeignTrackSurvivesFreshRestore)
        NT_CASE(isEarlySkipUsesHalfDurationCappedAtFourMinutes)
        NT_CASE(anchorlessSessionDriftsFromPlayedContext)
        NT_CASE(syntheticArtistSeedThrottlesSeedArtistAndIsNotPickable)
        NT_CASE(foreignNotePlayedEntersRollingConstraints)
        NT_CASE(constraintStateRoundTripPreservesSequencing)
        NT_CASE(restoredSessionContinuesDecay)
        NT_CASE(artistConstraintStateMetadataRoundTrips)
        NT_CASE(radioCandidatesJoinsGenresAndFallback)
        NT_CASE(unplayableTracksAreNeverRadioCandidates)
        NT_CASE(candidateYearNeedsFourDigits)
        NT_CASE(neighborCandidateRowsAugmentTagPoorPoolAndRespectFlags)
        NT_CASE(featureStoreV3ScalarsFeedTempoEnergyScoring)
        NT_CASE(genreAliasesExpandCandidatesAndMergeCounts)
        NT_CASE(radioWeightProfilesRoundTrip)
        NT_CASE(ignoredRadioGenresRoundTripAndSuppressCandidateJoins)
        NT_CASE(ignoredRadioGenresCanonicalizeAliasesAndPreserveVisibility)
        NT_CASE(genreTrackCountsAggregatesAcrossLibrary)
        NT_CASE(artistSeedGenresAggregateFrequencyAliasesIgnoresAndCap)
        NT_CASE(artistMedianYearIgnoresUnknowns)
        NT_CASE(artistRepresentativeTrackUsesRatingThenAffinity)
        NT_CASE(artistAudioCentroidAveragesUpToEightRatedAndAffinityGroupsDeterministically)
        NT_CASE(artistAudioCentroidHandlesSparseInvalidIncompatibleDuplicatesAndFallbacks)
        NT_CASE(artistAudioCentroidShiftsRadioScoringContrastingExampleAndKeepsEligibility)
        NT_CASE(sampleArtistsForGenreReturnsDeterministicNames)
        NT_CASE(genrePipeBackfillResplitsStoredMetadata)
        NT_CASE(trackAffinitiesAggregateAllSources)
        NT_CASE(contentGroupAffinityPoolsDisagreeingTags)
        NT_CASE(contentGroupSongKeyDedupsRadioSession)
        NT_CASE(contentGroupResolverQueuesBestOrPinnedCopy)
        NT_CASE(genreTagsSplitPipeSeparators)
        NT_CASE(genreCanonicalIdentityAndMapping)
        NT_CASE(genreCanonicalStoplistAfterMapping)
        NT_CASE(nonGenrePlaceholdersAreStoplisted)
        NT_CASE(informativeFiltersStoplistedGenres)
        NT_CASE(foldKeyArtistTokensHandlesMultiArtistFeaturedAndBands)
        NT_CASE(radioSessionThrottlesMultiArtistTokens)
        NT_CASE(radioSessionUnifiesAlbumGroupCapWithReleaseGroupMbid)
        NT_CASE(radioSessionBoltzmannExplorationScalesWindowAndSpread)
        NT_CASE(radioSessionPermanentAnchorBatchScoringMatchesSinglePicksAcrossDecay)
    NT_END_SUITE()

    // FoldKey
    void songKeyPrefersRecordingMbid();
    void songKeyFallsBackToFoldedArtistTitle();
    void albumGroupKeyPrefersReleaseGroupMbid();

    // AffinityPool
    void affinityPoolSumsDuplicateSongHistory();
    void affinityPoolLeavesUnmappedPathsUnchanged();
    void affinityPoolEmptyMapIsNoOp();

    // RadioMix
    void rediscoveryLovedOldPasses();
    void rediscoveryRecentFails();
    void rediscoveryUnlovedFails();
    void rediscoveryRelaxationKicksIn();
    void deepCutsLikedArtistRarePasses();
    void deepCutsOverplayedFails();
    void deepCutsSkipStainedFails();

    // RadioFilters
    void radioFiltersExcludeFlaggedCandidates();
    void radioFiltersDropNoLearnBeforeSongPooling();

    // TrackScorer
    void genreOverlapDominates();
    void genreIdfSaturatesOnRareSharedGenre();
    void genreIdfPartialOnBroadSharedGenre();
    void genreCrowdingDampensTagSoupMatches();
    void genreAbsentWithNoSharedGenres();
    void genreAbsentWithEmptyIdfMap();
    void dspClapAvailabilitySuppressesGenre();
    void genreFallbackActivatesWhenDspClapIsIncomplete();
    void poorRatingCountsLessThanNone();
    void mixedDspClapAvailabilityFallsBackToGenre();
    void scoringWeightsJsonOverridesDefaults();
    void scoringWeightsJsonRoundTripsAllFields();
    void scoringWeightSpecsRoundTripThroughJson();
    void genreWeightSpecsAreMarkedFallbackOnly();
    void scoringWeightsJsonRejectsUnknownAndInvalidFields();
    void weightLearnerLearnsDirectionalMultipliers();
    void weightLearnerStrengthensVindicatedPenalties();
    void weightLearnerWeakensUselessPenalties();
    void weightLearnerDataPreservesPenaltyGradientSign();
    void weightLearnerIsDeterministic();
    void weightLearnerIgnoresPlaysCutShort();
    void weightLearnerClampsExtremeSuggestions();
    void weightLearnerRefusesSparseData();
    void weightLearnerRefusesSkipsWithoutAPattern();
    void weightLearnerScalesSamplesByWeight();
    void eraDecaysWithYearGap();
    void tempoAndEnergyUseSonicProximity();
    void unknownTempoOrEnergyYieldsNoComponent();
    void audioComponentUsesEmbeddingCosine();
    void unknownAudioEmbeddingYieldsNoComponent();
    void skipPenaltyScalesWithSkipRate();
    void recencyPenaltyDecaysWithTime();
    void noveltyAtZeroHistoryScalesWithExploration();
    void oneListenIsCountedOnce();
    void decayInactiveBeforeThreshold();
    void linearDecayProgression();
    void exponentialDecayProgression();
    void decayFloorsAreEnforced();
    void decayFloorNeverRaisesWeight();
    void sessionDepthDecaysBehavioralWeights();
    void sessionDecayPreservesSonicHierarchy();
    void componentsSumAndSignsMatchScore();
    void unratedAndUnknownYearYieldNoComponent();

    // RadioSession
    void mutationGenerationMovesEvenWhenNoPickResolves();
    void unresolvedPinnedCandidateLeavesConstraintsUntouched();
    void artistThrottleNeverPicksSameArtistConsecutively();
    void artistThrottleIgnoresFilesWithoutArtistTag();
    void albumCapLimitsTracksPerAlbum();
    void albumCapIgnoresFilesWithoutAlbumTag();
    void throttlesGiveWayInSmallLibraries();
    void songKeyDedupUsesRecordingMbid();
    void songKeyDedupFallsBackToArtistTitle();
    void albumCapUsesReleaseGroupKey();
    void noRepeatsWithinSession();
    void excludePathsAreRespected();
    void rollingContextDriftsGenreWindow();
    void rollingSonicContextUsesPlayedMean();
    void anchorlessInitialContextUsesScalarsAndEmbedding();
    void substitutedBestCopyFeedsRollingContext();
    void rollingAudioContextUsesSeedAndPlayedEmbeddings();
    void reasonForNonEmptyOnPick();
    void reasonComponentsRoundTripFromPick();
    void resolvedPickStoresReasonUnderResolvedPath();
    void deferredResolutionAliasesWorkerPick();
    void pickReasonsEnumeratesStoredComponents();
    void reasonSentencePicksTopPhrases();
    void reasonSentenceNamesAudio();
    void reasonSentenceNamesTempoAndEnergy();
    void reasonSentenceHandlesPenaltyOnly();
    void reasonSentenceEmptyOnEmptyInput();
    void reasonBreakdownFormatsSigned();
    void setExplorationTakesEffectOnSubsequentPicks();
    void batchOfFifteenRespectsThrottlesAndIsDistinct();
    void movingBatchMatchesRepeatedSingles();
    void copiedSessionContinuesOnItsOwn();
    void movingPendingArtistThrottlePersistsAcrossCalls();
    void retainPendingPathsReportsNoOpRemovalAndReorder();
    void movingConfirmationReplacesPendingContext();
    void movingPendingInvalidationDoesNotConfirm();
    void movingConfirmedContextSurvivesPendingReconciliation();
    void movingConfirmedWeightsOutliveArtistThrottle();
    void movingConfirmedContextPrunesAtBoundedSize();
    void movingWeightedContextUsesConfirmedFields();
    void movingWeightedContextUsesDecayedFields();
    void movingRestoredStateValidatesSnapshots();
    void movingRestoredHistoryIsBounded();
    void movingRestoredConfirmedRowsFilterBeforeBound();
    void movingPendingOnlyGhostSnapshotIsRejected();
    void movingAliasCollisionRejectsUnrelatedDestination();
    void movingSinglePermanentVectorPreservesLegacySequence();
    void movingAnchorsRoundRobinIsReproducible();
    void multiAnchorSchedulingAndExclusion();
    void movingConstraintStateRoundTrips();
    void movingStateRestoresAliasesAndRngAcrossReorderedAnchors();
    void movingUnresolvedAttemptsDoNotRecordState();
    void movingAliasRewritesPendingIdentity();
    void movingForeignTrackSurvivesFreshRestore();
    void isEarlySkipUsesHalfDurationCappedAtFourMinutes();
    void anchorlessSessionDriftsFromPlayedContext();
    void syntheticArtistSeedThrottlesSeedArtistAndIsNotPickable();
    void foreignNotePlayedEntersRollingConstraints();
    void constraintStateRoundTripPreservesSequencing();
    void restoredSessionContinuesDecay();
    void artistConstraintStateMetadataRoundTrips();

    // Database + ListenHistoryStore round-trips
    void radioCandidatesJoinsGenresAndFallback();
    void unplayableTracksAreNeverRadioCandidates();
    void candidateYearNeedsFourDigits();
    void neighborCandidateRowsAugmentTagPoorPoolAndRespectFlags();
    void featureStoreV3ScalarsFeedTempoEnergyScoring();
    void genreAliasesExpandCandidatesAndMergeCounts();
    void radioWeightProfilesRoundTrip();
    void ignoredRadioGenresRoundTripAndSuppressCandidateJoins();
    void ignoredRadioGenresCanonicalizeAliasesAndPreserveVisibility();
    void genreTrackCountsAggregatesAcrossLibrary();
    void artistSeedGenresAggregateFrequencyAliasesIgnoresAndCap();
    void artistMedianYearIgnoresUnknowns();
    void artistRepresentativeTrackUsesRatingThenAffinity();
    void artistAudioCentroidAveragesUpToEightRatedAndAffinityGroupsDeterministically();
    void artistAudioCentroidHandlesSparseInvalidIncompatibleDuplicatesAndFallbacks();
    void artistAudioCentroidShiftsRadioScoringContrastingExampleAndKeepsEligibility();
    void sampleArtistsForGenreReturnsDeterministicNames();
    void genrePipeBackfillResplitsStoredMetadata();
    void trackAffinitiesAggregateAllSources();
    void contentGroupAffinityPoolsDisagreeingTags();
    void contentGroupSongKeyDedupsRadioSession();
    void contentGroupResolverQueuesBestOrPinnedCopy();

    // GenreTags
    void genreTagsSplitPipeSeparators();
    void genreCanonicalIdentityAndMapping();
    void genreCanonicalStoplistAfterMapping();
    void nonGenrePlaceholdersAreStoplisted();
    void informativeFiltersStoplistedGenres();

    // Multi-artist tokenization, unified album cap, smooth Boltzmann exploration & batch scoring
    void foldKeyArtistTokensHandlesMultiArtistFeaturedAndBands();
    void radioSessionThrottlesMultiArtistTokens();
    void radioSessionUnifiesAlbumGroupCapWithReleaseGroupMbid();
    void radioSessionBoltzmannExplorationScalesWindowAndSpread();
    void radioSessionPermanentAnchorBatchScoringMatchesSinglePicksAcrossDecay();
};

// ---- FoldKey ---------------------------------------------------------------

void RadioTest::songKeyPrefersRecordingMbid()
{
    NT_COMPARE(FoldKey::songKey("recording-1", "Artist", "Title"),
             "mbid:recording-1");
}

void RadioTest::songKeyFallsBackToFoldedArtistTitle()
{
    NT_COMPARE(FoldKey::songKey({}, "  The  Artist  ", "  The  Title  "),
             "at:the artist\nthe title");
}

void RadioTest::albumGroupKeyPrefersReleaseGroupMbid()
{
    NT_COMPARE(FoldKey::albumGroupKey("release-group-1", "Artist",
                                    "Album"),
             "rg:release-group-1");
    NT_COMPARE(FoldKey::albumGroupKey({}, "  Album  Artist  ", "  Album  "),
             "album artist\nalbum");
}

// ---- AffinityPool ----------------------------------------------------------

void RadioTest::affinityPoolSumsDuplicateSongHistory()
{
    const std::unordered_map<std::string, TrackScorer::Affinity> byPath{
        {"/album.flac", makeAffinity(2, 1, 1, 100, 3, 12)},
        {"/compilation.opus", makeAffinity(4, 3, 0, 250, 5, 9)},
    };
    const std::unordered_map<std::string, std::string> pathToSongKey{
        {"/album.flac", "mbid:shared"},
        {"/compilation.opus", "mbid:shared"},
        {"/portable.mp3", "mbid:shared"},
    };

    const std::unordered_map<std::string, TrackScorer::Affinity> pooled =
        AffinityPool::poolBySongKey(byPath, pathToSongKey);
    const TrackScorer::Affinity expected = makeAffinity(6, 4, 1, 250, 8, 12);

    NT_COMPARE_AFFINITY(pooled.at("/album.flac"), expected);
    NT_COMPARE_AFFINITY(pooled.at("/compilation.opus"), expected);
    NT_COMPARE_AFFINITY(pooled.at("/portable.mp3"), expected);
}

void RadioTest::affinityPoolLeavesUnmappedPathsUnchanged()
{
    const TrackScorer::Affinity original = makeAffinity(1, 1, 0, 42, 2, 7);
    const std::unordered_map<std::string, TrackScorer::Affinity> byPath{
        {"/unmapped.flac", original},
    };
    const std::unordered_map<std::string, std::string> pathToSongKey{
        {"/other.flac", "mbid:other"},
    };

    const std::unordered_map<std::string, TrackScorer::Affinity> pooled =
        AffinityPool::poolBySongKey(byPath, pathToSongKey);

    NT_COMPARE(pooled.size(), 1);
    NT_COMPARE_AFFINITY(pooled.at("/unmapped.flac"), original);
}

void RadioTest::affinityPoolEmptyMapIsNoOp()
{
    const TrackScorer::Affinity original = makeAffinity(3, 2, 1, 123, 5, 11);
    const std::unordered_map<std::string, TrackScorer::Affinity> byPath{
        {"/song.flac", original},
    };

    const std::unordered_map<std::string, TrackScorer::Affinity> pooled =
        AffinityPool::poolBySongKey(byPath, {});

    NT_COMPARE(pooled.size(), 1);
    NT_COMPARE_AFFINITY(pooled.at("/song.flac"), original);
}

// ---- RadioMix --------------------------------------------------------------

void RadioTest::rediscoveryLovedOldPasses()
{
    constexpr std::int64_t now = 1'000'000'000;
    const std::vector<TrackScorer::Candidate> filtered = RadioMix::filterCandidates(
        RadioMix::Mode::Rediscovery,
        {makeCandidate(std::string("/old-loved"), std::string("artist"), {}, 0, 80, true)},
        {{"/old-loved", makeAffinity(0, 0, 0, now - 181 * 86400, 0, 0)}},
        now);

    NT_COMPARE(filtered.size(), 1);
    NT_COMPARE(filtered.front().path, std::string("/old-loved"));
}

void RadioTest::rediscoveryRecentFails()
{
    constexpr std::int64_t now = 1'000'000'000;
    const std::vector<TrackScorer::Candidate> filtered = RadioMix::filterCandidates(
        RadioMix::Mode::Rediscovery,
        {makeCandidate(std::string("/recent-loved"), std::string("artist"), {}, 0, 90, true)},
        {{"/recent-loved", makeAffinity(0, 0, 0, now - 30 * 86400, 0, 0)}},
        now);

    NT_VERIFY(filtered.empty());
}

void RadioTest::rediscoveryUnlovedFails()
{
    constexpr std::int64_t now = 1'000'000'000;
    const std::vector<TrackScorer::Candidate> filtered = RadioMix::filterCandidates(
        RadioMix::Mode::Rediscovery,
        {makeCandidate(std::string("/old-unloved"), std::string("artist"), {}, 0, 40, true)},
        {{"/old-unloved", makeAffinity(0, 4, 0, now - 220 * 86400, 0, 0)}},
        now);

    NT_VERIFY(filtered.empty());
}

void RadioTest::rediscoveryRelaxationKicksIn()
{
    constexpr std::int64_t now = 1'000'000'000;
    std::vector<TrackScorer::Candidate> candidates;
    std::unordered_map<std::string, TrackScorer::Affinity> affinities;
    for (int i = 0; i < 49; ++i) {
        const std::string path = std::string("/strict") + std::to_string(i) + "";
        candidates.push_back(makeCandidate(path, std::string("artist") + std::to_string(i) + "", {}, 0, 75, true));
        affinities.emplace(path, makeAffinity(0, 0, 0, now - 220 * 86400, 0, 0));
    }
    candidates.push_back(makeCandidate(std::string("/relaxed"), std::string("artist-relaxed"),
                                       {}, 0, 80, true));
    affinities.emplace("/relaxed", makeAffinity(0, 0, 0, now - 120 * 86400, 0, 0));

    const std::vector<TrackScorer::Candidate> filtered =
        RadioMix::filterCandidates(RadioMix::Mode::Rediscovery, candidates, affinities, now);

    NT_COMPARE(filtered.size(), 50);
    NT_VERIFY(containsCandidatePath(filtered, std::string("/relaxed")));
}

void RadioTest::deepCutsLikedArtistRarePasses()
{
    const std::vector<TrackScorer::Candidate> candidates{
        makeCandidate(std::string("/hit"), std::string("liked-artist"), {}),
        makeCandidate(std::string("/rare"), std::string("liked-artist"), {}),
    };
    const std::unordered_map<std::string, TrackScorer::Affinity> affinities{
        {"/hit", makeAffinity(0, 0, 0, 100, 20, 0)},
        {"/rare", makeAffinity(0, 0, 0, 100, 1, 0)},
    };

    const std::vector<TrackScorer::Candidate> filtered =
        RadioMix::filterCandidates(RadioMix::Mode::DeepCuts, candidates, affinities, 1000);

    NT_VERIFY(containsCandidatePath(filtered, std::string("/rare")));
    NT_VERIFY(!containsCandidatePath(filtered, std::string("/hit")));
}

void RadioTest::deepCutsOverplayedFails()
{
    const std::vector<TrackScorer::Candidate> candidates{
        makeCandidate(std::string("/hit"), std::string("liked-artist"), {}),
        makeCandidate(std::string("/overplayed"), std::string("liked-artist"), {}),
    };
    const std::unordered_map<std::string, TrackScorer::Affinity> affinities{
        {"/hit", makeAffinity(0, 0, 0, 100, 20, 0)},
        {"/overplayed", makeAffinity(0, 0, 0, 100, 3, 0)},
    };

    const std::vector<TrackScorer::Candidate> filtered =
        RadioMix::filterCandidates(RadioMix::Mode::DeepCuts, candidates, affinities, 1000);

    NT_VERIFY(!containsCandidatePath(filtered, std::string("/overplayed")));
}

void RadioTest::deepCutsSkipStainedFails()
{
    const std::vector<TrackScorer::Candidate> candidates{
        makeCandidate(std::string("/hit"), std::string("liked-artist"), {}),
        makeCandidate(std::string("/skipped"), std::string("liked-artist"), {}),
    };
    const std::unordered_map<std::string, TrackScorer::Affinity> affinities{
        {"/hit", makeAffinity(0, 0, 0, 100, 20, 0)},
        {"/skipped", makeAffinity(0, 0, 1, 100, 1, 0)},
    };

    const std::vector<TrackScorer::Candidate> filtered =
        RadioMix::filterCandidates(RadioMix::Mode::DeepCuts, candidates, affinities, 1000);

    NT_VERIFY(!containsCandidatePath(filtered, std::string("/skipped")));
}

// ---- RadioFilters ----------------------------------------------------------

void RadioTest::radioFiltersExcludeFlaggedCandidates()
{
    const std::vector<TrackScorer::Candidate> candidates = {
        makeCandidate(std::string("/music/a.flac"), std::string("artist"), {std::string("rock")}),
        makeCandidate(std::string("/music/b.flac"), std::string("artist"), {std::string("rock")}),
        makeCandidate(std::string("/music/c.flac"), std::string("artist"), {std::string("rock")}),
    };

    const std::vector<TrackScorer::Candidate> filtered = RadioFilters::excludeFlaggedCandidates(
        candidates, std::unordered_set<std::string>({"/music/b.flac"}));

    NT_COMPARE(filtered.size(), 2);
    NT_VERIFY(containsCandidatePath(filtered, std::string("/music/a.flac")));
    NT_VERIFY(!containsCandidatePath(filtered, std::string("/music/b.flac")));
    NT_VERIFY(containsCandidatePath(filtered, std::string("/music/c.flac")));
}

void RadioTest::radioFiltersDropNoLearnBeforeSongPooling()
{
    const std::unordered_map<std::string, TrackScorer::Affinity> byPath{
        {"/music/album.flac", makeAffinity(2, 1, 0, 100, 3, 10)},
        {"/music/compilation.flac", makeAffinity(5, 4, 1, 200, 8, 20)},
        {"/music/other.flac", makeAffinity(1, 1, 0, 50, 1, 0)},
    };
    const std::unordered_map<std::string, std::string> pathToSongKey{
        {"/music/album.flac", "mbid:shared"},
        {"/music/compilation.flac", "mbid:shared"},
        {"/music/other.flac", "mbid:other"},
    };
    const std::unordered_set<std::string> noLearn{"/music/compilation.flac"};

    const std::unordered_map<std::string, TrackScorer::Affinity> filteredAffinities =
        RadioFilters::excludeFlaggedAffinities(byPath, noLearn);
    const std::unordered_map<std::string, std::string> filteredMappings =
        RadioFilters::excludeFlaggedPathMappings(pathToSongKey, noLearn);
    const std::unordered_map<std::string, TrackScorer::Affinity> pooled =
        AffinityPool::poolBySongKey(filteredAffinities, filteredMappings);

    NT_VERIFY(!pooled.contains("/music/compilation.flac"));
    NT_COMPARE_AFFINITY(pooled.at("/music/album.flac"),
                      makeAffinity(2, 1, 0, 100, 3, 10));
    NT_COMPARE_AFFINITY(pooled.at("/music/other.flac"),
                      makeAffinity(1, 1, 0, 50, 1, 0));
}

// ---- TrackScorer -----------------------------------------------------------

void RadioTest::genreOverlapDominates()
{
    TrackScorer::SeedContext seed;
    seed.genresFolded = {"dream pop", "shoegaze"};
    seed.genreIdf = {{"dream pop", 2.0}, {"shoegaze", 2.5}};

    const TrackScorer::Scored match = TrackScorer::score(
        makeCandidate(std::string("/m"), std::string("a"),
                      {"dream pop", "shoegaze"}),
        {}, seed);
    const TrackScorer::Scored miss = TrackScorer::score(
        makeCandidate(std::string("/x"), std::string("b"), {std::string("techno")}),
        {}, seed);

    NT_VERIFY(hasComponent(match, std::string("genre")));
    NT_VERIFY(!hasComponent(miss, std::string("genre")));  // no overlap, no floor
    NT_VERIFY(componentValue(match, std::string("genre")) > 0.0);
    NT_VERIFY(match.score > miss.score);
}

void RadioTest::genreIdfSaturatesOnRareSharedGenre()
{
    // A single very rare shared genre (idf well past the 4.0 saturation point)
    // should saturate the genre component to 1.0 pre-weight: 3.0 (weight) *
    // 1.0 * 1.10 (exploration scale at the default exploration=30).
    TrackScorer::SeedContext seed;
    seed.genresFolded = {"noise"};
    seed.genreIdf = {{"noise", 6.0}};  // far above the 4.0 saturation point

    const TrackScorer::Scored scored = TrackScorer::score(
        makeCandidate(std::string("/m"), std::string("a"), {std::string("noise")}), {}, seed);

    NT_VERIFY(nt::fuzzyCompare(componentValue(scored, std::string("genre")), 3.0 * 1.0 * 1.10));
}

void RadioTest::genreIdfPartialOnBroadSharedGenre()
{
    // A single broad shared genre (idf ~= 1.8, e.g. "rock") should land well
    // short of saturation: genreScore = 1.8 / 4.0 = 0.45, real but weak.
    TrackScorer::SeedContext seed;
    seed.genresFolded = {"rock"};
    seed.genreIdf = {{"rock", 1.8}};

    const TrackScorer::Scored scored = TrackScorer::score(
        makeCandidate(std::string("/m"), std::string("a"), {std::string("rock")}), {}, seed);

    NT_VERIFY(nt::fuzzyCompare(componentValue(scored, std::string("genre")), 3.0 * 0.45 * 1.10));
}

void RadioTest::genreCrowdingDampensTagSoupMatches()
{
    TrackScorer::SeedContext seed;
    seed.genresFolded = {"electronic", "trance", "pop",
                         "jazz", "alternative"};
    seed.genreIdf = {
        {"electronic", 1.0},
        {"trance", 1.0},
        {"pop", 1.0},
        {"jazz", 1.0},
        {"alternative", 1.0},
    };

    const TrackScorer::Candidate soup =
        makeCandidate(std::string("/soup"), std::string("a"),
                      {std::string("electronic"), std::string("trance"), std::string("pop"),
                       std::string("jazz"), std::string("alternative")});
    const double damped = componentValue(TrackScorer::score(soup, {}, seed), std::string("genre"));

    TrackScorer::Weights noCrowding = TrackScorer::defaultWeights();
    noCrowding.genreCrowdingSoftLimit = 99.0;
    const double undamped = componentValue(TrackScorer::score(soup, {}, seed, noCrowding), std::string("genre"));

    NT_VERIFY(damped > 0.0);
    NT_VERIFY(damped < undamped);
    NT_VERIFY(nt::fuzzyCompare(undamped, 3.0 * 1.0 * 1.10));
}

void RadioTest::genreAbsentWithNoSharedGenres()
{
    TrackScorer::SeedContext seed;
    seed.genresFolded = {"rock"};
    seed.genreIdf = {{"rock", 2.0}};

    const TrackScorer::Scored scored = TrackScorer::score(
        makeCandidate(std::string("/m"), std::string("a"), {std::string("jazz")}), {}, seed);

    NT_VERIFY(!hasComponent(scored, std::string("genre")));
}

void RadioTest::genreAbsentWithEmptyIdfMap()
{
    // Full genre overlap, but an empty idf map (the SeedContext default) means
    // every genre resolves to IDF 0: the component must not appear.
    TrackScorer::SeedContext seed;
    seed.genresFolded = {"rock"};
    NT_VERIFY(seed.genreIdf.empty());

    const TrackScorer::Scored scored = TrackScorer::score(
        makeCandidate(std::string("/m"), std::string("a"), {std::string("rock")}), {}, seed);

    NT_VERIFY(!hasComponent(scored, std::string("genre")));
}

void RadioTest::dspClapAvailabilitySuppressesGenre()
{
    const std::unordered_map<std::int64_t, std::vector<float>> embeddings{{10, {1.0F, 0.0F}}};
    TrackScorer::SeedContext seed;
    seed.genresFolded = {"rock"};
    seed.genreIdf = {{"rock", 6.0}};
    seed.contextTempoBpm = 120.0;
    seed.contextEnergy = 0.5;
    seed.audioCentroid = {1.0F, 0.0F};
    seed.embeddingsByGroup = &embeddings;

    const TrackScorer::Candidate candidate = makeCandidate(
        std::string("/complete"), std::string("a"), {std::string("rock")}, 0, -1, false,
        {}, {}, 120.0, 0.5, 10);
    NT_VERIFY(candidate.hasValidDspClap());
    NT_VERIFY(seed.hasValidDspClap());
    NT_VERIFY(candidate.hasValidGenre());
    NT_VERIFY(seed.hasValidGenre());

    const TrackScorer::Weights effective = TrackScorer::getWeights(true);
    NT_COMPARE(effective.genreWeight, 0.0);
    NT_VERIFY(effective.tempoWeight > 0.0);
    NT_VERIFY(effective.energyWeight > 0.0);
    NT_VERIFY(effective.audioWeight > 0.0);

    const TrackScorer::Scored scored = TrackScorer::score(candidate, {}, seed);
    NT_VERIFY(!hasComponent(scored, std::string("genre")));
    NT_VERIFY(hasComponent(scored, std::string("tempo")));
    NT_VERIFY(hasComponent(scored, std::string("energy")));
    NT_VERIFY(hasComponent(scored, std::string("audio")));
}

void RadioTest::poorRatingCountsLessThanNone()
{
    const TrackScorer::SeedContext seed;
    const auto scoreFor = [&](int rating) {
        return TrackScorer::score(makeCandidate("/song", "a", {}, 0, rating, rating >= 0), {}, seed).score;
    };
    NT_COMPARE(TrackScorer::ratingSignal(100), 1.0);
    NT_COMPARE(TrackScorer::ratingSignal(60), 0.6);
    NT_COMPARE(TrackScorer::ratingSignal(50), 0.0);
    NT_COMPARE(TrackScorer::ratingSignal(0), -1.0);
    NT_VERIFY(scoreFor(20) < scoreFor(40));
    NT_VERIFY(scoreFor(40) < scoreFor(-1));
    NT_VERIFY(scoreFor(-1) < scoreFor(60));
    NT_VERIFY(scoreFor(60) < scoreFor(100));

    const TrackScorer::Scored poor = TrackScorer::score(makeCandidate("/song", "a", {}, 0, 20, true), {}, seed);
    const std::string reason = ReasonText::sentence(poor.components);
    NT_VERIFY2(reason.contains("a low rating") && !reason.contains("highly"), reason);
}

void RadioTest::genreFallbackActivatesWhenDspClapIsIncomplete()
{
    // The candidate has neither a complete scalar pair nor a CLAP vector in
    // the session map. Tags are the fallback and partial DSP must not leak
    // into the score.
    const std::unordered_map<std::int64_t, std::vector<float>> embeddings{{10, {1.0F, 0.0F}}};
    TrackScorer::SeedContext seed;
    seed.genresFolded = {"rock"};
    seed.genreIdf = {{"rock", 6.0}};
    seed.contextTempoBpm = 120.0;
    seed.contextEnergy = 0.5;
    seed.audioCentroid = {1.0F, 0.0F};
    seed.embeddingsByGroup = &embeddings;

    const TrackScorer::Candidate candidate = makeCandidate(
        std::string("/missing-vector"), std::string("a"), {std::string("rock")}, 0, -1, false,
        {}, {}, 120.0, -1.0, 11);
    NT_VERIFY(candidate.hasValidDspClap());
    NT_VERIFY(seed.hasValidDspClap());

    const TrackScorer::Weights effective = TrackScorer::getWeights(false);
    NT_VERIFY(effective.genreWeight > 0.0);
    NT_COMPARE(effective.tempoWeight, 0.0);
    NT_COMPARE(effective.energyWeight, 0.0);
    NT_COMPARE(effective.audioWeight, 0.0);

    const TrackScorer::Scored scored = TrackScorer::score(candidate, {}, seed);
    NT_VERIFY(hasComponent(scored, std::string("genre")));
    NT_VERIFY(!hasComponent(scored, std::string("tempo")));
    NT_VERIFY(!hasComponent(scored, std::string("energy")));
    NT_VERIFY(!hasComponent(scored, std::string("audio")));
}

void RadioTest::mixedDspClapAvailabilityFallsBackToGenre()
{
    TrackScorer::SeedContext seed;
    seed.genresFolded = {"rock"};
    seed.genreIdf = {{"rock", 6.0}};

    const TrackScorer::Candidate incomplete = makeCandidate(
        std::string("/missing-context"), std::string("a"), {std::string("rock")}, 0, -1, false,
        {}, {}, 120.0, 0.5, 10);
    NT_VERIFY(incomplete.hasValidDspClap());
    NT_VERIFY(!seed.hasValidDspClap());
    NT_VERIFY(incomplete.hasValidGenre());

    const TrackScorer::Scored scored = TrackScorer::score(incomplete, {}, seed);
    NT_VERIFY(hasComponent(scored, std::string("genre")));
    NT_VERIFY(!hasComponent(scored, std::string("tempo")));
    NT_VERIFY(!hasComponent(scored, std::string("audio")));

    TrackScorer::Candidate placeholders = incomplete;
    placeholders.genresFolded = {"Unknown", "untagged"};
    NT_VERIFY(!placeholders.hasValidGenre());
}

void RadioTest::scoringWeightsJsonOverridesDefaults()
{
    std::string error;
    const TrackScorer::Weights weights = TrackScorer::weightsFromJson(
        R"({"ratingWeight":0.75,"genreWeight":2.0,"tempoWeight":0.9,"energyWeight":1.1,"audioWeight":1.3,"skipPenalty":-3.5,"genreCrowdingSoftLimit":2})",
        &error);
    NT_VERIFY(error.empty());
    NT_VERIFY(nt::fuzzyCompare(weights.ratingWeight, 0.75));
    NT_VERIFY(nt::fuzzyCompare(weights.genreWeight, 2.0));
    NT_VERIFY(nt::fuzzyCompare(weights.tempoWeight, 0.9));
    NT_VERIFY(nt::fuzzyCompare(weights.energyWeight, 1.1));
    NT_VERIFY(nt::fuzzyCompare(weights.audioWeight, 1.3));
    NT_VERIFY(nt::fuzzyCompare(weights.skipPenalty, -3.5));
    NT_VERIFY(nt::fuzzyCompare(weights.genreCrowdingSoftLimit, 2.0));

    TrackScorer::SeedContext seed;
    const TrackScorer::Scored scored = TrackScorer::score(
        makeCandidate(std::string("/rated"), std::string("a"), {}, 0, 100), {}, seed, weights);
    NT_VERIFY(nt::fuzzyCompare(componentValue(scored, std::string("rating")), 0.75));

    const TrackScorer::Weights fallback = TrackScorer::weightsFromJson("{", &error);
    NT_VERIFY(!error.empty());
    NT_VERIFY(nt::fuzzyCompare(fallback.ratingWeight, TrackScorer::defaultWeights().ratingWeight));
}

void RadioTest::scoringWeightsJsonRoundTripsAllFields()
{
    TrackScorer::Weights weights;
    weights.genreWeight = 2.5;
    weights.genreIdfSaturation = 3.5;
    weights.genreCrowdingSoftLimit = 2.0;
    weights.eraWeight = 0.75;
    weights.eraSpanYears = 12.0;
    weights.tempoWeight = 0.55;
    weights.energyWeight = 0.65;
    weights.audioWeight = 1.3;
    weights.ratingWeight = 0.6;
    weights.userRatingBoost = 1.4;
    weights.historyWeight = 1.2;
    weights.historySaturation = 25.0;
    weights.noveltyWeight = 0.9;
    weights.noveltyZeroAt = 8.0;
    weights.recencyPenalty = -1.5;
    weights.recencyHalfLifeDays = 10.0;
    weights.skipPenalty = -3.0;
    weights.sameArtistPenalty = -0.4;

    std::string error;
    const TrackScorer::Weights roundTrip = TrackScorer::weightsFromJson(
        TrackScorer::weightsToJson(weights), &error);
    NT_VERIFY(error.empty());
    NT_VERIFY(nt::fuzzyCompare(roundTrip.genreWeight, weights.genreWeight));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.genreIdfSaturation, weights.genreIdfSaturation));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.genreCrowdingSoftLimit, weights.genreCrowdingSoftLimit));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.eraWeight, weights.eraWeight));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.eraSpanYears, weights.eraSpanYears));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.tempoWeight, weights.tempoWeight));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.energyWeight, weights.energyWeight));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.audioWeight, weights.audioWeight));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.ratingWeight, weights.ratingWeight));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.userRatingBoost, weights.userRatingBoost));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.historyWeight, weights.historyWeight));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.historySaturation, weights.historySaturation));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.noveltyWeight, weights.noveltyWeight));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.noveltyZeroAt, weights.noveltyZeroAt));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.recencyPenalty, weights.recencyPenalty));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.recencyHalfLifeDays, weights.recencyHalfLifeDays));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.skipPenalty, weights.skipPenalty));
    NT_VERIFY(nt::fuzzyCompare(roundTrip.sameArtistPenalty, weights.sameArtistPenalty));
}

void RadioTest::scoringWeightSpecsRoundTripThroughJson()
{
    const std::vector<TrackScorer::WeightSpec> specs = TrackScorer::weightSpecs();
    TrackScorer::Weights weights = TrackScorer::defaultWeights();
    for (const TrackScorer::WeightSpec &spec : specs) {
        NT_VERIFY(!spec.key.empty());
        NT_VERIFY(!spec.label.empty());
        NT_VERIFY(!spec.tooltip.empty());
        NT_VERIFY(spec.minimum <= spec.defaultValue);
        NT_VERIFY(spec.defaultValue <= spec.maximum);
        double current = 0.0;
        NT_VERIFY(TrackScorer::weightValue(weights, spec.key, &current));
        NT_VERIFY(nt::fuzzyCompare(current, spec.defaultValue));
        const double adjusted = spec.maximum <= 0.0 ? spec.maximum : spec.minimum;
        NT_VERIFY(TrackScorer::setWeightValue(weights, spec.key, adjusted));
    }

    const auto parsedJson = muzaiten::native::parseJsonObject(TrackScorer::weightsToJson(weights));
    NT_VERIFY(parsedJson.has_value());
    const Json &json = *parsedJson;
    NT_COMPARE(json.size(), specs.size());
    std::string error;
    const TrackScorer::Weights roundTrip = TrackScorer::weightsFromJson(TrackScorer::weightsToJson(weights), &error);
    NT_VERIFY(error.empty());
    for (const TrackScorer::WeightSpec &spec : specs) {
        double expected = 0.0;
        double actual = 0.0;
        NT_VERIFY(TrackScorer::weightValue(weights, spec.key, &expected));
        NT_VERIFY(TrackScorer::weightValue(roundTrip, spec.key, &actual));
        NT_VERIFY(muzaiten::native::hasField(json, spec.key));
        NT_VERIFY(nt::fuzzyCompare(muzaiten::native::getDouble(json, spec.key), expected));
        NT_VERIFY(nt::fuzzyCompare(expected, actual));
    }
}

void RadioTest::genreWeightSpecsAreMarkedFallbackOnly()
{
    const std::vector<TrackScorer::WeightSpec> specs = TrackScorer::weightSpecs();
    NT_COMPARE(specs.size(), 18);

    const std::unordered_set<std::string> fallbackKeys{
        "genreWeight",
        "genreIdfSaturation",
        "genreCrowdingSoftLimit",
    };
    std::unordered_set<std::string> markedFallbackKeys;
    for (const TrackScorer::WeightSpec &spec : specs) {
        NT_COMPARE(spec.fallbackOnly, fallbackKeys.contains(spec.key));
        if (spec.fallbackOnly) {
            markedFallbackKeys.insert(spec.key);
        }
    }
    NT_COMPARE(markedFallbackKeys, fallbackKeys);
}

void RadioTest::scoringWeightsJsonRejectsUnknownAndInvalidFields()
{
    std::string error;
    TrackScorer::weightsFromJson(R"({"unknownWeight":1.0})", &error);
    NT_VERIFY((error.find("unknownWeight") != std::string::npos));

    TrackScorer::weightsFromJson(R"({"genreWeight":"loud"})", &error);
    NT_VERIFY((error.find("genreWeight") != std::string::npos));

    TrackScorer::weightsFromJson(R"({"recencyPenalty":1.0})", &error);
    NT_VERIFY((error.find("recencyPenalty") != std::string::npos));

    TrackScorer::weightsFromJson(R"({"energyWeight":-0.1})", &error);
    NT_VERIFY((error.find("energyWeight") != std::string::npos));

    TrackScorer::weightsFromJson(R"({"audioWeight":-0.1})", &error);
    NT_VERIFY((error.find("audioWeight") != std::string::npos));

    // Rejection is all-or-nothing: a valid key before the failing one must not
    // survive into the returned weights.
    const TrackScorer::Weights partial =
        TrackScorer::weightsFromJson(R"({"genreWeight":9.0,"skipPenalty":1.0})", &error);
    NT_VERIFY((error.find("skipPenalty") != std::string::npos));
    NT_VERIFY(nt::fuzzyCompare(partial.genreWeight, TrackScorer::defaultWeights().genreWeight));
}

void RadioTest::weightLearnerLearnsDirectionalMultipliers()
{
    std::vector<WeightLearner::Sample> samples;
    for (int i = 0; i < 40; ++i) {
        samples.push_back(learnerSample(true, {
            {"genre", 1.0},
            {"rating", 0.0},
            {"tempo", 0.5},
        }));
    }
    for (int i = 0; i < 200; ++i) {
        samples.push_back(learnerSample(false, {
            {"genre", 0.0},
            {"rating", 1.0},
            {"tempo", 0.5},
        }));
    }

    const WeightLearner::Result result = WeightLearner::learn(samples);
    NT_VERIFY2(result.ok, result.error.c_str());
    NT_COMPARE(result.sampleCount, 240);
    NT_COMPARE(result.positiveLabels, 40);
    NT_VERIFY(learnedMultiplier(result, std::string("genre")) < 1.0);
    NT_VERIFY(learnedMultiplier(result, std::string("rating")) > 1.0);
    NT_VERIFY(std::abs(learnedMultiplier(result, std::string("tempo")) - 1.0) < 0.10);
}

void RadioTest::weightLearnerStrengthensVindicatedPenalties()
{
    // Skipped picks carried a strong (negative) recency contribution: the
    // penalty warned and the pick happened anyway. The suggestion must make
    // that penalty STRONGER (larger magnitude, still negative), not weaker.
    std::vector<WeightLearner::Sample> samples;
    for (int i = 0; i < 40; ++i) {
        samples.push_back(learnerSample(true, {{"recency", -1.5}}));
    }
    for (int i = 0; i < 200; ++i) {
        samples.push_back(learnerSample(false, {{"recency", 0.0}}));
    }

    const WeightLearner::Result result = WeightLearner::learn(samples);
    NT_VERIFY2(result.ok, result.error.c_str());
    NT_VERIFY(learnedMultiplier(result, std::string("recency")) > 1.0);
    NT_VERIFY(result.suggestedWeights.recencyPenalty
            < TrackScorer::defaultWeights().recencyPenalty);
    NT_VERIFY(result.suggestedWeights.recencyPenalty <= 0.0);
}

void RadioTest::weightLearnerWeakensUselessPenalties()
{
    // The penalized tracks were the ones the user LISTENED to; skips came
    // from unpenalized picks. The penalty is suppressing the wrong tracks
    // and must shrink toward zero while staying non-positive.
    std::vector<WeightLearner::Sample> samples;
    for (int i = 0; i < 40; ++i) {
        samples.push_back(learnerSample(true, {{"skips", 0.0}}));
    }
    for (int i = 0; i < 200; ++i) {
        samples.push_back(learnerSample(false, {{"skips", -1.0}}));
    }

    const WeightLearner::Result result = WeightLearner::learn(samples);
    NT_VERIFY2(result.ok, result.error.c_str());
    NT_VERIFY(learnedMultiplier(result, std::string("skips")) < 1.0);
    NT_VERIFY(result.suggestedWeights.skipPenalty
            > TrackScorer::defaultWeights().skipPenalty);
    NT_VERIFY(result.suggestedWeights.skipPenalty <= 0.0);
}

void RadioTest::weightLearnerDataPreservesPenaltyGradientSign()
{
    const TrackScorer::Weights defaults = TrackScorer::defaultWeights();
    const std::string weightsJson = TrackScorer::weightsToJson(defaults);

    const auto runScenario = [&](bool penalizedSkipped) {
        nt::TempDir dir;
        NT_VERIFY(dir.isValid());
        const std::string historyPath = dir.filePathString("history.sqlite");
        {
            ListenHistoryStore store(historyPath);
            NT_VERIFY(store.isOpen());
            NT_VERIFY(store.beginBatch());
            for (int i = 0; i < 60; ++i) {
                Track track;
                track.path = std::string("/music/penalized-") + std::to_string(i) + ".flac";
                track.title = std::string("Penalized ") + std::to_string(i) + "";
                track.artistName = "Artist";
                track.durationMs = 240000;
                const std::int64_t pickAt = 10000 + i * 100;
                ListenHistoryStore::RadioPickEvent pick;
                pick.occurredAtSecs = pickAt;
                pick.sessionKind = "track";
                pick.track = track;
                pick.score = -3.0;
                pick.weightsJson = weightsJson;
                pick.components = {
                    {"recency", defaults.recencyPenalty * 0.8},
                    {"skips", defaults.skipPenalty * 0.6},
                    {"same-artist", defaults.sameArtistPenalty},
                };
                NT_VERIFY(store.recordRadioPick(pick) > 0);

                ListenHistoryStore::PlayEvent play;
                play.startedAtSecs = pickAt + 10;
                play.endedAtSecs = pickAt + (penalizedSkipped ? 20 : 250);
                play.playedMs = penalizedSkipped ? 10000 : 240000;
                play.durationMs = 240000;
                play.outcome = penalizedSkipped ? "skipped" : "finished";
                play.source = "radio";
                play.sessionId = "sess-1";
                play.track = track;
                NT_VERIFY(store.recordPlayEvent(play) > 0);
            }
            for (int i = 0; i < 180; ++i) {
                Track track;
                track.path = std::string("/music/clean-") + std::to_string(i) + ".flac";
                track.title = std::string("Clean ") + std::to_string(i) + "";
                track.artistName = "Other";
                track.durationMs = 240000;
                const std::int64_t pickAt = 50000 + i * 100;
                ListenHistoryStore::RadioPickEvent pick;
                pick.occurredAtSecs = pickAt;
                pick.sessionKind = "track";
                pick.track = track;
                pick.score = 1.0;
                pick.weightsJson = weightsJson;
                pick.components = {
                    {"genre", defaults.genreWeight * 0.5},
                };
                NT_VERIFY(store.recordRadioPick(pick) > 0);

                const bool cleanSkipped = !penalizedSkipped && (i < 40);
                ListenHistoryStore::PlayEvent play;
                play.startedAtSecs = pickAt + 10;
                play.endedAtSecs = pickAt + (cleanSkipped ? 20 : 250);
                play.playedMs = cleanSkipped ? 10000 : 240000;
                play.durationMs = 240000;
                play.outcome = cleanSkipped ? "skipped" : "finished";
                play.source = "radio";
                play.sessionId = "sess-1";
                play.track = track;
                NT_VERIFY(store.recordPlayEvent(play) > 0);
            }
            NT_VERIFY(store.commitBatch());
        }

        WeightLearnerData::LoadResult loaded;
        {
            auto db = muzaiten::native::SqliteDb::open(historyPath);
            NT_VERIFY(db.has_value());
            loaded = WeightLearnerData::loadSamples(*db);
        }
        NT_VERIFY2(loaded.error.empty(), loaded.error.c_str());
        NT_COMPARE(loaded.samples.size(), std::size_t(240));

        // Penalty features extracted from negative TrackScorer contributions
        // must remain negative so logistic regression updates penalties in the
        // mathematically correct direction.
        NT_VERIFY(mapVal(loaded.samples.front().features, std::string("recency")) < 0.0);
        NT_VERIFY(mapVal(loaded.samples.front().features, std::string("skips")) < 0.0);
        NT_VERIFY(mapVal(loaded.samples.front().features, std::string("same-artist")) < 0.0);

        const WeightLearner::Result learned = WeightLearner::learn(loaded.samples);
        NT_VERIFY2(learned.ok, learned.error.c_str());
        if (penalizedSkipped) {
            NT_VERIFY(learnedMultiplier(learned, std::string("recency")) > 1.0);
            NT_VERIFY(learnedMultiplier(learned, std::string("skips")) > 1.0);
            NT_VERIFY(learnedMultiplier(learned, std::string("same-artist")) > 1.0);
            NT_VERIFY(learned.suggestedWeights.recencyPenalty < defaults.recencyPenalty);
            NT_VERIFY(learned.suggestedWeights.skipPenalty < defaults.skipPenalty);
            NT_VERIFY(learned.suggestedWeights.sameArtistPenalty < defaults.sameArtistPenalty);
        } else {
            NT_VERIFY(learnedMultiplier(learned, std::string("recency")) < 1.0);
            NT_VERIFY(learnedMultiplier(learned, std::string("skips")) < 1.0);
            NT_VERIFY(learnedMultiplier(learned, std::string("same-artist")) < 1.0);
            NT_VERIFY(learned.suggestedWeights.recencyPenalty > defaults.recencyPenalty);
            NT_VERIFY(learned.suggestedWeights.skipPenalty > defaults.skipPenalty);
            NT_VERIFY(learned.suggestedWeights.sameArtistPenalty > defaults.sameArtistPenalty);
            NT_VERIFY(learned.suggestedWeights.recencyPenalty <= 0.0);
            NT_VERIFY(learned.suggestedWeights.skipPenalty <= 0.0);
            NT_VERIFY(learned.suggestedWeights.sameArtistPenalty <= 0.0);
        }
    };

    runScenario(/*penalizedSkipped=*/true);
    runScenario(/*penalizedSkipped=*/false);
}

void RadioTest::weightLearnerIgnoresPlaysCutShort()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string historyPath = dir.filePathString("history.sqlite");
    {
        ListenHistoryStore store(historyPath);
        NT_VERIFY(store.isOpen());
        const auto record = [&](const std::string &outcome, std::int64_t playedMs) {
            static int next = 0;
            Track track;
            track.path = "/music/cut-short-" + std::to_string(next) + ".flac";
            track.title = "Song " + std::to_string(next);
            track.artistName = "Artist";
            track.durationMs = 240000;
            const std::int64_t at = 10000 + 1000 * next++;
            ListenHistoryStore::RadioPickEvent pick;
            pick.occurredAtSecs = at;
            pick.sessionKind = "track";
            pick.track = track;
            pick.weightsJson = TrackScorer::weightsToJson(TrackScorer::defaultWeights());
            pick.components = {{"genre", 1.0}};
            NT_VERIFY(store.recordRadioPick(pick) > 0);
            ListenHistoryStore::PlayEvent play;
            play.startedAtSecs = at + 10;
            play.endedAtSecs = at + 10 + playedMs / 1000;
            play.playedMs = playedMs;
            play.durationMs = track.durationMs;
            play.outcome = outcome;
            play.source = "radio";
            play.sessionId = "session";
            play.track = track;
            NT_VERIFY(store.recordPlayEvent(play) > 0);
        };
        // Clear answers: heard to the end, heard long enough, skipped early.
        record("finished", 240000);
        record("session_end", 200000);
        record("skipped", 5000);
        // The player was closed or stopped, or another song was chosen.
        for (const char *outcome : {"session_end", "stopped", "navigated"}) record(outcome, 5000);
    }
    auto db = muzaiten::native::SqliteDb::open(historyPath);
    NT_VERIFY(db.has_value());
    const auto loaded = WeightLearnerData::loadSamples(*db);
    NT_VERIFY2(loaded.error.empty(), loaded.error);
    NT_COMPARE(loaded.playSamples, 3);
    NT_COMPARE(std::ranges::count_if(loaded.samples, [](const auto &sample) { return sample.earlySkip; }), 1);
}

void RadioTest::weightLearnerIsDeterministic()
{
    std::vector<WeightLearner::Sample> samples;
    for (int i = 0; i < 30; ++i) {
        samples.push_back(learnerSample(true, {{"audio", 1.0}}));
    }
    for (int i = 0; i < 200; ++i) {
        samples.push_back(learnerSample(false, {{"audio", 0.0},
                                                {"novelty", 1.0}}));
    }

    const WeightLearner::Result first = WeightLearner::learn(samples);
    const WeightLearner::Result second = WeightLearner::learn(samples);
    NT_VERIFY(first.ok);
    NT_VERIFY(second.ok);
    NT_COMPARE(first.suggestedWeightsJson, second.suggestedWeightsJson);
    NT_COMPARE(first.components.size(), second.components.size());
    for (std::size_t i = 0; i < first.components.size(); ++i) {
        NT_COMPARE(first.components.at(i).componentName, second.components.at(i).componentName);
        NT_VERIFY(nt::fuzzyCompare(first.components.at(i).multiplier, second.components.at(i).multiplier));
    }
}

void RadioTest::weightLearnerClampsExtremeSuggestions()
{
    std::vector<WeightLearner::Sample> samples;
    for (int i = 0; i < 60; ++i) {
        samples.push_back(learnerSample(true, {{"genre", 1.0},
                                               {"rating", 0.0}}));
    }
    for (int i = 0; i < 200; ++i) {
        samples.push_back(learnerSample(false, {{"genre", 0.0},
                                                {"rating", 1.0}}));
    }

    WeightLearner::Options options;
    options.iterations = 5000;
    options.l2Lambda = 0.0;
    const WeightLearner::Result result = WeightLearner::learn(samples, options);
    NT_VERIFY2(result.ok, result.error.c_str());
    NT_VERIFY(nt::fuzzyCompare(learnedMultiplier(result, std::string("genre")), 0.25));
    NT_VERIFY(nt::fuzzyCompare(learnedMultiplier(result, std::string("rating")), 4.0));
    NT_VERIFY(nt::fuzzyCompare(result.suggestedWeights.genreWeight,
                          TrackScorer::defaultWeights().genreWeight * 0.25));
    NT_VERIFY(nt::fuzzyCompare(result.suggestedWeights.ratingWeight,
                          TrackScorer::defaultWeights().ratingWeight * 4.0));
}

void RadioTest::weightLearnerRefusesSparseData()
{
    std::vector<WeightLearner::Sample> samples;
    samples.push_back(learnerSample(true, {{"genre", 1.0}}));
    const WeightLearner::Result tooFew = WeightLearner::learn(samples);
    NT_VERIFY(!tooFew.ok);
    NT_VERIFY((tooFew.error.find("have 1, need 200") != std::string::npos));

    samples.clear();
    for (int i = 0; i < 200; ++i) {
        samples.push_back(learnerSample(false, {{"genre", 0.5}}));
    }
    const WeightLearner::Result noSkips = WeightLearner::learn(samples);
    NT_VERIFY(!noSkips.ok);
    NT_VERIFY(noSkips.error.find("have 0, need 20") != std::string::npos);
}

void RadioTest::weightLearnerRefusesSkipsWithoutAPattern()
{
    std::mt19937 rng(7);
    const auto unit = [&] { return static_cast<double>(rng()) / 4294967296.0; };
    std::vector<WeightLearner::Sample> chance;
    std::vector<WeightLearner::Sample> taste;
    for (int i = 0; i < 500; ++i) {
        const double genre = 3.0 * unit();
        const std::unordered_map<std::string, double> features{
            {"genre", genre}, {"rating", 1.5 * unit()}, {"history", unit()}, {"recency", -2.0 * unit()}};
        const double roll = unit();
        chance.push_back({features, roll < 0.3});
        taste.push_back({features, roll < 0.6 - 0.2 * genre});
    }

    const WeightLearner::Result refused = WeightLearner::learn(chance);
    NT_VERIFY(!refused.ok);
    NT_VERIFY2(refused.error.contains("do not follow a pattern"), refused.error);

    // The same picks without the check, which is what the check is for.
    WeightLearner::Options unchecked;
    unchecked.requireEvidence = false;
    NT_VERIFY(WeightLearner::learn(chance, unchecked).ok);

    const WeightLearner::Result learned = WeightLearner::learn(taste);
    NT_VERIFY2(learned.ok, learned.error);
    NT_VERIFY(learned.heldOutGain > learned.heldOutError);
    NT_VERIFY(learnedMultiplier(learned, std::string("genre")) > 1.0);
}

void RadioTest::weightLearnerScalesSamplesByWeight()
{
    // Baseline: skips carried a genre signal, listens did not.
    std::vector<WeightLearner::Sample> baseline;
    for (int i = 0; i < 40; ++i) {
        baseline.push_back(learnerSample(true, {{"genre", 1.0}}));
    }
    for (int i = 0; i < 200; ++i) {
        baseline.push_back(learnerSample(false, {{"genre", 0.0}}));
    }
    const WeightLearner::Result alone = WeightLearner::learn(baseline);
    NT_VERIFY2(alone.ok, alone.error.c_str());

    // Mirror every sample with the opposite label; the mirrors contradict the
    // baseline exactly, so at full weight they cancel the genre signal.
    auto mirrored = [&baseline](double weight) {
        std::vector<WeightLearner::Sample> samples = baseline;
        for (const WeightLearner::Sample &sample : baseline) {
            WeightLearner::Sample mirror = sample;
            mirror.earlySkip = !sample.earlySkip;
            mirror.weight = weight;
            samples.push_back(mirror);
        }
        return samples;
    };

    // Weightless mirrors leave the fit exactly as it was, even though they
    // are counted as samples and as positive labels.
    const WeightLearner::Result ignored = WeightLearner::learn(mirrored(0.0));
    NT_VERIFY2(ignored.ok, ignored.error.c_str());
    NT_COMPARE(ignored.sampleCount, 480);
    NT_COMPARE(ignored.positiveLabels, 240);
    NT_COMPARE(ignored.suggestedWeightsJson, alone.suggestedWeightsJson);

    // Full-weight mirrors cancel the signal; half-weight mirrors only dilute it.
    // Cancelled skips have no pattern, so only an unchecked fit suggests anything.
    WeightLearner::Options unchecked;
    unchecked.requireEvidence = false;
    const WeightLearner::Result cancelled = WeightLearner::learn(mirrored(1.0), unchecked);
    const WeightLearner::Result diluted = WeightLearner::learn(mirrored(0.5));
    NT_VERIFY2(cancelled.ok, cancelled.error.c_str());
    NT_VERIFY2(diluted.ok, diluted.error.c_str());
    const double aloneGenre = learnedMultiplier(alone, std::string("genre"));
    const double dilutedGenre = learnedMultiplier(diluted, std::string("genre"));
    const double cancelledGenre = learnedMultiplier(cancelled, std::string("genre"));
    NT_VERIFY(aloneGenre < 1.0);
    NT_VERIFY(std::abs(cancelledGenre - 1.0) < 0.01);
    NT_VERIFY(aloneGenre < dilutedGenre);
    NT_VERIFY(dilutedGenre < cancelledGenre);
}

void RadioTest::eraDecaysWithYearGap()
{
    TrackScorer::SeedContext seed;
    seed.year = 2000;

    const double same = componentValue(
        TrackScorer::score(makeCandidate(std::string("/a"), std::string("a"), {}, 2000), {}, seed),
        std::string("era"));
    const double near = componentValue(
        TrackScorer::score(makeCandidate(std::string("/b"), std::string("b"), {}, 2015), {}, seed),
        std::string("era"));
    const TrackScorer::Scored farScored =
        TrackScorer::score(makeCandidate(std::string("/c"), std::string("c"), {}, 2031), {}, seed);

    NT_VERIFY(nt::fuzzyCompare(same, 1.0));
    NT_VERIFY(nt::fuzzyCompare(near, 0.5));
    NT_VERIFY(!hasComponent(farScored, std::string("era")));  // capped at 30 years → 0
}

void RadioTest::tempoAndEnergyUseSonicProximity()
{
    const std::unordered_map<std::int64_t, std::vector<float>> embeddings{{1, {1.0F, 0.0F}}};
    TrackScorer::SeedContext seed;
    seed.contextTempoBpm = 120.0;
    seed.contextEnergy = 0.75;
    seed.audioCentroid = {1.0F, 0.0F};
    seed.embeddingsByGroup = &embeddings;

    TrackScorer::Weights weights = TrackScorer::defaultWeights();
    weights.tempoWeight = 0.4;
    weights.energyWeight = 0.6;

    const TrackScorer::Scored adjacent = TrackScorer::score(
        makeCandidate(std::string("/near"), std::string("a"), {}, 0, -1, false,
                      std::string("album"), std::string("song"), 150.0, 0.25, 1),
        {}, seed, weights);
    NT_VERIFY(nt::fuzzyCompare(componentValue(adjacent, std::string("tempo")),
                           0.4 * (1.0 - std::log2(1.25))));
    NT_VERIFY(nt::fuzzyCompare(componentValue(adjacent, std::string("energy")), 0.6 * 0.5));

    const TrackScorer::Scored exact = TrackScorer::score(
        makeCandidate(std::string("/exact"), std::string("a"), {}, 0, -1, false,
                      std::string("album"), std::string("song"), 120.0, 0.75, 1),
        {}, seed, weights);
    NT_VERIFY(nt::fuzzyCompare(componentValue(exact, std::string("tempo")), 0.4));
    NT_VERIFY(nt::fuzzyCompare(componentValue(exact, std::string("energy")), 0.6));

    const TrackScorer::Scored distant = TrackScorer::score(
        makeCandidate(std::string("/far"), std::string("a"), {}, 0, -1, false,
                      std::string("album"), std::string("song"), 480.0, 1.9, 1),
        {}, seed, weights);
    NT_VERIFY(!hasComponent(distant, std::string("tempo")));
    NT_VERIFY(!hasComponent(distant, std::string("energy")));

    // Tempo estimation can fold an otherwise matching rhythm to a half or
    // double octave. Those estimates must score as exact tempo matches.
    seed.contextTempoBpm = 85.0;
    const TrackScorer::Scored sameOctave = TrackScorer::score(
        makeCandidate(std::string("/85"), std::string("a"), {}, 0, -1, false,
                      std::string("album"), std::string("song"), 85.0, 0.75, 1),
        {}, seed, weights);
    const TrackScorer::Scored nearby = TrackScorer::score(
        makeCandidate(std::string("/95"), std::string("a"), {}, 0, -1, false,
                      std::string("album"), std::string("song"), 95.0, 0.75, 1),
        {}, seed, weights);
    const TrackScorer::Scored doubleOctave = TrackScorer::score(
        makeCandidate(std::string("/170"), std::string("a"), {}, 0, -1, false,
                      std::string("album"), std::string("song"), 170.0, 0.75, 1),
        {}, seed, weights);
    const double sameTempo = componentValue(sameOctave, std::string("tempo"));
    const double nearbyTempo = componentValue(nearby, std::string("tempo"));
    const double doubleOctaveTempo = componentValue(doubleOctave, std::string("tempo"));
    NT_VERIFY(sameTempo > nearbyTempo);
    NT_VERIFY(nearbyTempo > 0.0);
    NT_VERIFY(nt::fuzzyCompare(doubleOctaveTempo, sameTempo));

    seed.contextTempoBpm = 90.0;
    const TrackScorer::Scored halfOctave = TrackScorer::score(
        makeCandidate(std::string("/45"), std::string("a"), {}, 0, -1, false,
                      std::string("album"), std::string("song"), 45.0, 0.75),
        {}, seed, weights);
    NT_VERIFY(nt::fuzzyCompare(componentValue(halfOctave, std::string("tempo")), 0.4));
}

void RadioTest::unknownTempoOrEnergyYieldsNoComponent()
{
    TrackScorer::SeedContext knownContext;
    knownContext.contextTempoBpm = 120.0;
    knownContext.contextEnergy = 0.5;

    const TrackScorer::Scored unknownCandidate = TrackScorer::score(
        makeCandidate(std::string("/unknown"), std::string("a"), {}), {}, knownContext);
    NT_VERIFY(!hasComponent(unknownCandidate, std::string("tempo")));
    NT_VERIFY(!hasComponent(unknownCandidate, std::string("energy")));

    TrackScorer::SeedContext unknownContext;
    const TrackScorer::Scored knownCandidate = TrackScorer::score(
        makeCandidate(std::string("/known"), std::string("a"), {}, 0, -1, false,
                      std::string("album"), std::string("song"), 120.0, 0.5),
        {}, unknownContext);
    NT_VERIFY(!hasComponent(knownCandidate, std::string("tempo")));
    NT_VERIFY(!hasComponent(knownCandidate, std::string("energy")));
}

void RadioTest::audioComponentUsesEmbeddingCosine()
{
    const std::unordered_map<std::int64_t, std::vector<float>> embeddings{
        {10, std::vector<float>{1.0F, 0.0F}},
        {11, std::vector<float>{0.6F, 0.8F}},
        {12, std::vector<float>{-1.0F, 0.0F}},
    };
    TrackScorer::SeedContext seed;
    seed.contextTempoBpm = 120.0;
    seed.contextEnergy = 0.5;
    seed.audioCentroid = {1.0F, 0.0F};
    seed.embeddingsByGroup = &embeddings;

    TrackScorer::Weights weights = TrackScorer::defaultWeights();
    weights.audioWeight = 2.0;

    TrackScorer::Candidate same = makeCandidate(std::string("/same"), std::string("a"), {}, 0, -1, false,
                                                  {}, {}, 120.0, 0.5, 10);
    TrackScorer::Candidate near = makeCandidate(std::string("/near"), std::string("b"), {}, 0, -1, false,
                                                  {}, {}, 120.0, 0.5, 11);
    TrackScorer::Candidate inverse = makeCandidate(std::string("/inverse"), std::string("c"), {}, 0, -1, false,
                                                     {}, {}, 120.0, 0.5, 12);

    const TrackScorer::Scored sameScored = TrackScorer::score(same, {}, seed, weights);
    NT_VERIFY(nt::fuzzyCompare(componentValue(sameScored, std::string("audio")), 2.0));

    const TrackScorer::Scored nearScored = TrackScorer::score(near, {}, seed, weights);
    NT_VERIFY(std::abs(componentValue(nearScored, std::string("audio")) - 1.2) < 0.000001);

    const TrackScorer::Scored inverseScored = TrackScorer::score(inverse, {}, seed, weights);
    NT_VERIFY(!hasComponent(inverseScored, std::string("audio")));
}

void RadioTest::unknownAudioEmbeddingYieldsNoComponent()
{
    const std::unordered_map<std::int64_t, std::vector<float>> embeddings{
        {10, std::vector<float>{1.0F, 0.0F}},
        {11, std::vector<float>{1.0F}},
    };
    TrackScorer::Candidate candidate = makeCandidate(std::string("/known"), std::string("a"), {});
    candidate.contentGroupId = 10;

    TrackScorer::SeedContext noCentroid;
    noCentroid.embeddingsByGroup = &embeddings;
    NT_VERIFY(!hasComponent(TrackScorer::score(candidate, {}, noCentroid), std::string("audio")));

    TrackScorer::SeedContext noLookup;
    noLookup.audioCentroid = {1.0F, 0.0F};
    NT_VERIFY(!hasComponent(TrackScorer::score(candidate, {}, noLookup), std::string("audio")));

    TrackScorer::SeedContext knownContext;
    knownContext.audioCentroid = {1.0F, 0.0F};
    knownContext.embeddingsByGroup = &embeddings;
    TrackScorer::Candidate missing = makeCandidate(std::string("/missing"), std::string("b"), {});
    missing.contentGroupId = 999;
    NT_VERIFY(!hasComponent(TrackScorer::score(missing, {}, knownContext), std::string("audio")));

    TrackScorer::Candidate mismatched = makeCandidate(std::string("/mismatch"), std::string("c"), {});
    mismatched.contentGroupId = 11;
    NT_VERIFY(!hasComponent(TrackScorer::score(mismatched, {}, knownContext), std::string("audio")));
}

void RadioTest::skipPenaltyScalesWithSkipRate()
{
    TrackScorer::SeedContext seed;
    TrackScorer::Affinity affinity;
    affinity.playEvents = 10;
    affinity.skipped = 5;

    // Smoothed rate: skipped / (playEvents + 2), so evidence tempers the blow.
    const TrackScorer::Scored scored =
        TrackScorer::score(makeCandidate(std::string("/a"), std::string("a"), {}), affinity, seed);
    NT_VERIFY(nt::fuzzyCompare(componentValue(scored, std::string("skips")), -2.5 * (5.0 / 12.0)));

    // A lone "not right now" skip on a barely-played track is a light touch,
    // not the maximum penalty the raw ratio would give.
    TrackScorer::Affinity lone;
    lone.playEvents = 1;
    lone.skipped = 1;
    const TrackScorer::Scored loneScored =
        TrackScorer::score(makeCandidate(std::string("/b"), std::string("b"), {}), lone, seed);
    NT_VERIFY(nt::fuzzyCompare(componentValue(loneScored, std::string("skips")), -2.5 * (1.0 / 3.0)));
}

void RadioTest::recencyPenaltyDecaysWithTime()
{
    TrackScorer::SeedContext seed;
    seed.nowSecs = 1'000'000'000;

    TrackScorer::Affinity justPlayed;
    justPlayed.lastPlayedAtSecs = seed.nowSecs;  // 0 days ago
    TrackScorer::Affinity twoWeeks;
    twoWeeks.lastPlayedAtSecs = seed.nowSecs - 14 * 86400;

    const double recent = componentValue(
        TrackScorer::score(makeCandidate(std::string("/a"), std::string("a"), {}), justPlayed, seed),
        std::string("recency"));
    const double older = componentValue(
        TrackScorer::score(makeCandidate(std::string("/b"), std::string("b"), {}), twoWeeks, seed),
        std::string("recency"));

    NT_VERIFY(recent < 0.0);
    NT_VERIFY(older < 0.0);
    NT_VERIFY(recent < older);  // more negative when played more recently
    NT_VERIFY(nt::fuzzyCompare(recent, -2.0));
}

void RadioTest::noveltyAtZeroHistoryScalesWithExploration()
{
    TrackScorer::SeedContext conservative;
    conservative.exploration0To100 = 0;
    TrackScorer::SeedContext exploratory;
    exploratory.exploration0To100 = 100;

    const double low = componentValue(
        TrackScorer::score(makeCandidate(std::string("/a"), std::string("a"), {}), {}, conservative),
        std::string("novelty"));
    const double high = componentValue(
        TrackScorer::score(makeCandidate(std::string("/a"), std::string("a"), {}), {}, exploratory),
        std::string("novelty"));

    NT_VERIFY(nt::fuzzyCompare(low, 0.8 * 1.0 * 0.5));   // (0.5 + 0/100)
    NT_VERIFY(nt::fuzzyCompare(high, 0.8 * 1.0 * 1.5));  // (0.5 + 100/100)
    NT_VERIFY(high > low);

    // Novelty fully decays once a track has been heard enough.
    TrackScorer::Affinity heard;
    heard.playEvents = 12;
    const TrackScorer::Scored scored =
        TrackScorer::score(makeCandidate(std::string("/a"), std::string("a"), {}), heard, exploratory);
    NT_VERIFY(!hasComponent(scored, std::string("novelty")));
}

void RadioTest::oneListenIsCountedOnce()
{
    // A finished play is stored as a play event and as a listen.
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    ListenHistoryStore store(dir.filePathString("history.sqlite"));
    NT_VERIFY(store.isOpen());
    Track track;
    track.path = "/music/song.flac";
    track.title = "Song";
    track.artistName = "Artist";
    for (int i = 0; i < 2; ++i) {
        ListenHistoryStore::PlayEvent event;
        event.track = track;
        event.startedAtSecs = 1000 + 1000 * i;
        event.durationMs = 240000;
        event.playedMs = 240000;
        event.outcome = "finished";
        event.source = "queue_auto";
        event.sessionId = "s1";
        NT_VERIFY(store.recordPlayEvent(event) > 0);
        NT_VERIFY(store.recordListen(track, event.startedAtSecs, {}) > 0);
    }
    const auto row = store.trackAffinities().at(track.path);
    const TrackScorer::Affinity twice = makeAffinity(row.playEvents, row.finished, row.skipped,
                                                     row.lastPlayedAtSecs, row.listenCount, row.baselineMax);
    NT_COMPARE(twice.finished, 2);
    NT_COMPARE(twice.listenCount, 2);

    const TrackScorer::Candidate song = makeCandidate(track.path, std::string("liked-artist"), {});
    const TrackScorer::Scored scored = TrackScorer::score(song, twice, {});
    NT_VERIFY(nt::fuzzyCompare(componentValue(scored, std::string("history")), std::log1p(2) / std::log1p(50.0)));
    NT_VERIFY(nt::fuzzyCompare(componentValue(scored, std::string("novelty")), 0.8 * (1.0 - 2.0 / 10.0) * 0.8));

    // Two listens is the most a deep cut may have.
    const std::vector<TrackScorer::Candidate> filtered = RadioMix::filterCandidates(
        RadioMix::Mode::DeepCuts, {makeCandidate(std::string("/hit"), std::string("liked-artist"), {}), song},
        {{"/hit", makeAffinity(0, 0, 0, 100, 20, 0)}, {track.path, twice}}, 1'000'000);
    NT_VERIFY(containsCandidatePath(filtered, track.path));
}

void RadioTest::decayInactiveBeforeThreshold()
{
    const TrackScorer::RadioSessionDecay decay = TrackScorer::defaultSessionDecay();
    NT_VERIFY(nt::fuzzyCompare(TrackScorer::computeDecayFactor(1, decay), 1.0));
    NT_VERIFY(nt::fuzzyCompare(TrackScorer::computeDecayFactor(4, decay), 1.0));
    NT_VERIFY(nt::fuzzyCompare(TrackScorer::computeDecayFactor(5, decay), 1.0));
}

void RadioTest::linearDecayProgression()
{
    const TrackScorer::RadioSessionDecay decay = TrackScorer::defaultSessionDecay();
    NT_VERIFY(nt::fuzzyCompare(TrackScorer::computeDecayFactor(5, decay), 1.0));
    NT_VERIFY(nt::fuzzyCompare(TrackScorer::computeDecayFactor(6, decay), 0.9));
    NT_VERIFY(nt::fuzzyCompare(TrackScorer::computeDecayFactor(7, decay), 0.8));
}

void RadioTest::exponentialDecayProgression()
{
    TrackScorer::RadioSessionDecay decay = TrackScorer::defaultSessionDecay();
    decay.decayCurve = 1.0;

    NT_VERIFY(nt::fuzzyCompare(TrackScorer::computeDecayFactor(5, decay), 1.0));
    NT_VERIFY(std::abs(TrackScorer::computeDecayFactor(10, decay) - std::exp(-0.75)) < 0.000001);
    NT_VERIFY(std::abs(TrackScorer::computeDecayFactor(20, decay) - std::exp(-2.25)) < 0.000001);
}

void RadioTest::decayFloorsAreEnforced()
{
    TrackScorer::RadioSessionDecay decay = TrackScorer::defaultSessionDecay();
    decay.decayStartTrack = 0;

    NT_VERIFY(nt::fuzzyCompare(TrackScorer::applyDecayToNoveltyWeight(0.8, 100, decay),
                           decay.noveltyDecayFloor));
    NT_VERIFY(nt::fuzzyCompare(TrackScorer::applyDecayToRatingWeight(1.5, 100, decay),
                           decay.ratingDecayFloor));
    NT_COMPARE(TrackScorer::applyDecayToNoveltyWeight(0.0, 100, decay), 0.0);
    NT_COMPARE(TrackScorer::applyDecayToRatingWeight(0.0, 100, decay), 0.0);
}

void RadioTest::decayFloorNeverRaisesWeight()
{
    const TrackScorer::RadioSessionDecay decay = TrackScorer::defaultSessionDecay();
    for (const int trackNumber : {1, 5, 100}) {
        NT_COMPARE(TrackScorer::applyDecayToNoveltyWeight(0.02, trackNumber, decay), 0.02);
        NT_COMPARE(TrackScorer::applyDecayToRatingWeight(0.05, trackNumber, decay), 0.05);
    }

    TrackScorer::Weights weights = TrackScorer::defaultWeights();
    weights.ratingWeight = 0.05;
    const TrackScorer::Scored scored = TrackScorer::score(
        makeCandidate(std::string("/rated"), std::string("a"), {}, 0, 100), {}, {}, weights);
    NT_VERIFY(nt::fuzzyCompare(componentValue(scored, std::string("rating")), 0.05));
}

void RadioTest::sessionDepthDecaysBehavioralWeights()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 6; ++i) {
        pool.push_back(makeCandidate(std::string("/track") + std::to_string(i) + "", std::string("artist") + std::to_string(i) + "",
                                     {}, 0, 100));
    }
    std::mt19937_64 rng(71u);
    RadioSession session(pool, {}, {}, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(6, {}, resolvePathToTrack);
    NT_COMPARE(picks.size(), 6);
    const std::vector<TrackScorer::Component> fifth = session.reasonComponentsFor(picks.at(4).path);
    const std::vector<TrackScorer::Component> sixth = session.reasonComponentsFor(picks.at(5).path);
    NT_VERIFY(nt::fuzzyCompare(componentValue(fifth, std::string("rating")), 1.5));
    NT_VERIFY(nt::fuzzyCompare(componentValue(sixth, std::string("rating")), 1.5 * 0.9));
    NT_VERIFY(nt::fuzzyCompare(componentValue(fifth, std::string("novelty")), 0.8 * 0.8));
    NT_VERIFY(nt::fuzzyCompare(componentValue(sixth, std::string("novelty")), 0.8 * 0.9 * 0.8));
}

void RadioTest::sessionDecayPreservesSonicHierarchy()
{
    const std::unordered_map<std::int64_t, std::vector<float>> embeddings{{10, {1.0F, 0.0F}}};
    TrackScorer::SeedContext early;
    early.genresFolded = {"rock"};
    early.genreIdf = {{"rock", 6.0}};
    early.contextTempoBpm = 120.0;
    early.contextEnergy = 0.5;
    early.audioCentroid = {1.0F, 0.0F};
    early.embeddingsByGroup = &embeddings;
    early.sessionTrackNumber = 1;

    const TrackScorer::Candidate candidate = makeCandidate(
        std::string("/complete"), std::string("artist"), {std::string("rock")}, 0, 100, false,
        {}, {}, 120.0, 0.5, 10);
    TrackScorer::SeedContext deep = early;
    deep.sessionTrackNumber = 100;

    const TrackScorer::Scored earlyScored = TrackScorer::score(candidate, {}, early);
    const TrackScorer::Scored deepScored = TrackScorer::score(candidate, {}, deep);
    NT_VERIFY(!hasComponent(earlyScored, std::string("genre")));
    NT_VERIFY(!hasComponent(deepScored, std::string("genre")));
    NT_VERIFY(nt::fuzzyCompare(componentValue(earlyScored, std::string("tempo")),
                           componentValue(deepScored, std::string("tempo"))));
    NT_VERIFY(nt::fuzzyCompare(componentValue(earlyScored, std::string("energy")),
                           componentValue(deepScored, std::string("energy"))));
    NT_VERIFY(nt::fuzzyCompare(componentValue(earlyScored, std::string("audio")),
                           componentValue(deepScored, std::string("audio"))));
    NT_VERIFY(componentValue(deepScored, std::string("rating"))
            < componentValue(earlyScored, std::string("rating")));
    NT_VERIFY(componentValue(deepScored, std::string("novelty"))
            < componentValue(earlyScored, std::string("novelty")));
}

void RadioTest::componentsSumAndSignsMatchScore()
{
    TrackScorer::SeedContext seed;
    seed.genresFolded = {"rock"};
    seed.genreIdf = {{"rock", 1.8}};
    seed.recentArtistsFolded = {"a"};
    TrackScorer::Affinity affinity;
    affinity.playEvents = 4;
    affinity.skipped = 2;

    const TrackScorer::Scored scored = TrackScorer::score(
        makeCandidate(std::string("/a"), std::string("a"), {std::string("rock")}), affinity, seed);

    double sum = 0.0;
    for (const TrackScorer::Component &component : scored.components) {
        sum += component.value;
        NT_VERIFY(component.value != 0.0);  // zero-valued components are skipped
    }
    NT_VERIFY(nt::fuzzyCompare(sum, scored.score));
    NT_VERIFY(componentValue(scored, std::string("genre")) > 0.0);
    NT_VERIFY(componentValue(scored, std::string("skips")) < 0.0);
    NT_VERIFY(componentValue(scored, std::string("same-artist")) < 0.0);
}

void RadioTest::unratedAndUnknownYearYieldNoComponent()
{
    TrackScorer::SeedContext seed;
    seed.year = 2000;  // known, but the candidate's year is unknown

    const TrackScorer::Scored scored = TrackScorer::score(
        makeCandidate(std::string("/a"), std::string("a"), {}, /*year=*/0, /*rating=*/-1), {}, seed);

    NT_VERIFY(!hasComponent(scored, std::string("rating")));
    NT_VERIFY(!hasComponent(scored, std::string("era")));
}

// ---- RadioSession ----------------------------------------------------------

void RadioTest::mutationGenerationMovesEvenWhenNoPickResolves()
{
    // A moving-context batch whose candidates all fail to resolve still
    // advances the owned RNG even though no pick enters the queue.
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/a.flac"), std::string("artist-a"), {std::string("rock")}, 2000),
        makeCandidate(std::string("/b.flac"), std::string("artist-b"), {std::string("rock")}, 2000),
        makeCandidate(std::string("/c.flac"), std::string("artist-c"), {std::string("rock")}, 2000),
    };
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"),
                                                {std::string("rock")}, 2000);
    std::mt19937_64 rng(7u);
    RadioSession session(pool, {}, {}, std::vector<TrackScorer::Candidate>{seed},
                         RadioSession::ContextMode::MovingContext, 30, 1'000'000'000, &rng);

    const std::uint64_t before = session.mutationGeneration();
    const std::vector<Track> picks = session.nextTracks(3, {}, [](const std::string &) { return Track{}; });

    NT_VERIFY(picks.empty());
    NT_VERIFY2(session.mutationGeneration() != before,
             "a queue-silent moving-context batch still advanced the owned RNG");
    NT_VERIFY(session.reasonFor("/a.flac").empty());
    NT_VERIFY(session.reasonFor("/b.flac").empty());
    NT_VERIFY(session.reasonFor("/c.flac").empty());
}

void RadioTest::unresolvedPinnedCandidateLeavesConstraintsUntouched()
{
    // In permanent single-anchor mode, a candidate whose resolver returns an
    // empty Track must not consume repeat, song-key, artist, album-cap, or
    // reason state before falling through to playable candidates.
    TrackScorer::Candidate unresolvable = makeCandidate(
        std::string("/missing.flac"), std::string("same-artist"), {std::string("rock")},
        2000, 100, true, std::string("shared-album"), std::string("shared-song"));
    TrackScorer::Candidate sameSongAndArtist = makeCandidate(
        std::string("/playable-same.flac"), std::string("same-artist"), {std::string("rock")},
        2000, 90, true, std::string("shared-album"), std::string("shared-song"));
    TrackScorer::Candidate secondFromSameAlbum = makeCandidate(
        std::string("/playable-album-2.flac"), std::string("other-artist"), {std::string("rock")},
        2000, 80, true, std::string("shared-album"), std::string("other-song"));
    TrackScorer::Candidate seed = makeCandidate(
        std::string("/seed.flac"), std::string("seed-artist"), {std::string("rock")}, 2000);

    // 1. All-unresolvable draw leaves mutationGeneration and constraints intact
    // so the candidate remains eligible once resolvable again.
    {
        std::mt19937_64 rng(7u);
        RadioSession session({unresolvable}, {}, {}, seed, 0, 1'000'000'000, &rng);
        const std::uint64_t before = session.mutationGeneration();
        const std::vector<Track> empty = session.nextTracks(1, {}, [](const std::string &) { return Track{}; });
        NT_VERIFY(empty.empty());
        NT_COMPARE(session.mutationGeneration(), before);
        NT_VERIFY(session.reasonFor(unresolvable.path).empty());

        const std::vector<Track> recovered = session.nextTracks(1, {}, resolvePathToTrack);
        NT_COMPARE(recovered.size(), 1);
        NT_COMPARE(recovered.front().path, unresolvable.path);
    }

    // 2. Unresolvable draw falls through without blocking same songKey, same
    // artist, or album cap for the remaining playable candidates.
    {
        std::mt19937_64 rng(11u);
        RadioSession session({unresolvable, sameSongAndArtist, secondFromSameAlbum},
                             {}, {}, seed, 0, 1'000'000'000, &rng);
        const std::vector<Track> picks = session.nextTracks(2, {}, [&](const std::string &path) {
            return path == unresolvable.path ? Track{} : resolvePathToTrack(path);
        });
        NT_COMPARE(picks.size(), 2);
        const std::unordered_set<std::string> pickedPaths{picks.at(0).path, picks.at(1).path};
        NT_VERIFY(pickedPaths.contains(sameSongAndArtist.path));
        NT_VERIFY(pickedPaths.contains(secondFromSameAlbum.path));
        NT_VERIFY(session.reasonFor(unresolvable.path).empty());
        NT_VERIFY(!session.reasonFor(sameSongAndArtist.path).empty());
        NT_VERIFY(!session.reasonFor(secondFromSameAlbum.path).empty());
    }

    // 3. Large all-unresolvable pools bound runtime resolver work without
    // quadratic rescoring, while keeping constraints untouched.
    {
        std::vector<TrackScorer::Candidate> largePool;
        largePool.reserve(4000);
        for (int i = 0; i < 4000; ++i) {
            largePool.push_back(makeCandidate(
                std::string("/bulk-") + std::to_string(i) + ".flac",
                std::string("artist-") + std::to_string(i) + "",
                {std::string("rock")}, 2000, 50 + (i % 50), true,
                std::string("album-") + std::to_string(i) + "",
                std::string("song-") + std::to_string(i) + ""));
        }

        // Single-anchor permanent mode.
        {
            std::mt19937_64 rng(17u);
            RadioSession session(largePool, {}, {}, seed, 0, 1'000'000'000, &rng);
            const std::uint64_t before = session.mutationGeneration();
            int resolveCalls = 0;
            const std::vector<Track> empty = session.nextTracks(1, {}, [&resolveCalls](const std::string &) {
                ++resolveCalls;
                return Track{};
            });
            NT_VERIFY(empty.empty());
            NT_VERIFY2(resolveCalls > 0 && resolveCalls <= 64,
                     "expected bounded resolver calls, got " + std::to_string(resolveCalls) + "");
            NT_COMPARE(session.mutationGeneration(), before);
        }

        // Moving-context mode.
        {
            std::mt19937_64 rng(19u);
            RadioSession session(largePool, {}, {}, std::vector<TrackScorer::Candidate>{seed},
                                 RadioSession::ContextMode::MovingContext, 0, 1'000'000'000, &rng);
            int resolveCalls = 0;
            const std::vector<Track> empty = session.nextTracks(1, {}, [&resolveCalls](const std::string &) {
                ++resolveCalls;
                return Track{};
            });
            NT_VERIFY(empty.empty());
            NT_VERIFY2(resolveCalls > 0 && resolveCalls <= 64,
                     "expected bounded moving-context resolver calls, got " + std::to_string(resolveCalls) + "");
        }
    }

    // 4. When the top candidates fail to resolve, ranking reuse falls through
    // to the next playable candidate without leaving failed candidates consumed.
    {
        std::vector<TrackScorer::Candidate> pool;
        std::unordered_set<std::string> missingPaths;
        pool.reserve(500);
        for (int i = 0; i < 500; ++i) {
            const std::string path = std::string("/ranked-") + padInt(i, 4) + ".flac";
            const int rating = i < 10 ? 100 : (90 - (i % 40));
            if (i < 10) {
                missingPaths.insert(path);
            }
            pool.push_back(makeCandidate(
                path, std::string("artist-") + std::to_string(i) + "", {std::string("rock")}, 2000, rating, true,
                std::string("album-") + std::to_string(i) + "", std::string("song-") + std::to_string(i) + ""));
        }
        std::mt19937_64 rng(23u);
        RadioSession session(pool, {}, {}, seed, 0, 1'000'000'000, &rng);
        int resolveCalls = 0;
        const std::vector<Track> picks = session.nextTracks(1, {}, [&](const std::string &path) {
            ++resolveCalls;
            return missingPaths.contains(path) ? Track{} : resolvePathToTrack(path);
        });
        NT_COMPARE(picks.size(), 1);
        NT_VERIFY(!missingPaths.contains(picks.front().path));
        NT_VERIFY2(resolveCalls <= 15,
                 "expected reuse without excessive retries, got " + std::to_string(resolveCalls) + "");
        for (const std::string &missing : std::as_const(missingPaths)) {
            NT_VERIFY(session.reasonFor(missing).empty());
        }
    }
}

void RadioTest::artistThrottleNeverPicksSameArtistConsecutively()
{
    // Four strong same-artist candidates (distinct albums) plus filler; the hard
    // throttle must keep any artist out of three consecutive picks.
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 4; ++i) {
        pool.push_back(makeCandidate(std::string("/hot") + std::to_string(i) + "", std::string("hot"),
                                     {std::string("rock")}, 2000, 100, true,
                                     std::string("hot\nalbum") + std::to_string(i) + ""));
    }
    for (int i = 0; i < 6; ++i) {
        pool.push_back(makeCandidate(std::string("/f") + std::to_string(i) + "", std::string("filler") + std::to_string(i) + "",
                                     {std::string("rock")}, 2000, 40, false));
    }

    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"),
                                                {std::string("rock")}, 2000);
    std::mt19937_64 rng(12345u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(8, {}, resolvePathToTrack);
    NT_VERIFY(picks.size() >= 4);
    // Reconstruct each pick's artist (all "hot" tracks share one artist; each
    // filler is its own) and assert no artist is ever picked back-to-back.
    const auto artistOf = [](const std::string &path) {
        return path.starts_with("/hot") ? std::string("hot") : path.substr(2);
    };
    for (std::size_t i = 1; i < picks.size(); ++i) {
        NT_VERIFY(artistOf(picks.at(i - 1).path) != artistOf(picks.at(i).path));
    }
}

void RadioTest::artistThrottleIgnoresFilesWithoutArtistTag()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 8; ++i) {
        const std::string suffix = std::to_string(i);
        pool.push_back(makeCandidate("/untagged" + suffix, FoldKey::fold("[unknown artist]"), {}, 0, -1, false,
                                     "album:" + suffix));
    }
    std::mt19937_64 rng(999u);
    RadioSession session(pool, {}, {}, 30, 1'000'000'000, &rng);
    session.notePlayed(playedTrack(std::string("/untagged0"), std::string("[unknown artist]")));
    NT_COMPARE(session.nextTracks(7, {}, resolvePathToTrack).size(), std::size_t{7});
}

void RadioTest::throttlesGiveWayInSmallLibraries()
{
    // Three artists with one album of ten songs each. The strict rules leave
    // two songs of each at most. Relaxed, all songs play and the artists still
    // take turns for as long as more than one has songs left.
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 30; ++i) {
        const std::string artist = "artist " + std::to_string(i % 3);
        pool.push_back(makeCandidate("/" + padInt(i, 2), artist, {"dub"}));
    }
    const auto resolve = [](const std::string &path) {
        Track track;
        track.path = path;
        return track;
    };
    const auto artistOf = [](const Track &track) { return std::stoi(track.path.substr(1)) % 3; };
    for (const RadioSession::ContextMode mode :
         {RadioSession::ContextMode::PermanentAnchor, RadioSession::ContextMode::MovingContext}) {
        const auto draw = [&](bool giveWay) {
            std::mt19937_64 rng(9);
            RadioSession session(pool, {}, {{"dub", 2.0}},
                                 std::vector<TrackScorer::Candidate>{makeCandidate("/seed", "s", {"dub"})}, mode,
                                 30, 1'900'000'000, &rng);
            session.setThrottlesGiveWay(giveWay);
            return session.nextTracks(30, {}, resolve);
        };
        NT_VERIFY(draw(false).size() <= 6);
        const std::vector<Track> picks = draw(true);
        NT_COMPARE(picks.size(), std::size_t(30));
        for (std::size_t i = 1; i < 25; ++i) {
            NT_VERIFY(artistOf(picks.at(i)) != artistOf(picks.at(i - 1)));
        }
    }
}

void RadioTest::albumCapLimitsTracksPerAlbum()
{
    // Three tracks share one album (distinct artists so the artist throttle does
    // not interfere); at most two may be committed per session.
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 3; ++i) {
        pool.push_back(makeCandidate(std::string("/alb") + std::to_string(i) + "", std::string("artist") + std::to_string(i) + "",
                                     {std::string("rock")}, 2000, 100, true,
                                     std::string("shared\nalbum")));
    }
    for (int i = 0; i < 6; ++i) {
        pool.push_back(makeCandidate(std::string("/o") + std::to_string(i) + "", std::string("other") + std::to_string(i) + "",
                                     {std::string("rock")}, 2000, 30, false,
                                     std::string("other") + std::to_string(i) + "\nalbum"));
    }

    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"),
                                                {std::string("rock")}, 2000);
    std::mt19937_64 rng(999u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(9, {}, resolvePathToTrack);
    int albumCount = 0;
    for (const Track &pick : picks) {
        if (pick.path.starts_with("/alb")) {
            ++albumCount;
        }
    }
    NT_VERIFY2(albumCount <= 2, "more than two tracks from one album in a session");
}

void RadioTest::albumCapIgnoresFilesWithoutAlbumTag()
{
    // The scanner titles an untagged album "[unknown album]"; other sources
    // leave it empty. Neither names an album the songs have in common.
    for (const std::string_view album : {"[unknown album]", ""}) {
        std::vector<TrackScorer::Candidate> pool;
        for (int i = 0; i < 12; ++i) {
            const std::string artist = "artist" + std::to_string(i % 4);
            pool.push_back(makeCandidate("/loose" + std::to_string(i), artist, {std::string("rock")}, 2000, -1, false,
                                         FoldKey::albumGroupKey({}, i < 6 ? artist : std::string("various artists"), album)));
        }
        std::mt19937_64 rng(999u);
        RadioSession session(pool, {}, {}, 30, 1'000'000'000, &rng);
        NT_COMPARE(session.nextTracks(12, {}, resolvePathToTrack).size(), std::size_t{12});
    }
}

void RadioTest::songKeyDedupUsesRecordingMbid()
{
    const std::string sharedSong = FoldKey::songKey("recording-1", {}, {});
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/copy-a"), std::string("artist-a"), {std::string("rock")}, 2000,
                      100, true, std::string("album-a"), sharedSong),
        makeCandidate(std::string("/copy-b"), std::string("artist-b"), {std::string("rock")}, 2000,
                      100, true, std::string("album-b"), sharedSong),
    };
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"),
                                                {std::string("rock")}, 2000);
    std::mt19937_64 rng(11u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(2, {}, resolvePathToTrack);
    NT_COMPARE(picks.size(), 1);
    NT_VERIFY(picks.front().path == "/copy-a" || picks.front().path == "/copy-b");
}

void RadioTest::songKeyDedupFallsBackToArtistTitle()
{
    const std::string sharedSong = FoldKey::songKey({}, "  The Artist  ",
                                                "  The Song  ");
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/lossless.flac"), std::string("artist-a"), {std::string("rock")},
                      2000, 100, true, std::string("album-a"), sharedSong),
        makeCandidate(std::string("/portable.opus"), std::string("artist-b"), {std::string("rock")},
                      2000, 100, true, std::string("album-b"), sharedSong),
    };
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"),
                                                {std::string("rock")}, 2000);
    std::mt19937_64 rng(12u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(2, {}, resolvePathToTrack);
    NT_COMPARE(picks.size(), 1);
    NT_VERIFY(picks.front().path == "/lossless.flac"
            || picks.front().path == "/portable.opus");
}

void RadioTest::albumCapUsesReleaseGroupKey()
{
    const std::string sharedAlbum = FoldKey::albumGroupKey("release-group-1",
                                                       "Album Artist",
                                                       "Original Edition");
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 3; ++i) {
        pool.push_back(makeCandidate(std::string("/rg") + std::to_string(i) + "", std::string("rg-artist") + std::to_string(i) + "",
                                     {std::string("rock")}, 2000, 100, true, sharedAlbum));
    }
    for (int i = 0; i < 6; ++i) {
        pool.push_back(makeCandidate(std::string("/other") + std::to_string(i) + "", std::string("other") + std::to_string(i) + "",
                                     {std::string("rock")}, 2000, 30, false,
                                     std::string("other") + std::to_string(i) + "\nalbum"));
    }

    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"),
                                                {std::string("rock")}, 2000);
    std::mt19937_64 rng(13u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(9, {}, resolvePathToTrack);
    int albumCount = 0;
    for (const Track &pick : picks) {
        if (pick.path.starts_with("/rg")) {
            ++albumCount;
        }
    }
    NT_VERIFY2(albumCount <= 2, "more than two tracks from one release group in a session");
}

void RadioTest::noRepeatsWithinSession()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 5; ++i) {
        pool.push_back(makeCandidate(std::string("/t") + std::to_string(i) + "", std::string("artist") + std::to_string(i) + "",
                                     {std::string("rock")}, 2000));
    }
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"),
                                                {std::string("rock")}, 2000);
    std::mt19937_64 rng(7u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(20, {}, resolvePathToTrack);  // more than the pool
    std::unordered_set<std::string> seen;
    for (const Track &pick : picks) {
        NT_VERIFY2(!seen.contains(pick.path), "a path was picked twice in one session");
        seen.insert(pick.path);
    }
    NT_VERIFY(picks.size() <= pool.size());
}

void RadioTest::excludePathsAreRespected()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 5; ++i) {
        pool.push_back(makeCandidate(std::string("/t") + std::to_string(i) + "", std::string("artist") + std::to_string(i) + "",
                                     {std::string("rock")}, 2000));
    }
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"),
                                                {std::string("rock")}, 2000);
    std::mt19937_64 rng(3u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::unordered_set<std::string> exclude{"/t0", "/t3"};
    const std::vector<Track> picks = session.nextTracks(20, exclude, resolvePathToTrack);
    for (const Track &pick : picks) {
        NT_VERIFY(!exclude.contains(pick.path));
    }
}

void RadioTest::rollingContextDriftsGenreWindow()
{
    // Seed mood is "pop". Candidates rockA/rockB are pure rock (no overlap with
    // the seed window), and r1..r3 are rock feed tracks. Before any drift, a pick
    // has no genre contribution; after playing three rock tracks the window picks
    // up "rock", so a rock pick now scores on genre.
    const auto buildPool = []() {
        std::vector<TrackScorer::Candidate> pool;
        pool.push_back(makeCandidate(std::string("/rockA"), std::string("rocka"),
                                     {std::string("rock")}, 2000));
        pool.push_back(makeCandidate(std::string("/rockB"), std::string("rockb"),
                                     {std::string("rock")}, 2000));
        for (int i = 0; i < 3; ++i) {
            pool.push_back(makeCandidate(std::string("/r") + std::to_string(i) + "", std::string("feed") + std::to_string(i) + "",
                                         {std::string("rock")}, 2000));
        }
        return pool;
    };
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"),
                                                {std::string("pop")}, 2000);

    // A non-empty IDF map is needed so a genre match actually contributes: an
    // empty map (the default) makes every genre score as IDF 0.
    const std::unordered_map<std::string, double> genreIdf{{"pop", 2.0}, {"rock", 2.0}};

    std::mt19937_64 rngA(42u);
    RadioSession noDrift(buildPool(), {}, genreIdf, seed, 30, 1'000'000'000, &rngA);
    const std::vector<Track> before = noDrift.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(before.size(), 1);
    NT_VERIFY2(!(noDrift.reasonFor(before.front().path).find("genre") != std::string::npos),
             "genre matched before any rock was played");

    std::mt19937_64 rngB(42u);
    RadioSession drifted(buildPool(), {}, genreIdf, seed, 30, 1'000'000'000, &rngB);
    for (int i = 0; i < 3; ++i) {
        drifted.notePlayed(resolvePathToTrack(std::string("/r") + std::to_string(i) + ""));
    }
    const std::vector<Track> after = drifted.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(after.size(), 1);
    NT_VERIFY2(after.front().path == "/rockA" || after.front().path == "/rockB",
             "feed tracks should be exhausted, leaving the rock candidates");
    NT_VERIFY2((drifted.reasonFor(after.front().path).find("genre") != std::string::npos),
             "rolling window did not drift genre toward rock");
}

void RadioTest::rollingSonicContextUsesPlayedMean()
{
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/target"), std::string("target"), {}, 0, -1, false,
                      std::string("album-target"), std::string("song-target"), 110.0, 0.5),
        makeCandidate(std::string("/feed-a"), std::string("feed-a"), {}, 0, -1, false,
                      std::string("album-feed-a"), std::string("song-feed-a"), 90.0, 0.2),
        makeCandidate(std::string("/feed-b"), std::string("feed-b"), {}, 0, -1, false,
                      std::string("album-feed-b"), std::string("song-feed-b"), 130.0, 0.8),
        makeCandidate(std::string("/feed-unknown"), std::string("feed-unknown"), {}, 0, -1, false,
                      std::string("album-feed-u"), std::string("song-feed-u")),
    };
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"), {}, 0, -1, false,
                                                std::string("album-seed"), std::string("song-seed"), 60.0, 0.0);
    std::mt19937_64 rng(7u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    session.notePlayed(resolvePathToTrack("/feed-a"));
    session.notePlayed(resolvePathToTrack("/feed-b"));
    session.notePlayed(resolvePathToTrack("/feed-unknown"));

    const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(picks.size(), 1);
    NT_COMPARE(picks.front().path, std::string("/target"));

    const std::vector<TrackScorer::Component> components = session.reasonComponentsFor("/target");
    NT_VERIFY(nt::fuzzyCompare(componentValue(components, std::string("tempo")), 0.4));
    NT_VERIFY(nt::fuzzyCompare(componentValue(components, std::string("energy")), 0.6));
}

void RadioTest::anchorlessInitialContextUsesScalarsAndEmbedding()
{
    const std::unordered_map<std::int64_t, std::vector<float>> embeddings{
        {1, std::vector<float>{1.0F, 0.0F}},
        {2, std::vector<float>{1.0F, 0.0F}},
    };
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/target"), std::string("target"), {std::string("rock")},
                      2000, -1, false, std::string("album-target"), std::string("song-target"),
                      120.0, 0.5, 2),
        makeCandidate(std::string("/current"), std::string("current"), {std::string("rock")},
                      2000, -1, false, std::string("album-current"), std::string("song-current"),
                      120.0, 0.5, 1),
    };
    std::mt19937_64 rng(9u);
    RadioSession session(pool, {}, {{"rock", 1.0}}, 30, 1'000'000'000, &rng,
                         TrackScorer::defaultWeights(), embeddings);
    // Radio Shuffle remains anchorless, but registers the enriched current
    // candidate before feeding the audible track into its rolling context.
    session.notePlayed(playedTrack(std::string("/current"), std::string("current")));

    const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(picks.size(), 1);
    NT_COMPARE(picks.front().path, std::string("/target"));

    const std::vector<TrackScorer::Component> components = session.reasonComponentsFor("/target");
    NT_VERIFY(hasComponent(components, std::string("tempo")));
    NT_VERIFY(hasComponent(components, std::string("energy")));
    NT_VERIFY(hasComponent(components, std::string("audio")));
}

void RadioTest::substitutedBestCopyFeedsRollingContext()
{
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/dup-a"), std::string("dup"), {}, 0, -1, false,
                      std::string("album-dup"), std::string("song-dup"), 100.0, 0.4),
        makeCandidate(std::string("/target"), std::string("target"), {}, 0, -1, false,
                      std::string("album-target"), std::string("song-target"), 100.0, 0.4),
    };
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"), {});
    std::mt19937_64 rng(9u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    // Force the dup pick, substituted by the resolver to a non-pool best copy.
    const std::vector<Track> firstPicks =
        session.nextTracks(1, {"/target"}, [](const std::string &path) {
            (void)path;
            return playedTrack(std::string("/dup-best"), std::string("dup"));
        });
    NT_COMPARE(firstPicks.size(), 1);
    NT_COMPARE(firstPicks.front().path, std::string("/dup-best"));

    session.notePlayed(firstPicks.front());

    const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(picks.size(), 1);
    NT_COMPARE(picks.front().path, std::string("/target"));

    // The played best copy resolves through the aliased candidate row, so the
    // rolling sonic context knows its scalars and the target scores on them.
    const std::vector<TrackScorer::Component> components = session.reasonComponentsFor("/target");
    NT_VERIFY(nt::fuzzyCompare(componentValue(components, std::string("tempo")), 0.4));
    NT_VERIFY(nt::fuzzyCompare(componentValue(components, std::string("energy")), 0.6));
}

void RadioTest::rollingAudioContextUsesSeedAndPlayedEmbeddings()
{
    const std::unordered_map<std::int64_t, std::vector<float>> embeddings{
        {1, std::vector<float>{1.0F, 0.0F}},
        {2, std::vector<float>{0.0F, 1.0F}},
        {3, std::vector<float>{0.0F, 1.0F}},
        {4, std::vector<float>{0.4472136F, 0.8944272F}},
    };
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/target"), std::string("target"), {}, 0, -1, false,
                      std::string("album-target"), std::string("song-target"), -1.0, -1.0, 4),
        makeCandidate(std::string("/feed-a"), std::string("feed-a"), {}, 0, -1, false,
                      std::string("album-feed-a"), std::string("song-feed-a"), -1.0, -1.0, 2),
        makeCandidate(std::string("/feed-b"), std::string("feed-b"), {}, 0, -1, false,
                      std::string("album-feed-b"), std::string("song-feed-b"), -1.0, -1.0, 3),
        makeCandidate(std::string("/feed-unknown"), std::string("feed-unknown"), {}, 0, -1, false,
                      std::string("album-feed-u"), std::string("song-feed-u")),
    };
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"), {}, 0, -1, false,
                                                std::string("album-seed"), std::string("song-seed"),
                                                -1.0, -1.0, 1);
    std::mt19937_64 rng(8u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng,
                         TrackScorer::defaultWeights(), embeddings);

    session.notePlayed(resolvePathToTrack("/feed-a"));
    session.notePlayed(resolvePathToTrack("/feed-b"));
    session.notePlayed(resolvePathToTrack("/feed-unknown"));

    const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(picks.size(), 1);
    NT_COMPARE(picks.front().path, std::string("/target"));

    const std::vector<TrackScorer::Component> components = session.reasonComponentsFor("/target");
    NT_VERIFY(std::abs(componentValue(components, std::string("audio")) - 1.2) < 0.000001);
}

void RadioTest::reasonForNonEmptyOnPick()
{
    std::vector<TrackScorer::Candidate> pool{makeCandidate(std::string("/t0"), std::string("a"),
                                                       {std::string("rock")}, 2000, 90, true)};
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"),
                                                {std::string("rock")}, 2000);
    std::mt19937_64 rng(1u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(picks.size(), 1);
    NT_VERIFY(!session.reasonFor(picks.front().path).empty());
    NT_VERIFY(session.reasonFor("/never").empty());
}

void RadioTest::reasonComponentsRoundTripFromPick()
{
    std::vector<TrackScorer::Candidate> pool{makeCandidate(std::string("/t0"), std::string("a"),
                                                       {std::string("rock")}, 2000, 90, true)};
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"),
                                                {std::string("rock")}, 2000);
    std::mt19937_64 rng(1u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(picks.size(), 1);
    NT_VERIFY(!session.reasonComponentsFor(picks.front().path).empty());
    NT_VERIFY(session.reasonComponentsFor("/never").empty());
}

void RadioTest::resolvedPickStoresReasonUnderResolvedPath()
{
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/low-quality.flac"), std::string("a"), {std::string("rock")}, 2000, 90, true,
                      std::string("album-low"), std::string("song:shared")),
        makeCandidate(std::string("/best-copy.flac"), std::string("b"), {std::string("rock")}, 2000, 50, true,
                      std::string("album-best"), std::string("song:other")),
    };
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"),
                                                {std::string("rock")}, 2000);
    std::mt19937_64 rng(1u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::unordered_set<std::string> excludeBest{"/best-copy.flac"};
    const auto resolveBestCopy = [](const std::string &path) {
        return resolvePathToTrack(path == "/low-quality.flac" ? std::string("/best-copy.flac") : path);
    };

    const std::vector<Track> picks = session.nextTracks(1, excludeBest, resolveBestCopy);
    NT_COMPARE(picks.size(), 1);
    NT_COMPARE(picks.front().path, std::string("/best-copy.flac"));
    NT_VERIFY(!session.reasonComponentsFor("/low-quality.flac").empty());
    NT_VERIFY(!session.reasonComponentsFor("/best-copy.flac").empty());

    const std::vector<RadioSession::PickReason> reasons = session.pickReasons();
    NT_COMPARE(reasons.size(), 1);
    NT_COMPARE(reasons.front().path, std::string("/best-copy.flac"));

    const Json usedPaths = muzaiten::native::getArrayOrEmpty(session.constraintState(), "usedPaths");
    NT_VERIFY(jsonArrayContainsString(usedPaths, "/low-quality.flac"));
    NT_VERIFY(jsonArrayContainsString(usedPaths, "/best-copy.flac"));

    const std::vector<Track> later = session.nextTracks(2, {}, resolvePathToTrack);
    NT_VERIFY(later.empty());
}

void RadioTest::deferredResolutionAliasesWorkerPick()
{
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/candidate.flac"), std::string("artist"),
                      {std::string("rock")}, 2000, 90, true),
    };
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"),
                                                {std::string("rock")}, 2000);
    std::mt19937_64 rng(1u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> workerPicks = session.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(workerPicks.size(), 1);
    session.aliasResolvedPath(workerPicks.front().path, "/preferred.flac");

    NT_VERIFY(!session.reasonComponentsFor("/preferred.flac").empty());
    const auto reasons = session.pickReasons();
    NT_COMPARE(reasons.front().path, std::string("/preferred.flac"));
    const Json usedPaths = muzaiten::native::getArrayOrEmpty(session.constraintState(), "usedPaths");
    NT_VERIFY(jsonArrayContainsString(usedPaths, "/candidate.flac"));
    NT_VERIFY(jsonArrayContainsString(usedPaths, "/preferred.flac"));
}

void RadioTest::pickReasonsEnumeratesStoredComponents()
{
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/t0"), std::string("a"), {std::string("rock")}, 2000, 90, true),
        makeCandidate(std::string("/t1"), std::string("b"), {std::string("rock")}, 2001, 70, true),
    };
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"),
                                                {std::string("rock")}, 2000);
    std::mt19937_64 rng(1u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(2, {}, resolvePathToTrack);
    NT_COMPARE(picks.size(), 2);

    const std::vector<RadioSession::PickReason> reasons = session.pickReasons();
    NT_COMPARE(reasons.size(), picks.size());
    for (std::size_t i = 0; i < reasons.size(); ++i) {
        NT_COMPARE(reasons.at(i).path, picks.at(i).path);
        const std::vector<TrackScorer::Component> byPath = session.reasonComponentsFor(reasons.at(i).path);
        NT_COMPARE(reasons.at(i).components.size(), byPath.size());
        for (std::size_t j = 0; j < reasons.at(i).components.size(); ++j) {
            NT_COMPARE(reasons.at(i).components.at(j).name, byPath.at(j).name);
            NT_COMPARE(reasons.at(i).components.at(j).value, byPath.at(j).value);
        }
    }
}

void RadioTest::reasonSentencePicksTopPhrases()
{
    const std::vector<TrackScorer::Component> components{
        {"genre", 2.1},
        {"rating", 1.4},
        {"novelty", 0.1},
        {"recency", -0.6},
    };

    NT_COMPARE(ReasonText::sentence(components),
             std::string("Radio pick: matches the session's mood \u00b7 you rate it highly "
                         "(held back: heard recently)"));
}

void RadioTest::reasonSentenceNamesAudio()
{
    const std::vector<TrackScorer::Component> components{
        {"audio", 1.2},
        {"energy", 0.6},
    };

    NT_COMPARE(ReasonText::sentence(components),
             std::string("Radio pick: sounds similar \u00b7 similar energy"));
}

void RadioTest::reasonSentenceNamesTempoAndEnergy()
{
    const std::vector<TrackScorer::Component> components{
        {"tempo", 0.4},
        {"energy", 0.6},
    };

    NT_COMPARE(ReasonText::sentence(components),
             std::string("Radio pick: similar energy \u00b7 matches the pace"));
}

void RadioTest::reasonSentenceHandlesPenaltyOnly()
{
    const std::vector<TrackScorer::Component> components{
        {"skips", -0.8},
        {"recency", -0.6},
    };

    NT_COMPARE(ReasonText::sentence(components),
             std::string("Radio pick (held back): often skipped early \u00b7 heard recently"));
}

void RadioTest::reasonSentenceEmptyOnEmptyInput()
{
    NT_VERIFY(ReasonText::sentence({}).empty());
}

void RadioTest::reasonBreakdownFormatsSigned()
{
    const std::vector<TrackScorer::Component> components{
        {"recency", -0.6},
        {"genre", 2.1},
    };

    NT_COMPARE(ReasonText::breakdown(components), std::string("genre +2.1 \u00b7 recency -0.6"));
}

void RadioTest::setExplorationTakesEffectOnSubsequentPicks()
{
    // Two candidates, no genre/year/rating overlap with the seed and no
    // affinity history: the only component in play is novelty, which scales
    // directly with the exploration knob (see
    // RadioTest::noveltyAtZeroHistoryScalesWithExploration for the same math
    // against TrackScorer directly).
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/a"), std::string("artist-a"), {}),
        makeCandidate(std::string("/b"), std::string("artist-b"), {}),
    };
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"), {});
    std::mt19937_64 rng(1u);
    RadioSession session(pool, {}, {}, seed, /*exploration=*/0, 1'000'000'000, &rng);

    const std::vector<Track> first = session.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(first.size(), 1);
    // kNoveltyWeight(0.8) * noveltyRatio(1.0) * explorationScale(0.5 + 0/100).
    NT_VERIFY2((session.reasonFor(first.front().path).find("novelty +0.4") != std::string::npos),
             session.reasonFor(first.front().path).c_str());

    session.setExploration(100);
    const std::vector<Track> second = session.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(second.size(), 1);
    // kNoveltyWeight(0.8) * noveltyRatio(1.0) * explorationScale(0.5 + 100/100).
    NT_VERIFY2((session.reasonFor(second.front().path).find("novelty +1.2") != std::string::npos),
             session.reasonFor(second.front().path).c_str());
}

void RadioTest::batchOfFifteenRespectsThrottlesAndIsDistinct()
{
    // A single-pick call already can't repeat a path or an artist within the
    // throttle window (see artistThrottleNeverPicksSameArtistConsecutively /
    // noRepeatsWithinSession); this pins the same guarantees for the actual
    // YT-Music-style batch size AppCore now requests at once (15).
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 5; ++i) {
        pool.push_back(makeCandidate(std::string("/hot") + std::to_string(i) + "", std::string("hot"),
                                     {std::string("rock")}, 2000, 100, true,
                                     std::string("hot\nalbum") + std::to_string(i) + ""));
    }
    for (int i = 0; i < 15; ++i) {
        pool.push_back(makeCandidate(std::string("/f") + std::to_string(i) + "", std::string("filler") + std::to_string(i) + "",
                                     {std::string("rock")}, 2000, 40, false));
    }
    TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"),
                                                {std::string("rock")}, 2000);
    std::mt19937_64 rng(2024u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(15, {}, resolvePathToTrack);
    NT_COMPARE(picks.size(), 15);
    std::vector<std::string> paths;
    for (const Track &pick : picks) {
        paths.push_back(pick.path);
    }
    std::reverse(pool.begin(), pool.end());
    std::mt19937_64 replayRng(2024u);
    RadioSession replay(pool, {}, {}, seed, 30, 1'000'000'000, &replayRng);
    std::vector<std::string> expectedPaths;
    for (const Track &pick : replay.nextTracks(15, {}, resolvePathToTrack)) expectedPaths.push_back(pick.path);
    NT_COMPARE(paths, expectedPaths);

    const auto artistOf = [](const std::string &path) {
        return path.starts_with("/hot") ? std::string("hot") : path.substr(2);
    };
    std::unordered_set<std::string> seen;
    for (std::size_t i = 0; i < picks.size(); ++i) {
        NT_VERIFY2(!seen.contains(picks.at(i).path), "a path repeated within a 15-pick batch");
        seen.insert(picks.at(i).path);
        if (i > 0) {
            NT_VERIFY2(artistOf(picks.at(i - 1).path) != artistOf(picks.at(i).path),
                     "same artist picked back-to-back in a 15-pick batch");
        }
    }
}

void RadioTest::movingBatchMatchesRepeatedSingles()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 10; ++i) {
        pool.push_back(makeCandidate(std::string("/moving") + std::to_string(i) + "", std::string("artist") + std::to_string(i) + "",
                                     {std::string("rock")}, 2000));
    }
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(std::string("/anchor-rock"), std::string("anchor-rock"),
                      {std::string("rock")}, 2000),
        makeCandidate(std::string("/anchor-jazz"), std::string("anchor-jazz"),
                      {std::string("jazz")}, 2000),
    };
    const std::unordered_map<std::string, double> genreIdf{
        {"rock", 2.0},
        {"jazz", 2.0},
    };
    std::mt19937_64 batchRng(2025u);
    RadioSession batch(pool, {}, genreIdf, anchors, RadioSession::ContextMode::MovingContext,
                       30, 1'000'000'000, &batchRng);
    const std::vector<Track> batchPicks = batch.nextTracks(6, {}, resolvePathToTrack);

    std::mt19937_64 singleRng(2025u);
    RadioSession singles(pool, {}, genreIdf, anchors, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000, &singleRng);
    std::vector<Track> singlePicks;
    for (int i = 0; i < 6; ++i) {
        { const auto step = singles.nextTracks(1, {}, resolvePathToTrack); singlePicks.insert(singlePicks.end(), step.begin(), step.end()); }
    }

    NT_COMPARE(trackPaths(batchPicks), trackPaths(singlePicks));
    NT_COMPARE(muzaiten::native::dumpJson(batch.constraintState()),
               muzaiten::native::dumpJson(singles.constraintState()));
}

void RadioTest::copiedSessionContinuesOnItsOwn()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 40; ++i) {
        const std::string number = std::to_string(i);
        pool.push_back(makeCandidate("/copied" + number, "artist" + number,
                                     {i % 2 == 0 ? std::string("rock") : std::string("jazz")}, 2000));
    }
    std::mt19937_64 rng(2027u);
    auto original = std::make_unique<RadioSession>(pool, std::unordered_map<std::string, TrackScorer::Affinity>{},
        std::unordered_map<std::string, double>{{"rock", 2.0}, {"jazz", 2.0}},
        std::vector<TrackScorer::Candidate>{makeCandidate("/copied-anchor", "anchor", {"rock"}, 2000)},
        RadioSession::ContextMode::MovingContext, 30, 1'000'000'000, &rng);
    original->nextTracks(3, {}, resolvePathToTrack);
    const std::string before = muzaiten::native::dumpJson(original->constraintState());

    RadioSession copy(*original);
    const auto copyPicks = trackPaths(copy.nextTracks(5, {}, resolvePathToTrack));
    copy.aliasResolvedPath(copyPicks.front(), "/copied-elsewhere");
    NT_COMPARE(copyPicks.size(), std::size_t{5});
    NT_COMPARE(muzaiten::native::dumpJson(original->constraintState()), before);
    NT_COMPARE(trackPaths(original->nextTracks(5, {}, resolvePathToTrack)), copyPicks);

    original.reset();
    NT_COMPARE(copy.nextTracks(5, {}, resolvePathToTrack).size(), std::size_t{5});
}

void RadioTest::movingPendingArtistThrottlePersistsAcrossCalls()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 12; ++i) {
        const std::string artist = std::string("artist") + std::to_string(i % 4) + "";
        pool.push_back(makeCandidate(std::string("/pending-artist") + std::to_string(i) + "", artist, {}, 2000,
                                     -1, false, "album" + artist + "\n" + std::to_string(i)));
    }

    std::mt19937_64 batchRng(2026u);
    RadioSession batch(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                       30, 1'000'000'000, &batchRng);
    const std::vector<Track> batchPicks = batch.nextTracks(8, {}, resolvePathToTrack);

    std::mt19937_64 singleRng(2026u);
    RadioSession singles(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000, &singleRng);
    std::vector<Track> singlePicks;
    for (int i = 0; i < 8; ++i) {
        { const auto step = singles.nextTracks(1, {}, resolvePathToTrack); singlePicks.insert(singlePicks.end(), step.begin(), step.end()); }
    }

    NT_COMPARE(trackPaths(batchPicks), trackPaths(singlePicks));
    NT_COMPARE(muzaiten::native::dumpJson(batch.constraintState()),
               muzaiten::native::dumpJson(singles.constraintState()));
}

void RadioTest::retainPendingPathsReportsNoOpRemovalAndReorder()
{
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/pending-a"), std::string("artist-a"), {std::string("rock")}),
        makeCandidate(std::string("/pending-b"), std::string("artist-b"), {std::string("rock")}),
        makeCandidate(std::string("/pending-c"), std::string("artist-c"), {std::string("rock")}),
    };
    std::mt19937_64 rng(37u);
    RadioSession session(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000, &rng);
    NT_COMPARE(session.nextTracks(2, {}, resolvePathToTrack).size(), 2);

    const std::vector<std::string> pending =
        muzaiten::native::getStringList(session.constraintState(), "pendingPaths");
    NT_COMPARE(pending.size(), std::size_t(2));
    NT_VERIFY(!session.retainPendingPaths(pending));

    const std::vector<std::string> reordered{pending.at(1), pending.at(0)};
    NT_VERIFY(session.retainPendingPaths(reordered));
    NT_VERIFY(!session.retainPendingPaths(reordered));
    NT_VERIFY(session.retainPendingPaths({reordered.front()}));
    NT_VERIFY(!session.retainPendingPaths({reordered.front()}));
}

void RadioTest::movingConfirmationReplacesPendingContext()
{
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/started"), std::string("started"), {std::string("rock")}, 2000,
                      100, true),
        makeCandidate(std::string("/future"), std::string("future"), {std::string("rock")}, 2000),
    };
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(std::string("/anchor"), std::string("anchor"), {std::string("jazz")}, 2000),
    };
    const std::unordered_map<std::string, double> genreIdf{
        {"rock", 4.0},
        {"jazz", 4.0},
    };
    std::mt19937_64 confirmedRng(31u);
    std::mt19937_64 pendingRng(31u);
    RadioSession confirmed(pool, {}, genreIdf, anchors, RadioSession::ContextMode::MovingContext,
                           30, 1'000'000'000, &confirmedRng);
    RadioSession pending(pool, {}, genreIdf, anchors, RadioSession::ContextMode::MovingContext,
                        30, 1'000'000'000, &pendingRng);

    const std::unordered_set<std::string> holdFuture{"/future"};
    const std::vector<Track> started = confirmed.nextTracks(1, holdFuture, resolvePathToTrack);
    const std::vector<Track> pendingStarted = pending.nextTracks(1, holdFuture, resolvePathToTrack);
    NT_COMPARE(started.size(), 1);
    NT_COMPARE(trackPaths(started), trackPaths(pendingStarted));
    NT_COMPARE(started.front().path, std::string("/started"));

    const Json pendingBefore = confirmed.constraintState();
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(pendingBefore, "confirmedContext").size(), 0u);
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(pendingBefore, "pendingPaths").size(), 1u);

    confirmed.notePlayed(started.front());
    const Json confirmedState = confirmed.constraintState();
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(confirmedState, "pendingPaths").size(), 0u);
    const Json confirmedRows = muzaiten::native::getArrayOrEmpty(confirmedState, "confirmedContext");
    NT_COMPARE(confirmedRows.size(), 1u);
    NT_COMPARE(muzaiten::native::getString(confirmedRows[0], "path"), started.front().path);
    NT_COMPARE(muzaiten::native::getDouble(confirmedRows[0], "weight"), 1.0);

    const std::vector<Track> futureConfirmed = confirmed.nextTracks(1, {}, resolvePathToTrack);
    const std::vector<Track> futurePending = pending.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(futureConfirmed.size(), 1);
    NT_COMPARE(futurePending.size(), 1);
    NT_COMPARE(futureConfirmed.front().path, std::string("/future"));
    NT_COMPARE(futurePending.front().path, std::string("/future"));
    const double confirmedGenre = componentValue(confirmed.reasonComponentsFor("/future"),
                                                 std::string("genre"));
    const double pendingGenre = componentValue(pending.reasonComponentsFor("/future"),
                                               std::string("genre"));
    NT_VERIFY(confirmedGenre > pendingGenre);
}

void RadioTest::movingPendingInvalidationDoesNotConfirm()
{
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/pending"), std::string("pending"), {std::string("rock")}, 2000,
                      100, true),
        makeCandidate(std::string("/future"), std::string("future"), {std::string("rock")}, 2000),
    };
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(std::string("/anchor"), std::string("anchor"), {std::string("jazz")}, 2000),
    };
    const std::unordered_map<std::string, double> genreIdf{
        {"rock", 4.0},
        {"jazz", 4.0},
    };
    std::mt19937_64 retainedRng(32u);
    std::mt19937_64 invalidatedRng(32u);
    RadioSession retained(pool, {}, genreIdf, anchors, RadioSession::ContextMode::MovingContext,
                          30, 1'000'000'000, &retainedRng);
    RadioSession invalidated(pool, {}, genreIdf, anchors, RadioSession::ContextMode::MovingContext,
                             30, 1'000'000'000, &invalidatedRng);
    const std::unordered_set<std::string> holdFuture{"/future"};
    NT_COMPARE(retained.nextTracks(1, holdFuture, resolvePathToTrack).size(), 1);
    NT_COMPARE(invalidated.nextTracks(1, holdFuture, resolvePathToTrack).size(), 1);
    invalidated.retainPendingPaths({"/not-pending"});

    const Json invalidatedState = invalidated.constraintState();
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(invalidatedState, "pendingPaths").size(), 0u);
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(invalidatedState, "confirmedContext").size(), 0u);

    const std::vector<Track> retainedFuture = retained.nextTracks(1, {}, resolvePathToTrack);
    const std::vector<Track> invalidatedFuture = invalidated.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(retainedFuture.size(), 1);
    NT_COMPARE(invalidatedFuture.size(), 1);
    NT_COMPARE(retainedFuture.front().path, std::string("/future"));
    NT_COMPARE(invalidatedFuture.front().path, std::string("/future"));
    const double retainedGenre = componentValue(retained.reasonComponentsFor("/future"),
                                                std::string("genre"));
    NT_VERIFY(retainedGenre > 0.0);
    NT_VERIFY((invalidated.reasonFor("/future").find("genre") == std::string::npos));
}

void RadioTest::movingConfirmedContextSurvivesPendingReconciliation()
{
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/started"), std::string("started"), {std::string("rock")}, 2000,
                      100, true),
        makeCandidate(std::string("/future"), std::string("future"), {std::string("rock")}, 2000),
    };
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(std::string("/anchor"), std::string("anchor"), {std::string("jazz")}, 2000),
    };
    const std::unordered_map<std::string, double> genreIdf{
        {"rock", 4.0},
        {"jazz", 4.0},
    };
    std::mt19937_64 rng(33u);
    RadioSession session(pool, {}, genreIdf, anchors, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000, &rng);
    const std::unordered_set<std::string> holdFuture{"/future"};
    const std::vector<Track> started = session.nextTracks(1, holdFuture, resolvePathToTrack);
    NT_COMPARE(started.size(), 1);
    session.notePlayed(started.front());
    session.retainPendingPaths({});

    const Json state = session.constraintState();
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(state, "pendingPaths").size(), 0u);
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(state, "confirmedContext").size(), 1u);
    const std::vector<Track> future = session.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(future.size(), 1);
    NT_COMPARE(future.front().path, std::string("/future"));
    NT_VERIFY((session.reasonFor("/future").find("genre") != std::string::npos));
}

void RadioTest::movingConfirmedWeightsOutliveArtistThrottle()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 5; ++i) {
        pool.push_back(makeCandidate(std::string("/confirmed") + std::to_string(i) + "", std::string("artist") + std::to_string(i) + "",
                                     {std::string("genre") + std::to_string(i) + ""}, 2000));
    }
    RadioSession session(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000);
    for (std::size_t i = 0; i < pool.size(); ++i) {
        session.notePlayed(playedTrack(pool.at(i).path, std::string("Artist ") + std::to_string(i)));
    }

    const Json state = session.constraintState();
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(state, "recentArtists").size(), 3u);
    const Json rows = muzaiten::native::getArrayOrEmpty(state, "confirmedContext");
    NT_COMPARE(rows.size(), 5u);
    const double decay = std::exp2(-1.0 / 3.0);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const double expected = std::pow(decay, static_cast<double>(rows.size() - i - 1));
        NT_VERIFY(std::abs(muzaiten::native::getDouble(rows[i], "weight") - expected) < 0.000001);
    }
}

void RadioTest::movingConfirmedContextPrunesAtBoundedSize()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 300; ++i) {
        pool.push_back(makeCandidate(std::string("/long-context") + std::to_string(i) + "",
                                     std::string("long-artist") + std::to_string(i) + "", {}, 2000));
    }
    RadioSession session(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000);
    for (const TrackScorer::Candidate &candidate : pool) {
        session.notePlayed(playedTrack(candidate.path, candidate.artistFolded));
    }

    const Json state = session.constraintState();
    const Json rows = muzaiten::native::getArrayOrEmpty(state, "confirmedContext");
    NT_VERIFY(rows.size() < 70u);
    NT_VERIFY(rows.size() > 1u);
    NT_COMPARE(muzaiten::native::getString(rows[rows.size() - 1], "path"), std::string("/long-context299"));
    NT_COMPARE(muzaiten::native::getDouble(rows[rows.size() - 1], "weight"), 1.0);
    NT_VERIFY(muzaiten::native::getDouble(rows[0], "weight") < 1.0);
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(state, "contextCandidates").size(), rows.size());
}

void RadioTest::movingWeightedContextUsesConfirmedFields()
{
    {
        const std::vector<TrackScorer::Candidate> pool{
            makeCandidate(std::string("/played-genre"), std::string("played"), {std::string("jazz")}),
            makeCandidate(std::string("/target-genre"), std::string("target"), {std::string("jazz")}),
        };
        std::mt19937_64 rng(1u);
        RadioSession session(pool, {}, {{"jazz", 2.0}}, {},
                             RadioSession::ContextMode::MovingContext, 30, 1'000'000'000, &rng);
        session.notePlayed(resolvePathToTrack("/played-genre"));
        const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
        NT_COMPARE(picks.size(), 1);
        NT_VERIFY(hasComponent(session.reasonComponentsFor(picks.front().path), std::string("genre")));
    }

    {
        const std::vector<TrackScorer::Candidate> pool{
            makeCandidate(std::string("/played-year"), std::string("played"), {}, 1990),
            makeCandidate(std::string("/target-year"), std::string("target"), {}, 1990),
        };
        std::mt19937_64 rng(2u);
        RadioSession session(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                             30, 1'000'000'000, &rng);
        session.notePlayed(resolvePathToTrack("/played-year"));
        const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
        NT_COMPARE(picks.size(), 1);
        NT_VERIFY(hasComponent(session.reasonComponentsFor(picks.front().path), std::string("era")));
    }

    {
        const std::vector<TrackScorer::Candidate> pool{
            makeCandidate(std::string("/played-sonic"), std::string("played"), {}, 0, -1, false,
                          {}, {}, 120.0, 0.5),
            makeCandidate(std::string("/target-sonic"), std::string("target"), {}, 0, -1, false,
                          {}, {}, 120.0, 0.5),
        };
        std::mt19937_64 rng(3u);
        RadioSession session(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                             30, 1'000'000'000, &rng);
        session.notePlayed(resolvePathToTrack("/played-sonic"));
        const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
        NT_COMPARE(picks.size(), 1);
        const std::vector<TrackScorer::Component> components = session.reasonComponentsFor(picks.front().path);
        NT_VERIFY(hasComponent(components, std::string("tempo")));
        NT_VERIFY(hasComponent(components, std::string("energy")));
    }

    {
        const std::unordered_map<std::int64_t, std::vector<float>> embeddings{
            {1, {1.0F, 0.0F}},
            {2, {1.0F, 0.0F}},
        };
        const std::vector<TrackScorer::Candidate> pool{
            makeCandidate(std::string("/played-audio"), std::string("played"), {}, 0, -1, false,
                          {}, {}, -1.0, -1.0, 1),
            makeCandidate(std::string("/target-audio"), std::string("target"), {}, 0, -1, false,
                          {}, {}, -1.0, -1.0, 2),
        };
        std::mt19937_64 rng(4u);
        RadioSession session(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                             30, 1'000'000'000, &rng, TrackScorer::defaultWeights(), embeddings);
        session.notePlayed(resolvePathToTrack("/played-audio"));
        const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
        NT_COMPARE(picks.size(), 1);
        NT_VERIFY(hasComponent(session.reasonComponentsFor(picks.front().path), std::string("audio")));
    }
}

void RadioTest::movingWeightedContextUsesDecayedFields()
{
    const auto historyState = [](const std::vector<TrackScorer::Candidate> &history,
                                 const std::unordered_map<std::string, double> &genreIdf,
                                 const std::unordered_map<std::int64_t, std::vector<float>> &embeddings) {
        std::mt19937_64 rng(501u);
        RadioSession session(history, {}, genreIdf, {}, RadioSession::ContextMode::MovingContext,
                             30, 1'000'000'000, &rng, TrackScorer::defaultWeights(), embeddings);
        session.notePlayed(resolvePathToTrack(history.at(0).path));
        session.notePlayed(resolvePathToTrack(history.at(1).path));
        return session.constraintState();
    };
    const auto componentFor = [](const Json &state, TrackScorer::Candidate target,
                                 const std::unordered_map<std::string, double> &genreIdf,
                                 const std::unordered_map<std::int64_t, std::vector<float>> &embeddings,
                                 const std::string &component) {
        std::mt19937_64 rng(502u);
        RadioSession session({std::move(target)}, {}, genreIdf, {},
                             RadioSession::ContextMode::MovingContext, 30, 1'000'000'000,
                             &rng, TrackScorer::defaultWeights(), embeddings);
        session.restoreConstraintState(state);
        const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
        if (picks.size() != 1) {
            return -1.0;
        }
        return componentValue(session.reasonComponentsFor(picks.front().path), component);
    };

    {
        const std::vector<TrackScorer::Candidate> history{
            makeCandidate(std::string("/old-genre"), std::string("old-genre"), {std::string("old")}),
            makeCandidate(std::string("/new-genre"), std::string("new-genre"), {std::string("new")}),
        };
        const std::unordered_map<std::string, double> idf{{"old", 4.0}, {"new", 4.0}};
        const Json state = historyState(history, idf, {});
        const double recent = componentFor(
            state, makeCandidate(std::string("/target-new-genre"), std::string("target"), {std::string("new")}),
            idf, {}, std::string("genre"));
        const double older = componentFor(
            state, makeCandidate(std::string("/target-old-genre"), std::string("target"), {std::string("old")}),
            idf, {}, std::string("genre"));
        NT_VERIFY(recent > older + 0.01);
    }

    {
        const std::vector<TrackScorer::Candidate> history{
            makeCandidate(std::string("/old-year"), std::string("old-year"), {}, 1980),
            makeCandidate(std::string("/new-year"), std::string("new-year"), {}, 2020),
        };
        const Json state = historyState(history, {}, {});
        const double recent = componentFor(
            state, makeCandidate(std::string("/target-new-year"), std::string("target"), {}, 2020),
            {}, {}, std::string("era"));
        const double older = componentFor(
            state, makeCandidate(std::string("/target-old-year"), std::string("target"), {}, 1980),
            {}, {}, std::string("era"));
        NT_VERIFY(recent > older + 0.01);
    }

    {
        const std::vector<TrackScorer::Candidate> history{
            makeCandidate(std::string("/old-tempo"), std::string("old-tempo"), {}, 0, -1, false,
                          {}, {}, 100.0, 0.5),
            makeCandidate(std::string("/new-tempo"), std::string("new-tempo"), {}, 0, -1, false,
                          {}, {}, 130.0, 0.5),
        };
        const Json state = historyState(history, {}, {});
        const double recent = componentFor(
            state, makeCandidate(std::string("/target-new-tempo"), std::string("target"), {}, 0, -1, false,
                                 {}, {}, 130.0, 0.5), {}, {}, std::string("tempo"));
        const double older = componentFor(
            state, makeCandidate(std::string("/target-old-tempo"), std::string("target"), {}, 0, -1, false,
                                 {}, {}, 100.0, 0.5), {}, {}, std::string("tempo"));
        NT_VERIFY(recent > older + 0.01);
    }

    {
        const std::vector<TrackScorer::Candidate> history{
            makeCandidate(std::string("/old-energy"), std::string("old-energy"), {}, 0, -1, false,
                          {}, {}, 120.0, 0.0),
            makeCandidate(std::string("/new-energy"), std::string("new-energy"), {}, 0, -1, false,
                          {}, {}, 120.0, 1.0),
        };
        const Json state = historyState(history, {}, {});
        const double recent = componentFor(
            state, makeCandidate(std::string("/target-new-energy"), std::string("target"), {}, 0, -1, false,
                                 {}, {}, 120.0, 1.0), {}, {}, std::string("energy"));
        const double older = componentFor(
            state, makeCandidate(std::string("/target-old-energy"), std::string("target"), {}, 0, -1, false,
                                 {}, {}, 120.0, 0.0), {}, {}, std::string("energy"));
        NT_VERIFY(recent > older + 0.01);
    }

    {
        const std::unordered_map<std::int64_t, std::vector<float>> embeddings{
            {1, {1.0F, 0.0F}},
            {2, {0.0F, 1.0F}},
        };
        const std::vector<TrackScorer::Candidate> history{
            makeCandidate(std::string("/old-audio"), std::string("old-audio"), {}, 0, -1, false,
                          {}, {}, -1.0, -1.0, 1),
            makeCandidate(std::string("/new-audio"), std::string("new-audio"), {}, 0, -1, false,
                          {}, {}, -1.0, -1.0, 2),
        };
        const Json state = historyState(history, {}, embeddings);
        const double recent = componentFor(
            state, makeCandidate(std::string("/target-new-audio"), std::string("target"), {}, 0, -1, false,
                                 {}, {}, -1.0, -1.0, 2), {}, embeddings, std::string("audio"));
        const double older = componentFor(
            state, makeCandidate(std::string("/target-old-audio"), std::string("target"), {}, 0, -1, false,
                                 {}, {}, -1.0, -1.0, 1), {}, embeddings, std::string("audio"));
        NT_VERIFY(recent > older + 0.01);
    }
}

void RadioTest::movingRestoredStateValidatesSnapshots()
{
    const TrackScorer::Candidate live = makeCandidate(
        std::string("/live"), std::string("live"), {std::string("live")}, 2020, 80, true,
        std::string("live\nalbum"), std::string("song:live"), 120.0, 0.5, 7);
    std::mt19937_64 rng(503u);
    RadioSession source({live}, {}, {{"live", 2.0}}, {},
                        RadioSession::ContextMode::MovingContext, 30, 1'000'000'000, &rng);
    source.notePlayed(resolvePathToTrack(live.path));
    Json state = source.constraintState();

    const Json originalCandidates = muzaiten::native::getArrayOrEmpty(state, "contextCandidates");
    NT_COMPARE(originalCandidates.size(), 1u);
    const Json liveRow = originalCandidates[0];

    Json malformedLive = liveRow;
    malformedLive["contentGroupId"] = "9223372036854775808";
    malformedLive["genresFolded"] = Json::array({"corrupt"});
    malformedLive["hasUserRating"] = 1;

    Json unreferenced = liveRow;
    unreferenced["path"] = "/unreferenced";
    unreferenced["sourcePath"] = "/unreferenced";
    unreferenced["songKey"] = "song:unreferenced";

    Json foreign = liveRow;
    foreign["path"] = "/foreign";
    foreign["sourcePath"] = "/foreign";
    foreign["songKey"] = "song:foreign";
    foreign["artistFolded"] = "foreign";
    foreign["albumKey"] = "foreign\nalbum";
    foreign["contentGroupId"] = "9223372036854775808";

    Json mismatchedAlias = liveRow;
    mismatchedAlias["path"] = "/alias";
    mismatchedAlias["sourcePath"] = live.path;
    mismatchedAlias["songKey"] = "song:mismatch";

    state["confirmedContext"] = Json::array({
        Json::object({{"path", live.path}, {"weight", 1.0}}),
        Json::object({{"path", "/foreign"}, {"weight", 1.0}}),
    });
    state["pendingPaths"] = Json::array({"/alias"});
    state["contextCandidates"] = Json::array({
        malformedLive, liveRow, unreferenced, foreign, mismatchedAlias,
    });

    RadioSession restored({live}, {}, {{"live", 2.0}}, {},
                          RadioSession::ContextMode::MovingContext, 30, 1'000'000'000);
    restored.restoreConstraintState(state);
    const Json restoredState = restored.constraintState();
    const Json confirmed = muzaiten::native::getArrayOrEmpty(restoredState, "confirmedContext");
    NT_COMPARE(confirmed.size(), 1u);
    NT_COMPARE(muzaiten::native::getString(confirmed[0], "path"), live.path);
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(restoredState, "pendingPaths").size(), 0u);

    const Json candidates = muzaiten::native::getArrayOrEmpty(restoredState, "contextCandidates");
    NT_COMPARE(candidates.size(), 1u);
    const Json &restoredLive = candidates[0];
    NT_COMPARE(muzaiten::native::getString(restoredLive, "path"), live.path);
    NT_COMPARE(muzaiten::native::getString(restoredLive, "contentGroupId"), std::string("7"));
    NT_COMPARE(muzaiten::native::getStringList(restoredLive, "genresFolded"),
               std::vector<std::string>{"live"});
    NT_COMPARE(muzaiten::native::getBool(restoredLive, "hasUserRating"), true);
}

void RadioTest::movingRestoredHistoryIsBounded()
{
    std::mt19937_64 rng(504u);
    RadioSession session({}, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000, &rng);
    Json state = session.constraintState();
    Json confirmed = Json::array();
    Json candidates = Json::array();
    for (int i = 0; i < 80; ++i) {
        const std::string path = std::string("/restored-history") + std::to_string(i);
        confirmed.push_back(Json::object({{"path", path}, {"weight", 1.0}}));
        candidates.push_back(Json::object({
            {"path", path},
            {"contentGroupId", "-1"},
            {"songKey", std::string("path:") + path},
            {"artistFolded", std::string("artist") + std::to_string(i)},
            {"albumKey", std::string("album") + std::to_string(i)},
            {"genresFolded", Json::array()},
            {"year", 0},
            {"tempoBpm", -1.0},
            {"energy", -1.0},
            {"effectiveRating0To100", -1},
            {"hasUserRating", false},
            {"sourcePath", path},
        }));
    }
    state["confirmedContext"] = std::move(confirmed);
    state["contextCandidates"] = std::move(candidates);

    session.restoreConstraintState(state);
    const Json restoredState = session.constraintState();
    const Json restored = muzaiten::native::getArrayOrEmpty(restoredState, "confirmedContext");
    NT_COMPARE(restored.size(), 60u);
    NT_COMPARE(muzaiten::native::getString(restored[0], "path"),
               std::string("/restored-history20"));
    NT_COMPARE(muzaiten::native::getString(restored[restored.size() - 1], "path"),
               std::string("/restored-history79"));
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(restoredState, "contextCandidates").size(), 60u);
}

void RadioTest::movingRestoredConfirmedRowsFilterBeforeBound()
{
    std::mt19937_64 rng(506u);
    RadioSession session({}, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000, &rng);
    Json state = session.constraintState();
    Json confirmed = Json::array();
    Json candidates = Json::array();
    for (int i = 0; i < 60; ++i) {
        const std::string path = std::string("/valid-confirmed") + std::to_string(i);
        confirmed.push_back(Json::object({{"path", path}, {"weight", 1.0}}));
        candidates.push_back(Json::object({
            {"path", path},
            {"contentGroupId", "-1"},
            {"songKey", std::string("song:") + path},
            {"artistFolded", std::string("artist") + std::to_string(i)},
            {"albumKey", std::string("album") + std::to_string(i)},
            {"genresFolded", Json::array()},
            {"year", 0},
            {"tempoBpm", -1.0},
            {"energy", -1.0},
            {"effectiveRating0To100", -1},
            {"hasUserRating", false},
            {"sourcePath", path},
        }));
    }
    confirmed.push_back(Json::object({{"path", "/missing-confirmed"}, {"weight", 1.0}}));
    state["confirmedContext"] = std::move(confirmed);
    state["contextCandidates"] = std::move(candidates);

    session.restoreConstraintState(state);
    const Json restored = muzaiten::native::getArrayOrEmpty(session.constraintState(), "confirmedContext");
    NT_COMPARE(restored.size(), 60u);
    NT_COMPARE(muzaiten::native::getString(restored[0], "path"),
               std::string("/valid-confirmed0"));
    NT_COMPARE(muzaiten::native::getString(restored[restored.size() - 1], "path"),
               std::string("/valid-confirmed59"));
}

void RadioTest::movingPendingOnlyGhostSnapshotIsRejected()
{
    std::mt19937_64 rng(507u);
    RadioSession session({}, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000, &rng);
    Json state = session.constraintState();
    const std::string path = "/pending-ghost";
    state["pendingPaths"] = Json::array({path});
    state["contextCandidates"] = Json::array({Json::object({
        {"path", path},
        {"contentGroupId", "-1"},
        {"songKey", "song:pending-ghost"},
        {"artistFolded", "ghost"},
        {"albumKey", "ghost\nalbum"},
        {"genresFolded", Json::array()},
        {"year", 0},
        {"tempoBpm", -1.0},
        {"energy", -1.0},
        {"effectiveRating0To100", -1},
        {"hasUserRating", false},
        {"sourcePath", path},
    })});

    session.restoreConstraintState(state);
    const Json restored = session.constraintState();
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(restored, "pendingPaths").size(), 0u);
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(restored, "confirmedContext").size(), 0u);
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(restored, "contextCandidates").size(), 0u);
}

void RadioTest::movingAliasCollisionRejectsUnrelatedDestination()
{
    const TrackScorer::Candidate source = makeCandidate(
        std::string("/alias-source"), std::string("source"), {std::string("rock")}, 2000,
        -1, false, std::string("source\nalbum"), std::string("song:source"));
    const TrackScorer::Candidate destination = makeCandidate(
        std::string("/alias-destination"), std::string("destination"), {std::string("jazz")}, 1990,
        -1, false, std::string("destination\nalbum"), std::string("song:destination"));
    std::mt19937_64 rng(508u);
    RadioSession session({source, destination}, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000, &rng);
    Json state = session.constraintState();
    state["confirmedContext"] = Json::array({
        Json::object({{"path", destination.path}, {"weight", 1.0}}),
    });
    state["pendingPaths"] = Json::array({destination.path});
    state["contextCandidates"] = Json::array({Json::object({
        {"path", destination.path},
        {"contentGroupId", "-1"},
        {"songKey", source.songKey},
        {"artistFolded", source.artistFolded},
        {"albumKey", source.albumKey},
        {"genresFolded", Json::array({"rock"})},
        {"year", source.year},
        {"tempoBpm", -1.0},
        {"energy", -1.0},
        {"effectiveRating0To100", -1},
        {"hasUserRating", false},
        {"sourcePath", source.path},
    })});

    session.restoreConstraintState(state);
    const Json restored = session.constraintState();
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(restored, "confirmedContext").size(), 0u);
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(restored, "pendingPaths").size(), 0u);
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(restored, "contextCandidates").size(), 0u);
}

void RadioTest::movingSinglePermanentVectorPreservesLegacySequence()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 8; ++i) {
        pool.push_back(makeCandidate(std::string("/legacy") + std::to_string(i) + "",
                                     std::string("legacy-artist") + std::to_string(i) + "",
                                     {std::string("rock")}, 2000));
    }
    const TrackScorer::Candidate seed = makeCandidate(
        std::string("/legacy-seed"), std::string("legacy-seed"), {std::string("rock")}, 2000);
    std::mt19937_64 legacyRng(505u);
    std::mt19937_64 vectorRng(505u);
    RadioSession legacy(pool, {}, {{"rock", 2.0}}, seed,
                        30, 1'000'000'000, &legacyRng);
    RadioSession vector(pool, {}, {{"rock", 2.0}}, {seed},
                        RadioSession::ContextMode::PermanentAnchor, 30, 1'000'000'000,
                        &vectorRng);

    NT_COMPARE(trackPaths(legacy.nextTracks(5, {}, resolvePathToTrack)),
             trackPaths(vector.nextTracks(5, {}, resolvePathToTrack)));
    NT_COMPARE(legacyRng(), vectorRng());
    const Json legacyState = legacy.constraintState();
    NT_VERIFY(!muzaiten::native::hasField(legacyState, "pendingPaths"));
    NT_VERIFY(!muzaiten::native::hasField(legacyState, "rngState"));
    NT_VERIFY(!muzaiten::native::hasField(legacyState, "confirmedContext"));
}

void RadioTest::movingAnchorsRoundRobinIsReproducible()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 8; ++i) {
        pool.push_back(makeCandidate(std::string("/round") + std::to_string(i) + "", std::string("artist") + std::to_string(i) + "", {}));
    }
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(std::string("/anchor0"), std::string("anchor0"), {}),
        makeCandidate(std::string("/anchor1"), std::string("anchor1"), {}),
        makeCandidate(std::string("/anchor2"), std::string("anchor2"), {}),
    };
    std::mt19937_64 rngA(34u);
    std::mt19937_64 rngB(34u);
    RadioSession first(pool, {}, {}, anchors, RadioSession::ContextMode::MovingContext,
                       30, 1'000'000'000, &rngA);
    RadioSession second(pool, {}, {}, anchors, RadioSession::ContextMode::MovingContext,
                        30, 1'000'000'000, &rngB);

    const std::vector<Track> firstRound = first.nextTracks(3, {}, resolvePathToTrack);
    const Json firstState = first.constraintState();
    const std::vector<std::string> firstOrder = muzaiten::native::getStringList(firstState, "anchorRoundOrder");
    NT_COMPARE(firstRound.size(), 3u);
    NT_COMPARE(firstOrder.size(), 3u);
    NT_COMPARE(muzaiten::native::getInt(firstState, "anchorCursor"), 3);
    std::unordered_set<std::string> firstIdentities(firstOrder.begin(), firstOrder.end());
    NT_COMPARE(firstIdentities, std::unordered_set<std::string>({"path:/anchor0",
                                              "path:/anchor1",
                                              "path:/anchor2"}));

    const std::vector<Track> secondRound = first.nextTracks(3, {}, resolvePathToTrack);
    const Json secondState = first.constraintState();
    const std::vector<std::string> secondOrder = muzaiten::native::getStringList(secondState, "anchorRoundOrder");
    NT_COMPARE(secondRound.size(), 3u);
    NT_COMPARE(secondOrder.size(), 3u);
    NT_COMPARE(muzaiten::native::getInt(secondState, "anchorCursor"), 3);
    std::unordered_set<std::string> secondIdentities(secondOrder.begin(), secondOrder.end());
    NT_COMPARE(secondIdentities, std::unordered_set<std::string>({"path:/anchor0",
                                               "path:/anchor1",
                                               "path:/anchor2"}));

    const std::vector<Track> secondFirstRound = second.nextTracks(3, {}, resolvePathToTrack);
    const std::vector<Track> secondSecondRound = second.nextTracks(3, {}, resolvePathToTrack);
    NT_COMPARE(trackPaths(firstRound), trackPaths(secondFirstRound));
    NT_COMPARE(trackPaths(secondRound), trackPaths(secondSecondRound));
}

void RadioTest::multiAnchorSchedulingAndExclusion()
{
    const TrackScorer::Candidate rockAnchor = makeCandidate(
        std::string("/anchor-rock"), std::string("anchor-rock"), {std::string("rock")}, 2000,
        -1, false, std::string("anchor-rock\nalbum"), std::string("song:anchor-rock"));
    const TrackScorer::Candidate jazzAnchor = makeCandidate(
        std::string("/anchor-jazz"), std::string("anchor-jazz"), {std::string("jazz")}, 2000,
        -1, false, std::string("anchor-jazz\nalbum"), std::string("song:anchor-jazz"));
    std::vector<TrackScorer::Candidate> pool{rockAnchor, jazzAnchor,
        makeCandidate(std::string("/anchor-rock-copy"), std::string("anchor-rock-copy"),
                      {std::string("rock")}, 2000, -1, false, {}, rockAnchor.songKey),
        makeCandidate(std::string("/anchor-jazz-copy"), std::string("anchor-jazz-copy"),
                      {std::string("jazz")}, 2000, -1, false, {}, jazzAnchor.songKey)};
    for (int i = 0; i < 7; ++i) {
        pool.push_back(makeCandidate(std::string("/rock-pool") + std::to_string(i) + "",
                                     std::string("rock-pool") + std::to_string(i) + "", {std::string("rock")}, 2000,
                                     -1, false, std::string("rock-album") + std::to_string(i) + ""));
        pool.push_back(makeCandidate(std::string("/jazz-pool") + std::to_string(i) + "",
                                     std::string("jazz-pool") + std::to_string(i) + "", {std::string("jazz")}, 2000,
                                     -1, false, std::string("jazz-album") + std::to_string(i) + ""));
    }
    const std::vector<TrackScorer::Candidate> anchors{rockAnchor, jazzAnchor};
    const std::unordered_map<std::string, double> genreIdf{{"rock", 4.0},
                                          {"jazz", 4.0}};

    const auto checkMode = [&](RadioSession::ContextMode mode) {
        std::mt19937_64 rng(77u);
        RadioSession session(pool, {}, genreIdf, anchors, mode, 30, 1'000'000'000, &rng);
        const std::vector<Track> picks = session.nextTracks(2, {}, resolvePathToTrack);
        NT_COMPARE(picks.size(), 2u);
        const std::vector<std::string> order =
            muzaiten::native::getStringList(session.constraintState(), "anchorRoundOrder");
        NT_COMPARE(order.size(), 2u);
        for (std::size_t i = 0; i < picks.size(); ++i) {
            const std::string expectedGenre = order.at(i).find("rock") != std::string::npos
                ? std::string("rock") : std::string("jazz");
            NT_VERIFY(picks.at(i).path.starts_with("/" + expectedGenre + "-pool"));
            NT_VERIFY(hasComponent(session.reasonComponentsFor(picks.at(i).path), std::string("genre")));
        }
        NT_VERIFY(!vecContains(trackPaths(picks), std::string("/anchor-rock")));
        NT_VERIFY(!vecContains(trackPaths(picks), std::string("/anchor-jazz")));
        NT_VERIFY(!vecContains(trackPaths(picks), std::string("/anchor-rock-copy")));
        NT_VERIFY(!vecContains(trackPaths(picks), std::string("/anchor-jazz-copy")));
    };

    checkMode(RadioSession::ContextMode::MovingContext);
    checkMode(RadioSession::ContextMode::PermanentAnchor);
}

void RadioTest::movingConstraintStateRoundTrips()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 8; ++i) {
        pool.push_back(makeCandidate(std::string("/state") + std::to_string(i) + "", std::string("artist") + std::to_string(i) + "",
                                     {std::string("genre") + std::to_string(i % 2) + ""}));
    }
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(std::string("/state-anchor0"), std::string("state-anchor0"),
                      {std::string("genre0")}),
        makeCandidate(std::string("/state-anchor1"), std::string("state-anchor1"),
                      {std::string("genre1")}),
    };
    const std::unordered_map<std::string, double> genreIdf{
        {"genre0", 2.0},
        {"genre1", 2.0},
    };
    std::mt19937_64 originalRng(35u);
    std::mt19937_64 restoredRng(35u);
    RadioSession original(pool, {}, genreIdf, anchors, RadioSession::ContextMode::MovingContext,
                          30, 1'000'000'000, &originalRng);
    RadioSession restored(pool, {}, genreIdf, anchors, RadioSession::ContextMode::MovingContext,
                          30, 1'000'000'000, &restoredRng);

    const std::vector<Track> originalPrefix = original.nextTracks(2, {}, resolvePathToTrack);
    const std::vector<Track> restoredPrefix = restored.nextTracks(2, {}, resolvePathToTrack);
    NT_COMPARE(trackPaths(originalPrefix), trackPaths(restoredPrefix));
    original.notePlayed(originalPrefix.front());
    restored.notePlayed(restoredPrefix.front());
    NT_COMPARE(trackPaths(original.nextTracks(1, {}, resolvePathToTrack)),
             trackPaths(restored.nextTracks(1, {}, resolvePathToTrack)));
    const Json state = original.constraintState();
    NT_VERIFY(muzaiten::native::hasField(state, "generatedPickCount"));
    NT_VERIFY(muzaiten::native::hasField(state, "confirmedContext"));
    NT_VERIFY(muzaiten::native::hasField(state, "pendingPaths"));
    NT_VERIFY(muzaiten::native::hasField(state, "anchorRoundOrder"));
    NT_VERIFY(muzaiten::native::hasField(state, "anchorCursor"));

    restored.restoreConstraintState(state);
    const std::vector<Track> originalContinuation = original.nextTracks(3, {}, resolvePathToTrack);
    const std::vector<Track> restoredContinuation = restored.nextTracks(3, {}, resolvePathToTrack);
    NT_COMPARE(trackPaths(originalContinuation), trackPaths(restoredContinuation));
    NT_COMPARE(muzaiten::native::dumpJson(original.constraintState()),
               muzaiten::native::dumpJson(restored.constraintState()));
}

void RadioTest::movingStateRestoresAliasesAndRngAcrossReorderedAnchors()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 12; ++i) {
        pool.push_back(makeCandidate(std::string("/restore") + std::to_string(i) + "",
                                     std::string("restore-artist") + std::to_string(i) + "", {}, 2000));
    }
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(std::string("/restore-anchor0"), std::string("anchor0"), {}),
        makeCandidate(std::string("/restore-anchor1"), std::string("anchor1"), {}),
        makeCandidate(std::string("/restore-anchor2"), std::string("anchor2"), {}),
    };
    std::mt19937_64 originalRng(88u);
    RadioSession original(pool, {}, {}, anchors, RadioSession::ContextMode::MovingContext,
                          30, 1'000'000'000, &originalRng);
    NT_COMPARE(original.nextTracks(1, {}, resolvePathToTrack).size(), 1u);
    const Json state = original.constraintState();
    const Json *rngField = muzaiten::native::findField(state, "rngState");
    NT_VERIFY(rngField != nullptr && rngField->is_string());
    const Json orderArr = muzaiten::native::getArrayOrEmpty(state, "anchorRoundOrder");
    NT_VERIFY(!orderArr.empty() && orderArr[0].is_string());

    const std::vector<TrackScorer::Candidate> reordered{anchors.at(2), anchors.at(0), anchors.at(1)};
    std::mt19937_64 restoredRng(999u);
    (void)restoredRng();
    RadioSession restored(pool, {}, {}, reordered, RadioSession::ContextMode::MovingContext,
                          30, 1'000'000'000, &restoredRng);

    const std::vector<Track> originalContinuation = original.nextTracks(4, {}, resolvePathToTrack);
    restored.restoreConstraintState(state);
    const std::vector<Track> restoredContinuation = restored.nextTracks(4, {}, resolvePathToTrack);
    NT_COMPARE(trackPaths(restoredContinuation), trackPaths(originalContinuation));
    NT_COMPARE(muzaiten::native::dumpJson(restored.constraintState()),
               muzaiten::native::dumpJson(original.constraintState()));
}

void RadioTest::movingUnresolvedAttemptsDoNotRecordState()
{
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/unresolved"), std::string("unresolved"), {}, 2000),
        makeCandidate(std::string("/resolved"), std::string("resolved"), {}, 2000),
    };
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(std::string("/unresolved-anchor0"), std::string("anchor0"), {}),
        makeCandidate(std::string("/unresolved-anchor1"), std::string("anchor1"), {}),
    };
    std::mt19937_64 rng(90u);
    RadioSession session(pool, {}, {}, anchors, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000, &rng);
    std::vector<std::string> attempts;
    const std::vector<Track> picks = session.nextTracks(1, {}, [&](const std::string &path) {
        attempts.push_back(path);
        return attempts.size() == 1 ? Track{} : resolvePathToTrack(path);
    });

    NT_COMPARE(attempts.size(), 2u);
    NT_COMPARE(picks.size(), 1u);
    NT_VERIFY(attempts.front() != picks.front().path);
    const Json state = session.constraintState();
    NT_COMPARE(muzaiten::native::getInt(state, "generatedPickCount"), 1);
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(state, "pendingPaths").size(), 1u);
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(state, "confirmedContext").size(), 0u);
    NT_COMPARE(muzaiten::native::getInt(state, "anchorCursor"), 1);
    NT_VERIFY(!jsonArrayContainsString(muzaiten::native::getArrayOrEmpty(state, "usedPaths"), attempts.front()));
    NT_VERIFY(session.reasonFor(attempts.front()).empty());
    NT_VERIFY(!session.reasonFor(picks.front().path).empty());

    std::vector<TrackScorer::Candidate> sameAlbum;
    for (int i = 0; i < 4; ++i) {
        sameAlbum.push_back(makeCandidate(std::string("/same-album") + std::to_string(i) + "",
                                          std::string("same-album-artist") + std::to_string(i) + "", {}, 2000,
                                          -1, false, std::string("same-album")));
    }
    std::mt19937_64 albumRng(91u);
    RadioSession albumSession(sameAlbum, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                              30, 1'000'000'000, &albumRng);
    int albumAttempts = 0;
    const std::vector<Track> albumPicks = albumSession.nextTracks(1, {}, [&](const std::string &path) {
        ++albumAttempts;
        return albumAttempts <= 3 ? Track{} : resolvePathToTrack(path);
    });
    NT_COMPARE(albumAttempts, 4);
    NT_COMPARE(albumPicks.size(), 1u);
    NT_COMPARE(muzaiten::native::getInt(
                   muzaiten::native::getObjectOrEmpty(albumSession.constraintState(), "albumGroupCounts"),
                   "same-album"),
               1);
}

void RadioTest::movingAliasRewritesPendingIdentity()
{
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/worker"), std::string("worker"), {std::string("rock")}),
    };
    RadioSession session(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000);
    const std::vector<Track> picks = session.nextTracks(1, {}, [](const std::string &path) {
        return resolvePathToTrack(path);
    });
    NT_COMPARE(picks.size(), 1u);
    const std::vector<std::string> pending =
        muzaiten::native::getStringList(session.constraintState(), "pendingPaths");
    NT_COMPARE(pending.size(), 1u);
    NT_COMPARE(pending.front(), std::string("/worker"));

    session.aliasResolvedPath("/worker", "/resolved");
    const Json aliased = session.constraintState();
    const std::vector<std::string> aliasedPending = muzaiten::native::getStringList(aliased, "pendingPaths");
    NT_COMPARE(aliasedPending.size(), 1u);
    NT_COMPARE(aliasedPending.front(), std::string("/resolved"));
    const Json contextCandidates = muzaiten::native::getArrayOrEmpty(aliased, "contextCandidates");
    NT_COMPARE(contextCandidates.size(), 1u);
    NT_COMPARE(muzaiten::native::getString(contextCandidates[0], "sourcePath"),
               std::string("/worker"));

    RadioSession fresh(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                       30, 1'000'000'000);
    fresh.restoreConstraintState(aliased);
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(fresh.constraintState(), "pendingPaths").size(), 1u);
    fresh.notePlayed(resolvePathToTrack("/resolved"));
    const Json confirmed = muzaiten::native::getArrayOrEmpty(fresh.constraintState(), "confirmedContext");
    NT_COMPARE(confirmed.size(), 1u);
    NT_COMPARE(muzaiten::native::getString(confirmed[0], "path"), std::string("/resolved"));

    Json corruptedAlias = aliased;
    Json aliasRow = muzaiten::native::getArrayOrEmpty(corruptedAlias, "contextCandidates")[0];
    aliasRow["genresFolded"] = Json::array({"jazz"});
    aliasRow["year"] = 1900;
    aliasRow["tempoBpm"] = 60.0;
    aliasRow["energy"] = 0.1;
    corruptedAlias["contextCandidates"] = Json::array({aliasRow});

    const TrackScorer::Candidate targetRock = makeCandidate(
        std::string("/target-rock"), std::string("target-rock"), {std::string("rock")});
    const TrackScorer::Candidate targetJazz = makeCandidate(
        std::string("/target-jazz"), std::string("target-jazz"), {std::string("jazz")});
    std::mt19937_64 scoringRng(92u);
    RadioSession scoring({pool.front(), targetRock, targetJazz}, {},
                         {{"rock", 4.0}, {"jazz", 4.0}}, {},
                         RadioSession::ContextMode::MovingContext, 30, 1'000'000'000, &scoringRng);
    scoring.restoreConstraintState(corruptedAlias);
    const Json restoredCandidates = muzaiten::native::getArrayOrEmpty(scoring.constraintState(), "contextCandidates");
    NT_COMPARE(muzaiten::native::getStringList(restoredCandidates[0], "genresFolded"),
               std::vector<std::string>{"rock"});
    scoring.notePlayed(resolvePathToTrack("/resolved"));
    const std::vector<Track> scoringPick = scoring.nextTracks(
        1, std::unordered_set<std::string>{"/target-jazz"}, resolvePathToTrack);
    NT_COMPARE(scoringPick.size(), 1u);
    NT_VERIFY(hasComponent(scoring.reasonComponentsFor(scoringPick.front().path), std::string("genre")));
}

void RadioTest::movingForeignTrackSurvivesFreshRestore()
{
    RadioSession session({}, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000);
    Track foreign;
    foreign.path = "/foreign-user-choice";
    foreign.title = "Manual Song";
    foreign.artistName = "Foreign Artist";
    foreign.albumArtistName = "Foreign Artist";
    foreign.albumTitle = "Manual Album";
    foreign.originalDate = "1999-05-01";
    foreign.musicBrainz.recordingId = "foreign-recording";
    foreign.effectiveRating0To100 = 80;
    foreign.hasUserRating = true;
    session.notePlayed(foreign);

    const Json state = session.constraintState();
    NT_COMPARE(muzaiten::native::getArrayOrEmpty(state, "confirmedContext").size(), 1u);
    const Json candidates = muzaiten::native::getArrayOrEmpty(state, "contextCandidates");
    NT_COMPARE(candidates.size(), 1u);
    const Json &candidate = candidates[0];
    NT_COMPARE(muzaiten::native::getString(candidate, "path"), foreign.path);
    NT_COMPARE(muzaiten::native::getString(candidate, "artistFolded"), std::string("foreign artist"));
    NT_COMPARE(muzaiten::native::getInt(candidate, "year"), 1999);
    NT_COMPARE(muzaiten::native::getString(candidate, "songKey"),
               std::string("mbid:foreign-recording"));

    RadioSession restored({}, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                          30, 1'000'000'000);
    restored.restoreConstraintState(state);
    const Json restoredState = restored.constraintState();
    const Json restoredConfirmed = muzaiten::native::getArrayOrEmpty(restoredState, "confirmedContext");
    NT_COMPARE(restoredConfirmed.size(), 1u);
    NT_COMPARE(muzaiten::native::getString(restoredConfirmed[0], "path"), foreign.path);
}

void RadioTest::isEarlySkipUsesHalfDurationCappedAtFourMinutes()
{
    // Half-duration rule for a short track (mirrors the ListenHistoryStore /
    // ListenTracker examples: a 4-minute track's threshold is 120 s).
    NT_VERIFY(RadioSession::isEarlySkip(30000, 240000));
    NT_VERIFY(!RadioSession::isEarlySkip(200000, 240000));

    // The 4-minute cap kicks in for a long track (here ~16.7 min): half the
    // duration would be 500 s, but the threshold caps at 240 s.
    NT_VERIFY(RadioSession::isEarlySkip(200000, 1000000));
    NT_VERIFY(!RadioSession::isEarlySkip(250000, 1000000));

    // Unknown duration (<= 0) falls back to the 4-minute cap outright.
    NT_VERIFY(RadioSession::isEarlySkip(200000, 0));
    NT_VERIFY(!RadioSession::isEarlySkip(250000, 0));
}

void RadioTest::anchorlessSessionDriftsFromPlayedContext()
{
    const auto buildPool = []() {
        return std::vector<TrackScorer::Candidate>{
            makeCandidate(std::string("/feed"), std::string("feed"), {std::string("rock")}, 2000),
            makeCandidate(std::string("/rock"), std::string("rock"), {std::string("rock")}, 2000),
        };
    };
    const std::unordered_map<std::string, double> genreIdf{{"rock", 2.0}};

    std::mt19937_64 rngA(44u);
    RadioSession noContext(buildPool(), {}, genreIdf, 30, 1'000'000'000, &rngA);
    const std::vector<Track> before = noContext.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(before.size(), 1);
    NT_VERIFY2(!(noContext.reasonFor(before.front().path).find("genre") != std::string::npos),
             "anchorless session had genre context before notePlayed");

    std::mt19937_64 rngB(44u);
    RadioSession drifted(buildPool(), {}, genreIdf, 30, 1'000'000'000, &rngB);
    drifted.notePlayed(resolvePathToTrack("/feed"));
    const std::vector<Track> after = drifted.nextTracks(1, {}, resolvePathToTrack);
    NT_COMPARE(after.size(), 1);
    NT_COMPARE(after.front().path, std::string("/rock"));
    NT_VERIFY2((drifted.reasonFor(after.front().path).find("genre") != std::string::npos),
             "anchorless session did not use notePlayed genre context");
}

void RadioTest::syntheticArtistSeedThrottlesSeedArtistAndIsNotPickable()
{
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/same"), std::string("seed artist"), {std::string("rock")}, 2000, 100, true),
        makeCandidate(std::string("/other"), std::string("other artist"), {std::string("rock")}, 2000, 60, true),
    };
    TrackScorer::Candidate seed = ArtistRadio::syntheticSeedCandidate(
        "Seed Artist", {"rock"}, 2000);
    std::mt19937_64 rng(7u);
    RadioSession session(pool, {}, {{"rock", 2.0}}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(2, {}, resolvePathToTrack);
    NT_COMPARE(picks.size(), 1);
    NT_COMPARE(picks.front().path, std::string("/other"));
    for (const Track &pick : picks) {
        NT_VERIFY(!pick.path.empty());
    }
}

void RadioTest::foreignNotePlayedEntersRollingConstraints()
{
    const std::string foreignSongKey = FoldKey::songKey("foreign-rec", "Foreign",
                                                    "Manual Song");
    const std::string foreignAlbum = FoldKey::albumKey("Foreign", "Manual Album");
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/manual-foreign"), std::string("foreign"),
                      {std::string("rock")}, 2000, 100, true,
                      foreignAlbum, foreignSongKey),
        makeCandidate(std::string("/same-artist"), std::string("foreign"),
                      {std::string("rock")}, 2000, 100, true,
                      std::string("same-artist\nalbum"), std::string("song:same-artist")),
        makeCandidate(std::string("/same-song"), std::string("other"),
                      {std::string("rock")}, 2000, 100, true,
                      std::string("same-song\nalbum"), foreignSongKey),
        makeCandidate(std::string("/same-album"), std::string("album-a"),
                      {std::string("rock")}, 2000, 100, true,
                      foreignAlbum, std::string("song:album-a")),
        makeCandidate(std::string("/same-album-2"), std::string("album-b"),
                      {std::string("rock")}, 2000, 100, true,
                      foreignAlbum, std::string("song:album-b")),
        makeCandidate(std::string("/same-album-3"), std::string("album-c"),
                      {std::string("rock")}, 2000, 100, true,
                      foreignAlbum, std::string("song:album-c")),
        makeCandidate(std::string("/rock-target"), std::string("target"),
                      {std::string("rock")}, 2000, 100, true,
                      std::string("target\nalbum"), std::string("song:target")),
    };
    const std::unordered_map<std::string, double> genreIdf{{"rock", 2.0}};
    RadioSession session(pool, {}, genreIdf, 30, 1'000'000'000);

    Track foreign;
    foreign.path = "/manual-foreign";
    foreign.title = "Manual Song";
    foreign.artistName = "Foreign";
    foreign.albumArtistName = "Foreign";
    foreign.albumTitle = "Manual Album";
    foreign.musicBrainz.recordingId = "foreign-rec";
    foreign.musicBrainz.releaseGroupId = "foreign-rg";
    session.notePlayed(foreign);

    const std::vector<Track> picks = session.nextTracks(10, {}, resolvePathToTrack);
    std::unordered_set<std::string> pickedPaths;
    for (const Track &pick : picks) {
        pickedPaths.insert(pick.path);
    }

    NT_VERIFY(!pickedPaths.contains("/same-artist"));
    NT_VERIFY(!pickedPaths.contains("/same-song"));
    int sameAlbumPicks = 0;
    for (const std::string &path : {std::string("/same-album"), std::string("/same-album-2"),
                                   std::string("/same-album-3")}) {
        if (pickedPaths.contains(path)) {
            ++sameAlbumPicks;
        }
    }
    NT_COMPARE(sameAlbumPicks, 1);
    NT_VERIFY(pickedPaths.contains("/rock-target"));
    NT_VERIFY2((session.reasonFor("/rock-target").find("genre") != std::string::npos),
             "foreign notePlayed track did not enter the rolling genre context");
}

void RadioTest::constraintStateRoundTripPreservesSequencing()
{
    const std::string usedSongKey = std::string("song:already-used");
    const std::string cappedAlbum = std::string("album:already-capped");
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/used-a"), std::string("used-a"), {}, 0, -1, false,
                      std::string("album:used-a"), usedSongKey),
        makeCandidate(std::string("/used-b"), std::string("used-b"), {}, 0, -1, false,
                      std::string("album:used-b"), usedSongKey),
        makeCandidate(std::string("/album-a"), std::string("album-a"), {}, 0, -1, false,
                      cappedAlbum, std::string("song:album-a")),
        makeCandidate(std::string("/album-b"), std::string("album-b"), {}, 0, -1, false,
                      cappedAlbum, std::string("song:album-b")),
        makeCandidate(std::string("/album-c"), std::string("album-c"), {}, 0, -1, false,
                      cappedAlbum, std::string("song:album-c")),
        makeCandidate(std::string("/recent-feed"), std::string("recent"), {}, 0, -1, false,
                      std::string("album:recent-feed"), std::string("song:recent-feed")),
        makeCandidate(std::string("/recent-c"), std::string("recent"), {}, 0, -1, false,
                      std::string("album:recent-c"), std::string("song:recent-c")),
        makeCandidate(std::string("/allowed"), std::string("allowed"), {}, 0, -1, false,
                      std::string("album:allowed"), std::string("song:allowed")),
    };

    RadioSession original(pool, {}, {}, 30, 1'000'000'000);
    original.notePlayed(playedTrack(std::string("/used-a"), std::string("Used A")));
    original.notePlayed(playedTrack(std::string("/album-a"), std::string("Album A")));
    original.notePlayed(playedTrack(std::string("/album-b"), std::string("Album B")));
    original.notePlayed(playedTrack(std::string("/recent-feed"), std::string("Recent")));

    RadioSession restored(pool, {}, {}, 30, 1'000'000'000);
    restored.restoreConstraintState(original.constraintState());
    const std::vector<Track> picks = restored.nextTracks(10, {}, resolvePathToTrack);

    std::unordered_set<std::string> pickedPaths;
    for (const Track &track : picks) {
        pickedPaths.insert(track.path);
    }
    NT_VERIFY(pickedPaths.contains("/allowed"));
    NT_VERIFY(!pickedPaths.contains("/used-b"));
    NT_VERIFY(!pickedPaths.contains("/album-c"));
    NT_VERIFY(!pickedPaths.contains("/recent-c"));
}

void RadioTest::restoredSessionContinuesDecay()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 24; ++i) {
        const std::string suffix = std::to_string(i);
        pool.push_back(makeCandidate("/track" + suffix, "artist" + suffix, {}, 0, 100));
    }
    const TrackScorer::Candidate seed = makeCandidate(std::string("/seed"), std::string("seed"), {});
    const auto ratingOfNextPick = [](RadioSession &session) {
        const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
        NT_COMPARE(picks.size(), std::size_t{1});
        return componentValue(session.reasonComponentsFor(picks.front().path), std::string("rating"));
    };

    // Seeded and anchorless sessions restore through different constructors.
    for (const bool seeded : {true, false}) {
        const auto fresh = [&] {
            return seeded ? RadioSession(pool, {}, {}, seed, 30, 1'000'000'000)
                          : RadioSession(pool, {}, {}, 30, 1'000'000'000);
        };
        RadioSession original = fresh();
        NT_COMPARE(original.nextTracks(10, {}, resolvePathToTrack).size(), std::size_t{10});
        RadioSession restored = fresh();
        restored.restoreConstraintState(original.constraintState());

        const double continued = ratingOfNextPick(original);
        NT_VERIFY(nt::fuzzyCompare(continued, 1.5 * 0.4));
        NT_VERIFY(nt::fuzzyCompare(ratingOfNextPick(restored), continued));
    }
}

void RadioTest::artistConstraintStateMetadataRoundTrips()
{
    RadioSession session({}, {}, {}, ArtistRadio::syntheticSeedCandidate("The Artist", {"rock"}, 1999),
                         30, 1'000'000'000);

    Json root = session.constraintState();
    root["active"] = true;
    root["kind"] = "artist";
    root["artistName"] = "The Artist";
    root["exploration"] = 30;

    const auto parsed = muzaiten::native::parseJsonObject(muzaiten::native::dumpJson(root));
    NT_VERIFY(parsed.has_value());
    NT_COMPARE(muzaiten::native::getString(*parsed, "kind"), std::string("artist"));
    NT_COMPARE(muzaiten::native::getString(*parsed, "artistName"), std::string("The Artist"));
    NT_VERIFY(muzaiten::native::getString(*parsed, "seedPath").empty());
}

// ---- Database + ListenHistoryStore -----------------------------------------

namespace {

Track makeDbTrack(const nt::TempDir &dir, const std::string &filename, const std::vector<std::string> &genres,
                  const std::string &originalDate, const std::string &recordingId = {},
                  const std::string &releaseGroupId = {},
                  const std::vector<std::string> &mediaTags = std::vector<std::string>())
{
    Track track;
    track.path = dir.filePathString("Artist/Album/" + filename);
    track.parentDir = dir.filePathString("Artist/Album");
    track.filename = filename;
    track.title = filename;
    track.artistName = "Artist";
    track.albumArtistName = "Album Artist";
    track.albumTitle = "Album";
    track.originalDate = originalDate;
    track.musicBrainz.recordingId = recordingId;
    track.musicBrainz.releaseGroupId = releaseGroupId;
    track.fileSize = 10;
    track.fileMtime = 20;
    // A scanned track always has a length; radio candidacy now depends on it.
    track.durationMs = 210'000;
    if (!genres.empty() || !mediaTags.empty()) {
        MetadataBlob::FullMetadata meta;
        if (!genres.empty()) {
            std::vector<std::string> gs;
            for (const std::string &g : genres) gs.push_back(g);
            meta.tags.emplace("GENRE", std::move(gs));
        }
        if (!mediaTags.empty()) {
            std::vector<std::string> ms;
            for (const std::string &m : mediaTags) ms.push_back(m);
            meta.tags.emplace("MEDIA", std::move(ms));
        }
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
    }
    return track;
}

struct FeatureNeighborRow {
    std::int64_t contentGroupId = -1;
    std::int64_t neighborGroupId = -1;
    int rank = 0;
    double cosine = 0.0;
};

struct FeatureScalarRow {
    double tempoBpm = -1.0;
    double energy = -1.0;
};

bool execFeatureFixtureSql(muzaiten::native::SqliteDb &db, std::string_view sql, std::string *error)
{
    if (auto res = db.exec(sql); res.has_value()) {
        return true;
    } else if (error != nullptr) {
        *error = res.error() + ": " + std::string(sql);
    }
    return false;
}

std::string createRadioFeatureFixture(const nt::TempDir &dir,
                                      const std::unordered_map<std::string, std::int64_t> &contentGroups,
                                      std::string *error,
                                      const std::vector<FeatureNeighborRow> &neighbors = {},
                                      std::unordered_map<std::int64_t, FeatureScalarRow> scalars = {})
{
    const std::string path = dir.filePathString("features.sqlite");
    auto opened = muzaiten::native::SqliteDb::open(path);
    if (!opened) {
        if (error != nullptr) *error = opened.error();
        return {};
    }
    auto &fixture = *opened;

    bool ok = true;
    ok = ok && execFeatureFixtureSql(fixture, "CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)", error);
    ok = ok && execFeatureFixtureSql(fixture,
                                     "CREATE TABLE files("
                                     " path TEXT PRIMARY KEY,"
                                     " mtime INTEGER NOT NULL,"
                                     " size INTEGER NOT NULL,"
                                     " duration_ms INTEGER,"
                                     " decode_hash TEXT,"
                                     " chromaprint_fp BLOB,"
                                     " content_group_id INTEGER,"
                                     " analyzed_at INTEGER NOT NULL,"
                                     " status TEXT NOT NULL DEFAULT 'ok')",
                                     error);
    ok = ok && execFeatureFixtureSql(fixture,
                                     "CREATE TABLE content_groups(id INTEGER PRIMARY KEY AUTOINCREMENT)",
                                     error);
    ok = ok && execFeatureFixtureSql(fixture,
                                     "CREATE TABLE features("
                                     " content_group_id INTEGER PRIMARY KEY,"
                                     " tempo_bpm REAL,"
                                     " loudness_lufs REAL,"
                                     " loudness_std_db REAL,"
                                     " spectral_centroid_mean_hz REAL,"
                                     " spectral_centroid_std_hz REAL,"
                                     " spectral_flatness_mean REAL,"
                                     " zero_crossing_rate REAL,"
                                     " onset_rate_hz REAL,"
                                     " energy REAL,"
                                     " extractor TEXT NOT NULL,"
                                     " version TEXT NOT NULL)",
                                     error);
    if (!neighbors.empty()) {
        ok = ok && execFeatureFixtureSql(fixture,
                                         "CREATE TABLE embeddings("
                                         " content_group_id INTEGER PRIMARY KEY,"
                                         " model TEXT NOT NULL,"
                                         " version TEXT NOT NULL,"
                                         " dim INTEGER NOT NULL,"
                                         " vector BLOB NOT NULL)",
                                         error);
        ok = ok && execFeatureFixtureSql(fixture,
                                         "CREATE TABLE track_neighbors("
                                         " content_group_id INTEGER NOT NULL,"
                                         " neighbor_group_id INTEGER NOT NULL,"
                                         " rank INTEGER NOT NULL,"
                                         " cosine REAL NOT NULL,"
                                         " PRIMARY KEY(content_group_id, rank))",
                                         error);
    }
    ok = ok && execFeatureFixtureSql(fixture, "INSERT INTO meta(key, value) VALUES('schema_version', '3')", error);

    std::unordered_set<std::int64_t> insertedGroups;
    if (ok) {
        auto group = fixture.prepare("INSERT INTO content_groups(id) VALUES(?)");
        if (!group) {
            if (error != nullptr) *error = group.error();
            ok = false;
        } else {
            for (const auto &[k, v] : contentGroups) {
                (void)k;
                if (v < 0 || insertedGroups.contains(v)) continue;
                group->resetAndClear();
                group->bind(1, v);
                if (auto res = group->exec(); !res) {
                    if (error != nullptr) *error = res.error();
                    ok = false;
                    break;
                }
                insertedGroups.insert(v);
            }
        }
    }

    if (ok) {
        auto insert = fixture.prepare(
            "INSERT INTO files(path, mtime, size, duration_ms, decode_hash, chromaprint_fp, "
            "content_group_id, analyzed_at, status) VALUES(?, 1, 1, 1000, ?, ?, ?, 1000, 'ok')");
        if (!insert) {
            if (error != nullptr) *error = insert.error();
            ok = false;
        } else {
            const std::array<std::uint8_t, 4> fp{0x01, 0x02, 0x03, 0x04};
            for (const auto &[k, v] : contentGroups) {
                insert->resetAndClear();
                insert->bind(1, k);
                insert->bind(2, std::string("hash-") + std::to_string(v));
                insert->bindBlob(3, fp);
                if (v >= 0) insert->bind(4, v);
                else insert->bindNull(4);
                if (auto res = insert->exec(); !res) {
                    if (error != nullptr) *error = res.error();
                    ok = false;
                    break;
                }
            }
        }
    }

    if (ok) {
        auto insert = fixture.prepare(
            "INSERT INTO features(content_group_id, tempo_bpm, loudness_lufs, loudness_std_db, "
            "spectral_centroid_mean_hz, spectral_centroid_std_hz, spectral_flatness_mean, "
            "zero_crossing_rate, onset_rate_hz, energy, extractor, version) "
            "VALUES(?, ?, NULL, NULL, NULL, NULL, NULL, NULL, NULL, ?, 'fixture', ?)");
        if (!insert) {
            if (error != nullptr) *error = insert.error();
            ok = false;
        } else {
            for (const auto &[gid, row] : scalars) {
                insert->resetAndClear();
                insert->bind(1, gid);
                if (row.tempoBpm > 0.0) insert->bind(2, row.tempoBpm);
                else insert->bindNull(2);
                if (row.energy >= 0.0) insert->bind(3, row.energy);
                else insert->bindNull(3);
                insert->bind(4, std::string_view(Dsp::kDspVersion));
                if (auto res = insert->exec(); !res) {
                    if (error != nullptr) *error = res.error();
                    ok = false;
                    break;
                }
            }
        }
    }

    if (ok && !neighbors.empty()) {
        auto insert = fixture.prepare(
            "INSERT INTO track_neighbors(content_group_id, neighbor_group_id, rank, cosine) "
            "VALUES(?, ?, ?, ?)");
        if (!insert) {
            if (error != nullptr) *error = insert.error();
            ok = false;
        } else {
            for (const FeatureNeighborRow &neighbor : neighbors) {
                insert->resetAndClear();
                insert->bind(1, neighbor.contentGroupId);
                insert->bind(2, neighbor.neighborGroupId);
                insert->bind(3, neighbor.rank);
                insert->bind(4, neighbor.cosine);
                if (auto res = insert->exec(); !res) {
                    if (error != nullptr) *error = res.error();
                    ok = false;
                    break;
                }
            }
        }
    }

    return ok ? path : std::string();
}

std::unordered_map<std::string, std::string> resolvedSongKeysFromFixture(Database &db, FeatureStore &features)
{
    const auto rows = db.trackMatchRows();
    std::vector<std::string> paths;
    paths.reserve(rows.size());
    for (const auto &[path, artist, title, recordingMbid] : rows) {
        (void)artist;
        (void)title;
        (void)recordingMbid;
        paths.push_back(path);
    }

    const std::unordered_map<std::string, std::int64_t> groups = features.contentGroupsForPaths(paths);
    std::vector<SongIdentity::TrackIdentity> identities;
    identities.reserve(rows.size());
    for (const auto &[path, artist, title, recordingMbid] : rows) {
        identities.push_back({path, artist, title, recordingMbid, mapVal<std::string, std::int64_t>(groups, path, -1)});
    }
    return SongIdentity::resolvedSongKeys(identities);
}

TrackScorer::Candidate candidateFromFixtureRow(const RadioCandidateRow &row,
                                               const std::unordered_map<std::string, std::string> &resolvedSongKeys)
{
    TrackScorer::Candidate candidate;
    candidate.path = row.path;
    candidate.songKey = mapVal(resolvedSongKeys, row.path, FoldKey::songKey(row.mbRecordingId, row.artistName, row.title));
    candidate.artistFolded = FoldKey::fold(row.artistName);
    candidate.albumKey = FoldKey::albumGroupKey(row.releaseGroupId, row.albumArtistName, row.albumTitle);
    candidate.genresFolded = row.genresFolded;
    candidate.year = row.year;
    candidate.effectiveRating0To100 = row.effectiveRating0To100;
    candidate.hasUserRating = row.hasUserRating;
    return candidate;
}

std::vector<TrackScorer::Candidate> fixtureCandidates(Database &db,
                                                  const std::unordered_map<std::string, std::string> &resolvedSongKeys,
                                                  int limit = 500)
{
    std::vector<TrackScorer::Candidate> pool;
    const std::vector<RadioCandidateRow> rows = db.radioFallbackCandidates(limit);
    pool.reserve(rows.size());
    for (const RadioCandidateRow &row : rows) {
        pool.push_back(candidateFromFixtureRow(row, resolvedSongKeys));
    }
    return pool;
}

TrackScorer::Affinity fixtureAffinityFromRow(const ListenHistoryStore::TrackAffinityRow &row)
{
    TrackScorer::Affinity affinity;
    affinity.playEvents = row.playEvents;
    affinity.finished = row.finished;
    affinity.skipped = row.skipped;
    affinity.lastPlayedAtSecs = row.lastPlayedAtSecs;
    affinity.listenCount = row.listenCount;
    affinity.baselineMax = row.baselineMax;
    return affinity;
}

std::vector<std::string> mediaTagsFromFixtureDb(Database &db, const std::string &path)
{
    std::vector<std::string> media;
    const MetadataBlob::FullMetadata metadata = db.fullMetadata(path);
    for (const auto &[key, values] : metadata.tags) {
        if (muzaiten::native::toLowerAscii(key) == "media") {
            for (const auto &v : values) media.push_back(v);
        }
    }
    return media;
}

Track resolveBestFixtureCopy(Database &db, FeatureStore &features, const std::string &path,
                             const std::unordered_set<std::string> &blockedPaths = {})
{
    Track fallback = db.trackForPath(path);
    if (fallback.path.empty()) {
        return {};
    }
    db.enrichTrackForStatus(fallback);

    const std::int64_t groupId = features.contentGroupForPath(path);
    if (groupId < 0) {
        return fallback;
    }
    const std::vector<std::string> groupPaths = features.pathsInGroup(groupId);
    if (groupPaths.size() < 2) {
        return fallback;
    }

    std::vector<QualityRank::Copy> copies;
    std::unordered_map<std::string, Track> tracksByPath;
    copies.reserve(groupPaths.size());
    tracksByPath.reserve(groupPaths.size());
    for (const std::string &groupPath : groupPaths) {
        if (blockedPaths.contains(groupPath)) {
            continue;
        }
        Track copy = db.trackForPath(groupPath);
        if (copy.path.empty()) {
            continue;
        }
        db.enrichTrackForStatus(copy);
        copies.push_back(QualityRank::Copy{
            copy.path,
            copy.codec,
            copy.bitDepth,
            copy.sampleRateHz,
            copy.bitrateKbps,
            mediaTagsFromFixtureDb(db, copy.path),
        });
        tracksByPath.emplace(copy.path, copy);
    }

    const std::string bestPath = QualityRank::bestPath(copies, db.contentGroupPin(groupId));
    return mapVal(tracksByPath, bestPath, fallback);
}

} // namespace

void RadioTest::radioCandidatesJoinsGenresAndFallback()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("radio-cand-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

    const Track rockPop = makeDbTrack(dir, std::string("01.flac"),
                                      {"Rock", "Pop"},
                                      std::string("2004-05-06"), std::string("recording-1"),
                                      std::string("release-group-1"));
    const Track jazz = makeDbTrack(dir, std::string("02.flac"), {std::string("Jazz")},
                                   std::string("1999"));
    const Track noGenre = makeDbTrack(dir, std::string("03.flac"), {}, std::string("2010-01-01"));
    NT_VERIFY2(db.upsertTrack(rockPop), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(jazz), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(noGenre), db.lastError().c_str());
    NT_VERIFY(db.setUserTrackRating(rockPop.path, 80));

    const std::vector<RadioCandidateRow> rockRows =
        db.radioCandidates({GenreTags::folded("Rock")});
    NT_COMPARE(rockRows.size(), std::size_t(1));
    NT_COMPARE(rockRows.front().path, rockPop.path);
    NT_COMPARE(rockRows.front().title, rockPop.title);
    NT_COMPARE(rockRows.front().mbRecordingId, std::string("recording-1"));
    NT_COMPARE(rockRows.front().releaseGroupId, std::string("release-group-1"));
    NT_COMPARE(rockRows.front().year, 2004);
    NT_VERIFY(rockRows.front().hasUserRating);
    NT_COMPARE(rockRows.front().effectiveRating0To100, 80);
    // The row carries the track's FULL folded genre set, not just the match.
    NT_VERIFY(vecContains(rockRows.front().genresFolded, GenreTags::folded("Rock")));
    NT_VERIFY(vecContains(rockRows.front().genresFolded, GenreTags::folded("Pop")));

    // A genre nobody has returns nothing.
    NT_VERIFY(db.radioCandidates({GenreTags::folded("Techno")}).empty());

    // Fallback samples every scanned track regardless of genre.
    const std::vector<RadioCandidateRow> fallback = db.radioFallbackCandidates();
    NT_COMPARE(fallback.size(), 3);
}

void RadioTest::unplayableTracksAreNeverRadioCandidates()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("radio-unplayable-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

    const Track good = makeDbTrack(dir, std::string("01.flac"), {std::string("Rock")},
                                   std::string("2004"));

    // TagLib could not open it: the row exists and is visible, but nothing
    // should offer it up to be played.
    Track broken = makeDbTrack(dir, std::string("02.flac"), {std::string("Rock")},
                               std::string("2004"));
    broken.scanError = "TagLib could not open file";

    // Audio whose length TagLib could not work out, which is what a valid FLAC
    // stream in an Ogg container looks like. It is playable and must be kept:
    // an unknown length is not evidence of anything.
    Track lengthless = makeDbTrack(dir, std::string("03.flac"), {std::string("Rock")},
                                   std::string("2004"));
    lengthless.durationMs = 0;

    NT_VERIFY2(db.upsertTrack(good), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(broken), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(lengthless), db.lastError().c_str());

    const auto paths = [](const std::vector<RadioCandidateRow> &rows) {
        std::vector<std::string> out;
        for (const RadioCandidateRow &row : rows) {
            out.push_back(row.path);
        }
        std::sort(out.begin(), out.end());
        return out;
    };
    std::vector<std::string> kept{good.path, lengthless.path};
    std::sort(kept.begin(), kept.end());

    NT_COMPARE(paths(db.radioCandidates({GenreTags::folded("Rock")})), kept);
    NT_COMPARE(paths(db.radioFallbackCandidates()), kept);

    // Neighbour augmentation resolves specific paths and must apply the same
    // rule, or an unplayable copy re-enters through that door.
    NT_COMPARE(paths(db.radioCandidatesForPaths({good.path, broken.path, lengthless.path})), kept);

    // Library shuffle is automatic selection too: the user did not ask for that
    // particular track, so handing them one that cannot play is the same defect
    // arriving by another door. Playing it deliberately from the library still
    // works; only the automatic pickers refuse it.
    std::vector<std::string> shuffledPaths;
    for (const Track &track : db.randomTracks(10)) {
        shuffledPaths.push_back(track.path);
    }
    std::sort(shuffledPaths.begin(), shuffledPaths.end());
    NT_COMPARE(shuffledPaths, kept);
}

void RadioTest::candidateYearNeedsFourDigits()
{
    const auto yearOf = [](std::string_view date) {
        SelectedRadioLibrary::File file;
        file.track.path = "/song.flac";
        file.track.date = std::string(date);
        return SelectedRadioLibrary::candidateRow(file).year;
    };
    NT_COMPARE(yearOf("1999"), 1999);
    NT_COMPARE(yearOf("1999-05-12"), 1999);
    NT_COMPARE(yearOf("12/05/1999"), 0);
    NT_COMPARE(yearOf("5 May 1999"), 0);
    NT_COMPARE(yearOf("-999"), 0);
}

void RadioTest::neighborCandidateRowsAugmentTagPoorPoolAndRespectFlags()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("radio-neighbor-pool-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

    const Track seed = makeDbTrack(dir, std::string("seed.flac"), {std::string("Rock")},
                                   std::string("2004"));
    const Track sameGenre = makeDbTrack(dir, std::string("same.flac"), {std::string("Rock")},
                                        std::string("2005"));
    const Track tagPoorNeighbor = makeDbTrack(dir, std::string("neighbor.flac"), {},
                                              std::string("2006"));
    NT_VERIFY2(db.upsertTrack(seed), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(sameGenre), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(tagPoorNeighbor), db.lastError().c_str());

    std::string featureError;
    const std::string featuresPath = createRadioFeatureFixture(dir, {
                                                               {seed.path, 100},
                                                               {sameGenre.path, 101},
                                                               {tagPoorNeighbor.path, 200},
                                                           },
                                                           &featureError,
                                                           {{100, 200, 1, 0.95}});
    NT_VERIFY2(!featuresPath.empty(), featureError);
    FeatureStore features(featuresPath);
    NT_VERIFY(features.isOpen());

    const std::unordered_map<std::string, std::string> resolvedSongKeys = resolvedSongKeysFromFixture(db, features);
    std::vector<TrackScorer::Candidate> pool;
    for (const RadioCandidateRow &row : db.radioCandidates({GenreTags::folded("Rock")})) {
        pool.push_back(candidateFromFixtureRow(row, resolvedSongKeys));
    }
    NT_VERIFY(containsCandidatePath(pool, seed.path));
    NT_VERIFY(containsCandidatePath(pool, sameGenre.path));
    NT_VERIFY(!containsCandidatePath(pool, tagPoorNeighbor.path));

    std::vector<std::string> neighborPaths;
    const std::int64_t seedGroup = features.contentGroupForPath(seed.path);
    const std::vector<std::pair<std::int64_t, double>> neighbors = features.neighborsOfGroup(seedGroup, 200);
    NT_COMPARE(neighbors.size(), std::size_t(1));
    const std::vector<std::string> groupPaths = features.pathsInGroup(neighbors.front().first);
    NT_COMPARE(groupPaths.size(), std::size_t(1));
    neighborPaths.push_back(groupPaths.front());

    for (const RadioCandidateRow &row : db.radioCandidatesForPaths(neighborPaths)) {
        pool.push_back(candidateFromFixtureRow(row, resolvedSongKeys));
    }
    NT_VERIFY(containsCandidatePath(pool, tagPoorNeighbor.path));

    NT_VERIFY2(db.setTrackFlag(tagPoorNeighbor.path, Database::TrackFlag::NeverRadio, true),
             db.lastError().c_str());
    const std::vector<TrackScorer::Candidate> filtered = RadioFilters::excludeFlaggedCandidates(
        pool, db.flaggedPaths(Database::TrackFlag::NeverRadio));
    NT_VERIFY(!containsCandidatePath(filtered, tagPoorNeighbor.path));
}

void RadioTest::featureStoreV3ScalarsFeedTempoEnergyScoring()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("radio-v3-scalars-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

    const Track seed = makeDbTrack(dir, std::string("seed.flac"), {std::string("Rock")},
                                   std::string("2004"));
    const Track candidateTrack = makeDbTrack(dir, std::string("candidate.flac"), {std::string("Rock")},
                                             std::string("2004"));
    NT_VERIFY2(db.upsertTrack(seed), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(candidateTrack), db.lastError().c_str());

    std::string featureError;
    const std::string featuresPath = createRadioFeatureFixture(dir, {
                                                               {seed.path, 10},
                                                               {candidateTrack.path, 11},
                                                           },
                                                           &featureError,
                                                           {},
                                                           {
                                                               {10, {120.0, 0.6}},
                                                               {11, {120.0, 0.6}},
                                                           });
    NT_VERIFY2(!featuresPath.empty(), featureError);
    FeatureStore features(featuresPath);
    NT_VERIFY(features.isOpen());
    NT_COMPARE(features.schemaVersion(), 3);

    const std::unordered_map<std::string, std::int64_t> groups = features.contentGroupsForPaths({seed.path, candidateTrack.path});
    const std::unordered_map<std::int64_t, FeatureStore::Scalars> scalars = features.scalarsForGroups({10, 11});

    TrackScorer::Candidate candidate = makeCandidate(candidateTrack.path,
                                                     FoldKey::fold(candidateTrack.artistName),
                                                     {GenreTags::folded("Rock")},
                                                     2004);
    candidate.contentGroupId = mapVal<std::string, std::int64_t>(groups, candidateTrack.path, -1);
    candidate.tempoBpm = mapVal(scalars, candidate.contentGroupId).tempoBpm;
    candidate.energy = mapVal(scalars, candidate.contentGroupId).energy;

    TrackScorer::SeedContext context;
    context.genresFolded = {GenreTags::folded("Rock")};
    context.genreIdf.emplace(GenreTags::folded("Rock"), 1.0);
    context.year = 2004;
    context.contextTempoBpm = mapVal(scalars, mapVal<std::string, std::int64_t>(groups, seed.path, -1)).tempoBpm;
    context.contextEnergy = mapVal(scalars, mapVal<std::string, std::int64_t>(groups, seed.path, -1)).energy;

    const TrackScorer::Scored scored = TrackScorer::score(candidate, {}, context);
    NT_VERIFY(nt::fuzzyCompare(componentValue(scored, std::string("tempo")), 0.4));
    NT_VERIFY(nt::fuzzyCompare(componentValue(scored, std::string("energy")), 0.6));
}

void RadioTest::genreAliasesExpandCandidatesAndMergeCounts()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("genre-alias-radio-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

    const Track canonical = makeDbTrack(dir, std::string("01.flac"), {std::string("Classical")},
                                        std::string("2004-05-06"));
    const Track portuguese = makeDbTrack(dir, std::string("02.flac"), {std::string("Clássica")},
                                         std::string("1999"));
    NT_VERIFY2(db.upsertTrack(canonical), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(portuguese), db.lastError().c_str());

    const std::vector<RadioCandidateRow> rows = db.radioCandidates({"classical"});
    NT_COMPARE(rows.size(), std::size_t(2));
    NT_VERIFY(containsCandidatePath(std::vector<TrackScorer::Candidate>{
                                      makeCandidate(rows.at(0).path, std::string("artist"), {}),
                                      makeCandidate(rows.at(1).path, std::string("artist"), {}),
                                  },
                                  portuguese.path));

    int taggedTrackTotal = 0;
    const std::unordered_map<std::string, int> rawCounts = db.genreTrackCounts(&taggedTrackTotal);
    const std::unordered_map<std::string, std::string> aliases = db.genreAliases();
    std::unordered_map<std::string, int> canonicalCounts;
    for (const auto &[k, v] : rawCounts) {
        canonicalCounts[GenreTags::canonical(k, aliases)] += v;
    }
    NT_COMPARE(mapVal(canonicalCounts, std::string("classical")), 2);
    NT_COMPARE(taggedTrackTotal, 2);
}

void RadioTest::radioWeightProfilesRoundTrip()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("radio-weight-profiles-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

    TrackScorer::Weights weights = TrackScorer::defaultWeights();
    weights.genreWeight = 2.25;
    weights.ratingWeight = 0.75;
    const std::string balanced = TrackScorer::weightsToJson(weights);
    NT_VERIFY2(db.saveRadioWeightProfile("balanced", balanced), db.lastError().c_str());
    NT_COMPARE(db.radioWeightProfile("balanced"), balanced);

    weights.genreWeight = 1.0;
    weights.noveltyWeight = 1.4;
    const std::string exploratory = TrackScorer::weightsToJson(weights);
    NT_VERIFY2(db.saveRadioWeightProfile("explore", exploratory), db.lastError().c_str());

    std::vector<Database::RadioWeightProfile> profiles = db.radioWeightProfiles();
    NT_COMPARE(profiles.size(), std::size_t(2));
    NT_COMPARE(profiles.at(0).name, std::string("balanced"));
    NT_COMPARE(profiles.at(0).weightsJson, balanced);
    NT_VERIFY(!profiles.at(0).updatedAt.empty());
    NT_COMPARE(profiles.at(1).name, std::string("explore"));

    weights.ratingWeight = 1.1;
    const std::string updated = TrackScorer::weightsToJson(weights);
    NT_VERIFY2(db.saveRadioWeightProfile("balanced", updated), db.lastError().c_str());
    NT_COMPARE(db.radioWeightProfile("balanced"), updated);
    NT_COMPARE(db.radioWeightProfiles().size(), std::size_t(2));

    NT_VERIFY2(db.removeRadioWeightProfile("explore"), db.lastError().c_str());
    NT_VERIFY(db.radioWeightProfile("explore").empty());
    profiles = db.radioWeightProfiles();
    NT_COMPARE(profiles.size(), std::size_t(1));
    NT_COMPARE(profiles.front().name, std::string("balanced"));
}

void RadioTest::ignoredRadioGenresRoundTripAndSuppressCandidateJoins()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("radio-ignored-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

    const Track rock = makeDbTrack(dir, std::string("01.flac"), {std::string("Rock")},
                                   std::string("2004-05-06"));
    const Track metal = makeDbTrack(dir, std::string("02.flac"), {std::string("Metal")},
                                    std::string("2005"));
    NT_VERIFY2(db.upsertTrack(rock), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(metal), db.lastError().c_str());

    const std::string rockFolded = GenreTags::folded("Rock");
    NT_COMPARE(db.radioCandidates({rockFolded}).size(), std::size_t(1));

    NT_VERIFY2(db.setRadioGenreIgnored(rockFolded, true), db.lastError().c_str());
    NT_VERIFY(db.ignoredRadioGenres().contains(rockFolded));
    NT_VERIFY(db.radioCandidates({rockFolded}).empty());
    NT_COMPARE(db.radioCandidates({GenreTags::folded("Metal")}).size(), std::size_t(1));

    NT_VERIFY2(db.setRadioGenreIgnored(rockFolded, false), db.lastError().c_str());
    NT_VERIFY(!db.ignoredRadioGenres().contains(rockFolded));
    NT_COMPARE(db.radioCandidates({rockFolded}).size(), std::size_t(1));
}

void RadioTest::ignoredRadioGenresCanonicalizeAliasesAndPreserveVisibility()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("radio-ignored-alias-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

    const Track aliasOnly = makeDbTrack(dir, std::string("01.flac"), {std::string("Alt Rock")},
                                        std::string("2004-05-06"));
    const Track mixed = makeDbTrack(dir, std::string("02.flac"),
                                    {"Alt Rock", "Metal"},
                                    std::string("2005"));
    NT_VERIFY2(db.upsertTrack(aliasOnly), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(mixed), db.lastError().c_str());
    NT_VERIFY2(db.setGenreAlias("Alt Rock", "Rock"), db.lastError().c_str());

    const std::unordered_map<std::string, std::string> aliases = db.genreAliases();
    const std::string canonical = GenreTags::canonical(GenreTags::folded("Alt Rock"), aliases);
    NT_COMPARE(canonical, std::string("rock"));
    NT_VERIFY2(db.setRadioGenreIgnored(canonical, true), db.lastError().c_str());

    NT_VERIFY(db.radioCandidates({GenreTags::folded("Alt Rock")}).empty());
    const std::vector<RadioCandidateRow> metalRows = db.radioCandidates({GenreTags::folded("Metal")});
    NT_COMPARE(metalRows.size(), std::size_t(1));
    NT_COMPARE(metalRows.front().path, mixed.path);
    NT_VERIFY(vecContains(metalRows.front().genresFolded, GenreTags::folded("Alt Rock")));
    NT_VERIFY(vecContains(metalRows.front().genresFolded, GenreTags::folded("Metal")));

    NT_COMPARE(db.genresForTrack(aliasOnly.path), std::vector<std::string>{"Alt Rock"});
}

void RadioTest::genreTrackCountsAggregatesAcrossLibrary()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("genre-counts-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

    // rock+pop, jazz, and a genre-less track: df(rock)=1, df(pop)=1, df(jazz)=1,
    // taggedTrackTotal=2 (the genre-less track does not count).
    const Track rockPop = makeDbTrack(dir, std::string("01.flac"),
                                      {"Rock", "Pop"},
                                      std::string("2004-05-06"));
    const Track jazz = makeDbTrack(dir, std::string("02.flac"), {std::string("Jazz")},
                                   std::string("1999"));
    const Track noGenre = makeDbTrack(dir, std::string("03.flac"), {}, std::string("2010-01-01"));
    NT_VERIFY2(db.upsertTrack(rockPop), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(jazz), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(noGenre), db.lastError().c_str());

    int taggedTrackTotal = 0;
    const std::unordered_map<std::string, int> counts = db.genreTrackCounts(&taggedTrackTotal);
    NT_COMPARE(mapVal(counts, GenreTags::folded("Rock")), 1);
    NT_COMPARE(mapVal(counts, GenreTags::folded("Pop")), 1);
    NT_COMPARE(mapVal(counts, GenreTags::folded("Jazz")), 1);
    NT_COMPARE(taggedTrackTotal, 2);
}

void RadioTest::artistSeedGenresAggregateFrequencyAliasesIgnoresAndCap()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("artist-seed-genres-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

    std::vector<Track> tracks{
        makeDbTrack(dir, std::string("01.flac"), {"Alt Rock", "Metal"},
                    std::string("2000")),
        makeDbTrack(dir, std::string("02.flac"), {"Rock", "Metal"},
                    std::string("2001")),
        makeDbTrack(dir, std::string("03.flac"), {"Alt Rock", "Jazz"},
                    std::string("2002")),
        makeDbTrack(dir, std::string("04.flac"), {std::string("Pop")}, std::string("2003")),
        makeDbTrack(dir, std::string("05.flac"), {std::string("Classical")}, std::string("2004")),
        makeDbTrack(dir, std::string("06.flac"), {std::string("Electronic")}, std::string("2005")),
        makeDbTrack(dir, std::string("07.flac"), {std::string("Other")}, std::string("2006")),
    };
    for (Track &track : tracks) {
        track.albumArtistName = "Artist Radio";
        NT_VERIFY2(db.upsertTrack(track), db.lastError().c_str());
    }
    NT_VERIFY2(db.setGenreAlias("Alt Rock", "Rock"), db.lastError().c_str());
    NT_VERIFY2(db.setRadioGenreIgnored(GenreTags::folded("Pop"), true), db.lastError().c_str());

    const std::vector<std::string> seedGenres = ArtistRadio::aggregateSeedGenres(
        db.genreCountsForArtist("Artist Radio"), db.genreAliases(), db.ignoredRadioGenres());

    NT_COMPARE(seedGenres, std::vector<std::string>({"rock", "metal", "classical", "electronic"}));
}

void RadioTest::artistMedianYearIgnoresUnknowns()
{
    std::vector<Track> odd(4);
    odd[0].originalDate = "2001-01-01";
    odd[1].date = "1999";
    odd[2].originalDate = "2010";
    odd[3].date = "unknown";
    NT_COMPARE(ArtistRadio::medianTrackYear(odd), 2001);

    std::vector<Track> even(3);
    even[0].date = "1990";
    even[1].originalDate = "2000-05-06";
    even[2].date = "not-a-year";
    NT_COMPARE(ArtistRadio::medianTrackYear(even), 1995);

    std::vector<Track> unknownOnly(1);
    unknownOnly[0].date = "xxxx";
    NT_COMPARE(ArtistRadio::medianTrackYear(unknownOnly), 0);

    std::vector<Track> unreadableOriginal(2);
    unreadableOriginal[0].originalDate = "0000";
    unreadableOriginal[0].date = "2004";
    unreadableOriginal[1].originalDate = "ca. 1972";
    unreadableOriginal[1].date = "2004-03-01";
    NT_COMPARE(ArtistRadio::medianTrackYear(unreadableOriginal), 2004);
}

void RadioTest::artistRepresentativeTrackUsesRatingThenAffinity()
{
    Track lowerRated;
    lowerRated.path = "/a";
    lowerRated.effectiveRating0To100 = 80;

    Track higherAffinity;
    higherAffinity.path = "/b";
    higherAffinity.effectiveRating0To100 = 90;

    Track lowerAffinity;
    lowerAffinity.path = "/c";
    lowerAffinity.effectiveRating0To100 = 90;

    std::unordered_map<std::string, TrackScorer::Affinity> affinities;
    affinities.emplace("/b", makeAffinity(3, 2, 0, 0, 3, 0));
    affinities.emplace("/c", makeAffinity(1, 0, 1, 0, 1, 0));

    NT_COMPARE(ArtistRadio::representativeTrack({lowerRated, lowerAffinity, higherAffinity}, affinities).path,
             std::string("/b"));
}

void RadioTest::artistAudioCentroidAveragesUpToEightRatedAndAffinityGroupsDeterministically()
{
    // Ten distinct analyzed tracks by the same artist:
    // - Tracks 1..4 are rated (with a user-rating tiebreak between 2 and 3).
    // - Tracks 5..8 are unrated with positive listening affinity (including baselineMax and skip penalty).
    // - Tracks 9..10 are lower-affinity / unplayed and must be excluded by the 8-group cap.
    std::vector<Track> tracks;
    std::unordered_map<std::string, TrackScorer::Affinity> affinities;
    std::unordered_map<std::string, std::int64_t> groupByPath;
    std::unordered_map<std::int64_t, std::vector<float>> embeddings;

    const auto addTrack = [&](const std::string &path, const std::string &title, int rating, bool userRating,
                              TrackScorer::Affinity affinity, std::int64_t groupId, const std::vector<float> &vec) {
        Track track;
        track.path = path;
        track.title = title;
        track.artistName = track.albumArtistName = "Centroid Artist";
        track.effectiveRating0To100 = rating;
        track.hasUserRating = userRating;
        tracks.push_back(track);
        affinities.emplace(path, affinity);
        groupByPath.emplace(path, groupId);
        embeddings.emplace(groupId, vec);
    };

    // Unnormalized input vectors verify unit normalization happens before averaging.
    addTrack(std::string("/artist/t01.flac"), std::string("T1"), 100, true, {}, 101, {4.0F, 0.0F, 0.0F});
    addTrack(std::string("/artist/t02.flac"), std::string("T2"), 80, true, {}, 102, {3.0F, 0.0F, 0.0F});
    addTrack(std::string("/artist/t03.flac"), std::string("T3"), 80, false, makeAffinity(5, 5, 0, 0, 5, 0), 103,
             {2.0F, 0.0F, 0.0F});
    addTrack(std::string("/artist/t04.flac"), std::string("T4"), 60, false, {}, 104, {1.0F, 0.0F, 0.0F});
    addTrack(std::string("/artist/t05.flac"), std::string("T5"), -1, false, makeAffinity(0, 0, 0, 0, 1, std::numeric_limits<int>::max()), 105,
             {0.0F, 5.0F, 0.0F});
    addTrack(std::string("/artist/t06.flac"), std::string("T6"), -1, false, makeAffinity(4, 4, 0, 0, 4, 0), 106,
             {0.0F, 2.0F, 0.0F});
    addTrack(std::string("/artist/t07.flac"), std::string("T7"), -1, false, makeAffinity(2, 2, 0, 0, 2, 0), 107,
             {0.0F, 1.0F, 0.0F});
    addTrack(std::string("/artist/t08.flac"), std::string("T8"), -1, false, makeAffinity(2, 1, 1, 0, 2, 0), 108,
             {0.0F, 9.0F, 0.0F});
    // Tracks 9..10 point exclusively along axis 2; exclusion by cap leaves component 2 at 0.
    addTrack(std::string("/artist/t09.flac"), std::string("T9"), -1, false, makeAffinity(1, 0, 0, 0, 1, 0), 109,
             {0.0F, 0.0F, 1.0F});
    addTrack(std::string("/artist/t10.flac"), std::string("T10"), -1, false, {}, 110, {0.0F, 0.0F, 1.0F});

    const ArtistRadio::AudioCentroid forward = ArtistRadio::aggregateAudioCentroid(
        tracks, affinities, groupByPath, embeddings);

    std::vector<Track> reversed = tracks;
    std::reverse(reversed.begin(), reversed.end());
    const ArtistRadio::AudioCentroid reverseOrder = ArtistRadio::aggregateAudioCentroid(
        reversed, affinities, groupByPath, embeddings);

    NT_COMPARE(forward.contentGroupIds, std::vector<std::int64_t>({101, 102, 103, 104, 105, 106, 107, 108}));
    NT_COMPARE(forward.primaryPath, std::string("/artist/t01.flac"));
    NT_COMPARE(reverseOrder.contentGroupIds, forward.contentGroupIds);
    NT_COMPARE(reverseOrder.primaryPath, forward.primaryPath);
    NT_COMPARE(forward.vector.size(), 3);
    NT_COMPARE(reverseOrder.vector.size(), 3);

    // 4 unit vectors on +X and 4 unit vectors on +Y -> normalized mean is (1/sqrt(2), 1/sqrt(2), 0).
    const float expectedCoord = static_cast<float>(1.0 / std::sqrt(2.0));
    NT_VERIFY(std::abs(forward.vector.at(0) - expectedCoord) < 1e-5F);
    NT_VERIFY(std::abs(forward.vector.at(1) - expectedCoord) < 1e-5F);
    NT_VERIFY(std::abs(forward.vector.at(2)) < 1e-6F);
    for (int i = 0; i < 3; ++i) {
        NT_VERIFY(std::abs(forward.vector.at(i) - reverseOrder.vector.at(i)) < 1e-6F);
    }
    const double norm = std::sqrt(static_cast<double>(forward.vector.at(0)) * forward.vector.at(0)
                                  + static_cast<double>(forward.vector.at(1)) * forward.vector.at(1)
                                  + static_cast<double>(forward.vector.at(2)) * forward.vector.at(2));
    NT_VERIFY(std::abs(norm - 1.0) < 1e-5);
}

void RadioTest::artistAudioCentroidHandlesSparseInvalidIncompatibleDuplicatesAndFallbacks()
{
    const auto makeTrack = [](const std::string &path, const std::string &title, int rating,
                              const std::string &mbid = {}) {
        Track t;
        t.path = path;
        t.title = title;
        t.artistName = t.albumArtistName = "Edge Artist";
        t.effectiveRating0To100 = rating;
        t.musicBrainz.recordingId = mbid;
        return t;
    };

    // 1. Zero analyzed tracks -> empty fallback.
    const Track unanalyzed = makeTrack(std::string("/edge/u1.flac"), std::string("U1"), 100);
    const ArtistRadio::AudioCentroid none = ArtistRadio::aggregateAudioCentroid({unanalyzed}, {}, {}, {});
    NT_VERIFY(none.vector.empty());
    NT_VERIFY(none.contentGroupIds.empty());
    NT_VERIFY(none.primaryPath.empty());

    // 2. Single analyzed track with non-unit vector -> unit normalized single vector.
    const Track single = makeTrack(std::string("/edge/s1.flac"), std::string("S1"), 90);
    const ArtistRadio::AudioCentroid one = ArtistRadio::aggregateAudioCentroid(
        {single}, {}, {{single.path, 10}}, {{10, {3.0F, 4.0F}}});
    NT_COMPARE(one.contentGroupIds, std::vector<std::int64_t>({10}));
    NT_COMPARE(one.primaryPath, single.path);
    NT_COMPARE(one.vector.size(), 2);
    NT_VERIFY(std::abs(one.vector.at(0) - 0.6F) < 1e-5F);
    NT_VERIFY(std::abs(one.vector.at(1) - 0.8F) < 1e-5F);

    // 3. Sparse, excluded (NeverRadio), invalid (NaN/Inf/zero/empty), incompatible dim,
    //    and duplicate copies (same contentGroupId and same resolvedSongKey across groups).
    const Track neverRadio = makeTrack(std::string("/edge/never.flac"), std::string("Never"), 100);
    const Track sparseTop = makeTrack(std::string("/edge/sparse.flac"), std::string("Sparse"), 99);
    const Track nanTrack = makeTrack(std::string("/edge/nan.flac"), std::string("NaN"), 98);
    const Track infTrack = makeTrack(std::string("/edge/inf.flac"), std::string("Inf"), 97);
    const Track zeroTrack = makeTrack(std::string("/edge/zero.flac"), std::string("Zero"), 96);
    const Track emptyVec = makeTrack(std::string("/edge/empty.flac"), std::string("Empty"), 95);
    const Track dupUnanalyzed = makeTrack(std::string("/edge/song1-mp3.mp3"), std::string("Song 1"), 94,
                                          std::string("mbid-song-1"));
    const Track song1Flac = makeTrack(std::string("/edge/song1-a.flac"), std::string("Song 1"), 90,
                                      std::string("mbid-song-1"));
    const Track song1SameGroup = makeTrack(std::string("/edge/song1-b.flac"), std::string("Song 1"), 89,
                                           std::string("mbid-song-1"));
    const Track song1AltGroup = makeTrack(std::string("/edge/song1-alt.flac"), std::string("Song 1"), 88,
                                          std::string("mbid-song-1"));
    const Track wrongDim = makeTrack(std::string("/edge/wrong-dim.flac"), std::string("WrongDim"), 87);
    const Track song2 = makeTrack(std::string("/edge/song2.flac"), std::string("Song 2"), 80);

    const std::vector<Track> mixedTracks{
        neverRadio, sparseTop, nanTrack, infTrack, zeroTrack, emptyVec,
        dupUnanalyzed, song1Flac, song1SameGroup, song1AltGroup, wrongDim, song2,
    };
    const std::unordered_map<std::string, std::int64_t> groups{
        {neverRadio.path, 1},
        {nanTrack.path, 2},
        {infTrack.path, 3},
        {zeroTrack.path, 4},
        {emptyVec.path, 5},
        {song1Flac.path, 10},
        {song1SameGroup.path, 10},
        {song1AltGroup.path, 11},
        {wrongDim.path, 12},
        {song2.path, 20},
    };
    const std::unordered_map<std::int64_t, std::vector<float>> embs{
        {1, {0.0F, 0.0F, 1.0F}},
        {2, {std::numeric_limits<float>::quiet_NaN(), 1.0F, 0.0F}},
        {3, {std::numeric_limits<float>::infinity(), 0.0F, 0.0F}},
        {4, {0.0F, 0.0F, 0.0F}},
        {5, {}},
        {10, {1.0F, 0.0F, 0.0F}},
        {11, {1.0F, 0.0F, 0.0F}},
        {12, {0.0F, 1.0F}},
        {20, {0.0F, 1.0F, 0.0F}},
    };
    const std::unordered_map<std::string, std::string> songKeys{
        {dupUnanalyzed.path, "mbid:mbid-song-1"},
        {song1Flac.path, "mbid:mbid-song-1"},
        {song1SameGroup.path, "mbid:mbid-song-1"},
        {song1AltGroup.path, "mbid:mbid-song-1"},
        {song2.path, "cg:20"},
    };
    const ArtistRadio::AudioCentroid cleaned = ArtistRadio::aggregateAudioCentroid(
        mixedTracks, {}, groups, embs, {neverRadio.path}, songKeys);
    // Only group 10 (Song 1) and group 20 (Song 2) survive; duplicates do not double-count Song 1.
    NT_COMPARE(cleaned.contentGroupIds, std::vector<std::int64_t>({10, 20}));
    NT_COMPARE(cleaned.primaryPath, song1Flac.path);
    const float halfDiag = static_cast<float>(1.0 / std::sqrt(2.0));
    NT_VERIFY(std::abs(cleaned.vector.at(0) - halfDiag) < 1e-5F);
    NT_VERIFY(std::abs(cleaned.vector.at(1) - halfDiag) < 1e-5F);
    NT_VERIFY(std::abs(cleaned.vector.at(2)) < 1e-6F);

    // 4. Explicit expectedDimension rejects a higher-rated wrong-dimension row and keeps matching rows.
    const ArtistRadio::AudioCentroid dimFiltered = ArtistRadio::aggregateAudioCentroid(
        {wrongDim, song2}, {}, {{wrongDim.path, 12}, {song2.path, 20}}, embs, {}, {}, /*expectedDimension=*/3);
    NT_COMPARE(dimFiltered.contentGroupIds, std::vector<std::int64_t>({20}));
    NT_COMPARE(dimFiltered.vector, std::vector<float>({0.0F, 1.0F, 0.0F}));

    // 5. All incompatible dimensions -> empty fallback.
    const ArtistRadio::AudioCentroid allWrongDim = ArtistRadio::aggregateAudioCentroid(
        {wrongDim}, {}, {{wrongDim.path, 12}}, embs, {}, {}, /*expectedDimension=*/3);
    NT_VERIFY(allWrongDim.vector.empty());
    NT_VERIFY(allWrongDim.contentGroupIds.empty());

    // 6. Exact canceling unit vectors ([1, 0] + [-1, 0] = [0, 0]) -> empty fallback.
    const Track pos = makeTrack(std::string("/edge/pos.flac"), std::string("Pos"), 90);
    const Track neg = makeTrack(std::string("/edge/neg.flac"), std::string("Neg"), 80);
    const ArtistRadio::AudioCentroid canceled = ArtistRadio::aggregateAudioCentroid(
        {pos, neg}, {}, {{pos.path, 30}, {neg.path, 31}}, {{30, {1.0F, 0.0F}}, {31, {-1.0F, 0.0F}}});
    NT_VERIFY(canceled.vector.empty());
    NT_VERIFY(canceled.contentGroupIds.empty());
}

void RadioTest::artistAudioCentroidShiftsRadioScoringContrastingExampleAndKeepsEligibility()
{
    // Contrasting synthetic artist:
    // - Representative track (rating 100) is an acoustic outlier along [1, 0].
    // - Three other top tracks (ratings 95, 90, 85) represent the artist's core sound [0, 1].
    // A single-track anchor scores the outlier match higher; the multi-recording centroid
    // (normalize([1, 3])) decisively favors the core-sound candidate in both pinned and drift modes.
    std::vector<Track> artistTracks;
    std::unordered_map<std::string, std::int64_t> artistGroups;
    std::unordered_map<std::int64_t, std::vector<float>> embeddings{
        {10, {1.0F, 0.0F}},
        {11, {0.0F, 1.0F}},
        {12, {0.0F, 1.0F}},
        {13, {0.0F, 1.0F}},
        {100, {1.0F, 0.0F}},
        {200, {0.0F, 1.0F}},
    };
    for (int i = 0; i < 4; ++i) {
        Track t;
        t.path = std::string("/seed-artist/track-") + std::to_string(i) + ".flac";
        t.title = std::string("Artist Track ") + std::to_string(i) + "";
        t.artistName = t.albumArtistName = "Contrast Artist";
        t.effectiveRating0To100 = 100 - i * 5;
        artistTracks.push_back(t);
        artistGroups.emplace(t.path, 10 + i);
    }

    const ArtistRadio::AudioCentroid centroid = ArtistRadio::aggregateAudioCentroid(
        artistTracks, {}, artistGroups, embeddings);
    NT_COMPARE(centroid.contentGroupIds, std::vector<std::int64_t>({10, 11, 12, 13}));
    NT_COMPARE(centroid.vector.size(), 2);
    NT_VERIFY(centroid.vector.at(1) > centroid.vector.at(0));

    // Pool holds two competing non-artist candidates with identical metadata plus
    // one additional eligible song by Contrast Artist (to verify song eligibility).
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(std::string("/pool/outlier-match.flac"), std::string("other-a"),
                      {std::string("rock")}, 2000, 70, false,
                      std::string("other-a\nalbum"), std::string("song:outlier"), -1.0, -1.0, 100),
        makeCandidate(std::string("/pool/core-match.flac"), std::string("other-b"),
                      {std::string("rock")}, 2000, 70, false,
                      std::string("other-b\nalbum"), std::string("song:core"), -1.0, -1.0, 200),
        makeCandidate(std::string("/pool/filler-c.flac"), std::string("other-c"),
                      {std::string("rock")}, 2000, 50, false,
                      std::string("other-c\nalbum"), std::string("song:filler-c"), -1.0, -1.0, 200),
        makeCandidate(std::string("/pool/filler-d.flac"), std::string("other-d"),
                      {std::string("rock")}, 2000, 50, false,
                      std::string("other-d\nalbum"), std::string("song:filler-d"), -1.0, -1.0, 200),
        makeCandidate(artistTracks.at(1).path, std::string("contrast artist"),
                      {std::string("rock")}, 2000, 95, false,
                      std::string("contrast artist\nalbum"), std::string("song:artist-1"), -1.0, -1.0, 11),
    };
    const std::unordered_map<std::string, double> genreIdf{{"rock", 2.0}};

    // Control: single-representative anchor favors /pool/outlier-match.flac.
    const TrackScorer::Candidate singleRepSeed = ArtistRadio::syntheticSeedCandidate(
        "Contrast Artist", {"rock"}, 2000, 10);
    {
        std::mt19937_64 rng(12345u);
        RadioSession control(pool, {}, genreIdf, singleRepSeed, /*exploration=*/0, 1'700'000'000,
                             &rng, TrackScorer::defaultWeights(), embeddings);
        const std::vector<Track> picks = control.nextTracks(2, {}, resolvePathToTrack);
        NT_COMPARE(picks.size(), 2);
        const double outlierAudio = componentValue(control.reasonComponentsFor("/pool/outlier-match.flac"),
                                                   std::string("audio"));
        const double coreAudio = componentValue(control.reasonComponentsFor("/pool/core-match.flac"),
                                                std::string("audio"));
        NT_VERIFY(outlierAudio > coreAudio);
    }

    // Multi-recording centroid seed keeps synthetic seed identity (empty path/songKey, contentGroupId == -1).
    const TrackScorer::Candidate multiSeed = ArtistRadio::syntheticSeedCandidate(
        "Contrast Artist", {"rock"}, 2000, -1, centroid.vector);
    NT_VERIFY(multiSeed.path.empty());
    NT_VERIFY(multiSeed.songKey.empty());
    NT_COMPARE(multiSeed.contentGroupId, std::int64_t(-1));

    // Pinned mode: core-match scores decisively higher than outlier-match, and
    // Contrast Artist's other track remains eligible once artist throttling clears.
    {
        std::mt19937_64 rng(12345u);
        RadioSession pinned(pool, {}, genreIdf, multiSeed, /*exploration=*/0, 1'700'000'000,
                            &rng, TrackScorer::defaultWeights(), embeddings);
        const std::vector<Track> picks = pinned.nextTracks(5, {}, resolvePathToTrack);
        NT_COMPARE(picks.size(), 5);
        const double coreAudio = componentValue(pinned.reasonComponentsFor("/pool/core-match.flac"),
                                                std::string("audio"));
        const double outlierAudio = componentValue(pinned.reasonComponentsFor("/pool/outlier-match.flac"),
                                                   std::string("audio"));
        NT_VERIFY2(coreAudio > outlierAudio + 0.5,
                 "expected core (" + std::to_string(coreAudio) + ") >> outlier (" + std::to_string(outlierAudio) + ")");
        NT_VERIFY(vecContains(trackPaths(picks), artistTracks.at(1).path));
    }

    // Drift (MovingContext) mode: core-match likewise gets the multi-recording centroid audio score.
    {
        std::mt19937_64 rng(12345u);
        RadioSession drift(pool, {}, genreIdf, std::vector<TrackScorer::Candidate>{multiSeed},
                           RadioSession::ContextMode::MovingContext, /*exploration=*/0, 1'700'000'000,
                           &rng, TrackScorer::defaultWeights(), embeddings);
        const std::vector<Track> picks = drift.nextTracks(2, {}, resolvePathToTrack);
        NT_COMPARE(picks.size(), 2);
        const double coreAudio = componentValue(drift.reasonComponentsFor("/pool/core-match.flac"),
                                                std::string("audio"));
        const double outlierAudio = componentValue(drift.reasonComponentsFor("/pool/outlier-match.flac"),
                                                   std::string("audio"));
        NT_VERIFY2(coreAudio > outlierAudio + 0.5,
                 "expected drift core (" + std::to_string(coreAudio) + ") >> outlier (" + std::to_string(outlierAudio) + ")");
    }
}

void RadioTest::sampleArtistsForGenreReturnsDeterministicNames()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("genre-sample-artists-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

    Track beta = makeDbTrack(dir, std::string("01.flac"), {std::string("Rock")},
                             std::string("2004-05-06"));
    beta.artistName = "Beta Artist";
    Track alpha = makeDbTrack(dir, std::string("02.flac"), {std::string("Rock")},
                              std::string("2004-05-06"));
    alpha.artistName = "Alpha Artist";
    Track jazz = makeDbTrack(dir, std::string("03.flac"), {std::string("Jazz")},
                             std::string("2004-05-06"));
    jazz.artistName = "Jazz Artist";

    NT_VERIFY2(db.upsertTrack(beta), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(alpha), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(jazz), db.lastError().c_str());

    NT_COMPARE(db.sampleArtistsForGenre(GenreTags::folded("Rock"), 3),
             std::vector<std::string>({"Alpha Artist", "Beta Artist"}));
    NT_COMPARE(db.sampleArtistsForGenre(GenreTags::folded("Rock"), 1),
             std::vector<std::string>({"Alpha Artist"}));
}

void RadioTest::genrePipeBackfillResplitsStoredMetadata()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    const std::string dbPath = dir.filePathString("library.sqlite");
    const std::string connectionName = std::string("genre-pipe-backfill-") + nt::randomUuid();

    const Track track = makeDbTrack(dir, std::string("01.flac"),
                                    {std::string("Alternative | Other")},
                                    std::string("2004-05-06"));
    {
        Database db(connectionName);
        NT_VERIFY2(db.open(dbPath), db.lastError().c_str());
        NT_VERIFY2(db.upsertTrack(track), db.lastError().c_str());
        NT_COMPARE(db.genresForTrack(track.path),
                 std::vector<std::string>({"Alternative", "Other"}));
    }

    {
        auto raw = muzaiten::native::SqliteDb::open(dbPath);
        NT_VERIFY(raw.has_value());
        NT_VERIFY(raw->exec("DELETE FROM track_genres").has_value());
        NT_VERIFY(raw->exec(
            "INSERT INTO track_genres(track_id, genre, genre_folded) "
            "SELECT id, 'Alternative | Other', 'alternative | other' FROM tracks WHERE path LIKE '%01.flac'").has_value());
        NT_VERIFY(raw->exec("DELETE FROM schema_migrations WHERE version = 13").has_value());
    }

    {
        Database db(connectionName);
        NT_VERIFY2(db.open(dbPath), db.lastError().c_str());
        NT_COMPARE(db.genresForTrack(track.path),
                 std::vector<std::string>({"Alternative", "Other"}));
    }
}

void RadioTest::trackAffinitiesAggregateAllSources()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    ListenHistoryStore store(dir.filePathString("history.sqlite"));
    NT_VERIFY(store.isOpen());

    const std::string path = "/music/song.flac";

    Track track;
    track.path = path;
    track.title = "Song";
    track.artistName = "Artist";

    // play_events: 3 finished, 1 early skip, 1 late skip. Only the early skip
    // (before the scrobble threshold, min(duration/2, 4 min)) may count as a
    // dislike; the late skip is a listen the user merely moved on from.
    for (int i = 0; i < 5; ++i) {
        ListenHistoryStore::PlayEvent event;
        event.track = track;
        event.startedAtSecs = 1000 + i;
        event.durationMs = 240000;
        if (i == 3) {
            event.outcome = "skipped";
            event.playedMs = 30000;    // early: 30 s of a 4-min track
        } else if (i == 4) {
            event.outcome = "skipped";
            event.playedMs = 200000;   // late: past the 120 s threshold
        } else {
            event.outcome = "finished";
            event.playedMs = 240000;
        }
        event.source = "queue_auto";
        event.sessionId = "s1";
        NT_VERIFY(store.recordPlayEvent(event) > 0);
    }

    // listens: 2 local listens (distinct timestamps).
    NT_VERIFY(store.recordListen(track, 5000, {}) > 0);
    NT_VERIFY(store.recordListen(track, 6000, {}) > 0);

    // imported_listens: 3 matched to the path.
    std::vector<ListenHistoryStore::ImportedListen> imported;
    for (int i = 0; i < 3; ++i) {
        ListenHistoryStore::ImportedListen row;
        row.source = "listenbrainz";
        row.listenedAtSecs = 7000 + i;
        row.title = "Song";
        row.artist = "Artist";
        row.matchedTrackPath = path;
        imported.push_back(row);
    }
    NT_COMPARE(store.recordImportedListens(imported), 3);

    // baselines: max across services (never summed).
    ListenHistoryStore::PlaycountBaseline lastfm;
    lastfm.source = "lastfm";
    lastfm.artist = "Artist";
    lastfm.title = "Song";
    lastfm.matchedTrackPath = path;
    lastfm.count = 42;
    lastfm.syncedAtSecs = 8000;
    NT_VERIFY(store.upsertPlaycountBaseline(lastfm));
    ListenHistoryStore::PlaycountBaseline lb = lastfm;
    lb.source = "listenbrainz";
    lb.count = 30;
    NT_VERIFY(store.upsertPlaycountBaseline(lb));

    const std::unordered_map<std::string, ListenHistoryStore::TrackAffinityRow> affinities = store.trackAffinities();
    NT_VERIFY(affinities.contains(path));
    const ListenHistoryStore::TrackAffinityRow row = affinities.at(path);
    NT_COMPARE(row.playEvents, 5);
    NT_COMPARE(row.finished, 3);
    NT_COMPARE(row.skipped, 1);          // the late skip is not a dislike
    NT_COMPARE(row.lastPlayedAtSecs, std::int64_t(7002)); // latest across play_events, local listens, and imported listens
    NT_COMPARE(row.listenCount, 5);      // 2 local + 3 imported
    NT_COMPARE(row.baselineMax, 42);     // max(42, 30), never 72
}

void RadioTest::contentGroupAffinityPoolsDisagreeingTags()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("content-group-affinity-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

    Track albumCopy = makeDbTrack(dir, std::string("album-copy.flac"), {std::string("Rock")},
                                  std::string("2001"), std::string("mbid-album"));
    Track compilationCopy = makeDbTrack(dir, std::string("compilation-copy.flac"), {std::string("Jazz")},
                                        std::string("2001"), std::string("mbid-compilation"));
    albumCopy.artistName = "Album Artist";
    albumCopy.title = "Album Title";
    compilationCopy.artistName = "Compilation Artist";
    compilationCopy.title = "Compilation Title";
    NT_VERIFY2(db.upsertTrack(albumCopy), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(compilationCopy), db.lastError().c_str());

    std::string featureError;
    const std::string featuresPath = createRadioFeatureFixture(dir, {
                                                               {albumCopy.path, 77},
                                                               {compilationCopy.path, 77},
                                                           },
                                                           &featureError);
    NT_VERIFY2(!featuresPath.empty(), featureError);
    FeatureStore features(featuresPath);
    NT_VERIFY(features.isOpen());

    ListenHistoryStore history(dir.filePathString("history.sqlite"));
    NT_VERIFY(history.isOpen());
    NT_VERIFY(history.recordListen(albumCopy, 1000, {}) > 0);
    NT_VERIFY(history.recordListen(compilationCopy, 2000, {}) > 0);

    std::unordered_map<std::string, TrackScorer::Affinity> affinities;
    const std::unordered_map<std::string, ListenHistoryStore::TrackAffinityRow> rows = history.trackAffinities();
    for (const auto &[k, v] : rows) {
        affinities.emplace(k, fixtureAffinityFromRow(v));
    }

    const std::unordered_map<std::string, std::string> resolvedSongKeys = resolvedSongKeysFromFixture(db, features);
    NT_COMPARE(mapVal(resolvedSongKeys, albumCopy.path), mapVal(resolvedSongKeys, compilationCopy.path));

    const std::unordered_map<std::string, TrackScorer::Affinity> pooled =
        AffinityPool::poolBySongKey(affinities, resolvedSongKeys);
    NT_COMPARE(mapVal(pooled, albumCopy.path).listenCount, 2);
    NT_COMPARE(mapVal(pooled, compilationCopy.path).listenCount, 2);
}

void RadioTest::contentGroupSongKeyDedupsRadioSession()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("content-group-radio-dedup-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

    Track first = makeDbTrack(dir, std::string("copy-a.flac"), {std::string("Rock")},
                              std::string("2001"), std::string("mbid-a"));
    Track second = makeDbTrack(dir, std::string("copy-b.flac"), {std::string("Jazz")},
                               std::string("2001"), std::string("mbid-b"));
    first.artistName = "Artist A";
    first.title = "Title A";
    second.artistName = "Artist B";
    second.title = "Title B";
    NT_VERIFY2(db.upsertTrack(first), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(second), db.lastError().c_str());

    std::string featureError;
    const std::string featuresPath = createRadioFeatureFixture(dir, {
                                                               {first.path, 78},
                                                               {second.path, 78},
                                                           },
                                                           &featureError);
    NT_VERIFY2(!featuresPath.empty(), featureError);
    FeatureStore features(featuresPath);
    NT_VERIFY(features.isOpen());

    const std::unordered_map<std::string, std::string> resolvedSongKeys = resolvedSongKeysFromFixture(db, features);
    NT_COMPARE(mapVal(resolvedSongKeys, first.path), mapVal(resolvedSongKeys, second.path));

    const std::vector<TrackScorer::Candidate> pool = fixtureCandidates(db, resolvedSongKeys);
    NT_COMPARE(pool.size(), 2);
    RadioSession session(pool, {}, {}, 30, 1'000'000'000);

    const std::vector<Track> picks = session.nextTracks(10, {}, [&db](const std::string &path) {
        return db.trackForPath(path);
    });
    NT_COMPARE(picks.size(), 1);
}

void RadioTest::contentGroupResolverQueuesBestOrPinnedCopy()
{
    nt::TempDir dir;
    NT_VERIFY(dir.isValid());
    Database db("content-group-best-copy-" + nt::randomUuid());
    NT_VERIFY2(db.open(dir.filePathString("library.sqlite")), db.lastError().c_str());

    Track low = makeDbTrack(dir, std::string("portable.mp3"), {std::string("Rock")},
                            std::string("2001"), std::string("mbid-low"));
    low.codec = "mp3";
    low.bitrateKbps = 320;
    low.sampleRateHz = 44100;
    Track high = makeDbTrack(dir, std::string("archive.flac"), {std::string("Rock")},
                             std::string("2001"), std::string("mbid-high"));
    high.codec = "flac";
    high.bitDepth = 24;
    high.sampleRateHz = 96000;
    high.bitrateKbps = 3000;
    NT_VERIFY2(db.upsertTrack(low), db.lastError().c_str());
    NT_VERIFY2(db.upsertTrack(high), db.lastError().c_str());

    std::string featureError;
    const std::string featuresPath = createRadioFeatureFixture(dir, {
                                                               {low.path, 79},
                                                               {high.path, 79},
                                                           },
                                                           &featureError);
    NT_VERIFY2(!featuresPath.empty(), featureError);
    FeatureStore features(featuresPath);
    NT_VERIFY(features.isOpen());

    const std::unordered_map<std::string, std::string> resolvedSongKeys = resolvedSongKeysFromFixture(db, features);
    TrackScorer::Candidate lowCandidate;
    for (const RadioCandidateRow &row : db.radioFallbackCandidates(10)) {
        if (row.path == low.path) {
            lowCandidate = candidateFromFixtureRow(row, resolvedSongKeys);
            break;
        }
    }
    NT_VERIFY(!lowCandidate.path.empty());
    const std::vector<TrackScorer::Candidate> pool{lowCandidate};

    RadioSession qualitySession(pool, {}, {}, 30, 1'000'000'000);
    const std::vector<Track> qualityPicks = qualitySession.nextTracks(1, {}, [&db, &features](const std::string &path) {
        return resolveBestFixtureCopy(db, features, path);
    });
    NT_COMPARE(qualityPicks.size(), 1);
    NT_COMPARE(qualityPicks.front().path, high.path);

    RadioSession blockedSession(pool, {}, {}, 30, 1'000'000'000);
    const std::unordered_set<std::string> blockedBest{high.path};
    const std::vector<Track> blockedPicks = blockedSession.nextTracks(1, {}, [&db, &features, blockedBest](const std::string &path) {
        return resolveBestFixtureCopy(db, features, path, blockedBest);
    });
    NT_COMPARE(blockedPicks.size(), 1);
    NT_COMPARE(blockedPicks.front().path, low.path);

    NT_VERIFY2(db.setContentGroupPin(79, low.path), db.lastError().c_str());
    RadioSession pinnedSession(pool, {}, {}, 30, 1'000'000'000);
    const std::vector<Track> pinnedPicks = pinnedSession.nextTracks(1, {}, [&db, &features](const std::string &path) {
        return resolveBestFixtureCopy(db, features, path);
    });
    NT_COMPARE(pinnedPicks.size(), 1);
    NT_COMPARE(pinnedPicks.front().path, low.path);
}

// ---- GenreTags --------------------------------------------------------------

void RadioTest::genreTagsSplitPipeSeparators()
{
    MetadataBlob::FullMetadata metadata;
    metadata.tags.emplace("GENRE", std::vector<std::string>{
        "Alternative|Other",
        "Dream Pop | Shoegaze",
        "Jazz/Fusion;Soul,Neo Soul",
    });

    NT_COMPARE(GenreTags::fromMetadata(metadata),
             (std::vector<std::string>{"Alternative", "Other",
                                       "Dream Pop", "Shoegaze",
                                       "Jazz", "Fusion",
                                       "Soul", "Neo Soul"}));
}

void RadioTest::genreCanonicalIdentityAndMapping()
{
    const std::unordered_map<std::string, std::string> aliases{
        {"clássica", "classical"},
    };

    NT_COMPARE(GenreTags::canonical("rock", aliases), std::string("rock"));
    NT_COMPARE(GenreTags::canonical("clássica", aliases), std::string("classical"));
}

void RadioTest::genreCanonicalStoplistAfterMapping()
{
    const std::unordered_map<std::string, std::string> aliases{
        {"miscellaneous", "misc"},
    };

    const std::string canonical = GenreTags::canonical("miscellaneous", aliases);
    NT_COMPARE(canonical, std::string("misc"));
    NT_VERIFY(GenreTags::isNonGenre(canonical));
}

void RadioTest::nonGenrePlaceholdersAreStoplisted()
{
    const std::vector<std::string> placeholders = {
        "other",      "unknown", "misc",
        "none",       "undefined", "no genre",
        "unclassifiable", "various", "genre",
    };
    for (const std::string &placeholder : placeholders) {
        NT_VERIFY2(GenreTags::isNonGenre(placeholder), placeholder.c_str());
    }
    // Case/whitespace variation is handled by folding upstream (see folded());
    // isNonGenre itself compares already-folded input.
    NT_VERIFY(GenreTags::isNonGenre(GenreTags::folded("  Other  ")));

    NT_VERIFY(!GenreTags::isNonGenre("rock"));
    NT_VERIFY(!GenreTags::isNonGenre("dream pop"));
    NT_VERIFY(!GenreTags::isNonGenre(""));
}

void RadioTest::informativeFiltersStoplistedGenres()
{
    const std::vector<std::string> mixed = {"rock", "other", "shoegaze", "unknown"};
    NT_COMPARE(GenreTags::informative(mixed), (std::vector<std::string>{"rock", "shoegaze"}));

    // Junk-only input filters down to nothing (the seed's whole genre list, in
    // the bug this fix addresses).
    NT_VERIFY(GenreTags::informative({"other"}).empty());

    NT_VERIFY(GenreTags::informative({}).empty());
}

void RadioTest::foldKeyArtistTokensHandlesMultiArtistFeaturedAndBands()
{
    NT_COMPARE(FoldKey::artistTokens("Daft Punk; Pharrell Williams"),
             std::vector<std::string>({"daft punk", "pharrell williams"}));
    NT_COMPARE(FoldKey::artistTokens("The Weeknd feat. Daft Punk"),
             std::vector<std::string>({"the weeknd", "daft punk"}));
    NT_COMPARE(FoldKey::artistTokens("Miles Davis (ft. John Coltrane)"),
             std::vector<std::string>({"miles davis", "john coltrane"}));
    NT_COMPARE(FoldKey::artistTokens("Simon & Garfunkel"),
             std::vector<std::string>({"simon & garfunkel"}));
    NT_COMPARE(FoldKey::artistTokens("Crosby, Stills & Nash"),
             std::vector<std::string>({"crosby, stills & nash"}));

    const std::unordered_set<std::string> recent{"daft punk"};
    NT_VERIFY(FoldKey::artistsOverlap("Daft Punk; Pharrell Williams", recent));
    NT_VERIFY(FoldKey::artistsOverlap("The Weeknd feat. Daft Punk", recent));
    NT_VERIFY(!FoldKey::artistsOverlap("Pharrell Williams", recent));
}

void RadioTest::radioSessionThrottlesMultiArtistTokens()
{
    const auto makeCand = [](const std::string &path, const std::string &artist, const std::string &album) {
        TrackScorer::Candidate c;
        c.path = path;
        c.songKey = "song:" + path;
        c.artistFolded = FoldKey::fold(artist);
        c.albumKey = FoldKey::albumKey(artist, album);
        c.genresFolded = {"electronic"};
        c.effectiveRating0To100 = 80;
        return c;
    };

    const TrackScorer::Candidate seed = makeCand(
        std::string("/seed.flac"), std::string("Artist A; Artist B"), std::string("Collab"));
    const std::vector<TrackScorer::Candidate> pool{
        makeCand(std::string("/solo-a.flac"), std::string("Artist A"), std::string("A1")),
        makeCand(std::string("/solo-b.flac"), std::string("Artist B"), std::string("B1")),
        makeCand(std::string("/feat-b.flac"), std::string("Artist C feat. Artist B"), std::string("C1")),
        makeCand(std::string("/other.flac"), std::string("Artist D"), std::string("D1")),
    };
    const std::unordered_map<std::string, double> idf{{"electronic", 2.0}};
    std::mt19937_64 rng(77);
    RadioSession session(pool, {}, idf, seed, /*exploration=*/0, 1'700'000'000, &rng);
    const std::vector<Track> picks = session.nextTracks(1, {}, [](const std::string &path) {
        Track t;
        t.path = path;
        return t;
    });
    NT_COMPARE(picks.size(), 1);
    NT_COMPARE(picks.front().path, std::string("/other.flac"));
}

void RadioTest::radioSessionUnifiesAlbumGroupCapWithReleaseGroupMbid()
{
    const std::string rg = std::string("rg-shared-001");
    const auto makeCand = [&](const std::string &path, const std::string &artist, const std::string &album) {
        TrackScorer::Candidate c;
        c.path = path;
        c.songKey = "song:" + path;
        c.artistFolded = FoldKey::fold(artist);
        c.albumKey = FoldKey::albumGroupKey(rg, artist, album);
        c.genresFolded = {"jazz"};
        c.effectiveRating0To100 = 90;
        return c;
    };

    const std::vector<TrackScorer::Candidate> pool{
        makeCand(std::string("/t1.flac"), std::string("Artist 1"), std::string("Album")),
        makeCand(std::string("/t2.flac"), std::string("Artist 2"), std::string("Album (Deluxe)")),
        makeCand(std::string("/t3.flac"), std::string("Artist 3"), std::string("Album (Remaster)")),
    };
    const std::unordered_map<std::string, double> idf{{"jazz", 2.0}};
    std::mt19937_64 rng(99);
    RadioSession session(pool, {}, idf, /*exploration=*/0, 1'700'000'000, &rng);

    // Note the seed track with the same releaseGroupId (different album title);
    // it must share the rg: bucket so only 1 additional pool track is allowed before kAlbumCap=2.
    Track seedTrack;
    seedTrack.path = "/seed-rg.flac";
    seedTrack.artistName = "Artist 0";
    seedTrack.albumArtistName = "Artist 0";
    seedTrack.albumTitle = "Original Pressing";
    seedTrack.musicBrainz.releaseGroupId = rg;
    session.notePlayed(seedTrack);

    const std::vector<Track> picks = session.nextTracks(3, {}, [](const std::string &path) {
        Track t;
        t.path = path;
        return t;
    });
    NT_COMPARE(picks.size(), 1);
}

void RadioTest::radioSessionBoltzmannExplorationScalesWindowAndSpread()
{
    std::vector<TrackScorer::Candidate> pool;
    pool.reserve(30);
    for (int i = 0; i < 30; ++i) {
        TrackScorer::Candidate c;
        c.path = "/cand-" + padInt(i, 2) + ".flac";
        c.songKey = std::string("song-") + std::to_string(i) + "";
        c.artistFolded = std::string("artist-") + std::to_string(i) + "";
        c.albumKey = std::string("album-") + std::to_string(i) + "";
        c.genresFolded = {"ambient"};
        // Descending ratings so index 0..2 are top-ranked and 15..24 are lower-ranked.
        c.effectiveRating0To100 = 100 - i * 3;
        pool.push_back(c);
    }
    const std::unordered_map<std::string, double> idf{{"ambient", 2.0}};

    std::unordered_set<std::string> lowExpPicks;
    std::unordered_set<std::string> highExpPicks;
    for (std::uint32_t seed = 1; seed <= 80; ++seed) {
        std::mt19937_64 rngLow(seed);
        RadioSession lowSession(pool, {}, idf, /*exploration=*/0, 1'700'000'000, &rngLow);
        const auto lowPick = lowSession.nextTracks(1, {}, [](const std::string &p) {
            Track t; t.path = p; return t;
        });
        NT_COMPARE(lowPick.size(), 1);
        lowExpPicks.insert(lowPick.front().path);

        std::mt19937_64 rngHigh(seed);
        RadioSession highSession(pool, {}, idf, /*exploration=*/100, 1'700'000'000, &rngHigh);
        const auto highPick = highSession.nextTracks(1, {}, [](const std::string &p) {
            Track t; t.path = p; return t;
        });
        NT_COMPARE(highPick.size(), 1);
        highExpPicks.insert(highPick.front().path);
    }
    // At exploration=0 (effectiveTopK=3, T=0.15), picks stay strictly within top 3.
    NT_VERIFY(lowExpPicks.size() <= 3);
    for (const std::string &p : lowExpPicks) {
        NT_VERIFY2(p == "/cand-00.flac" || p == "/cand-01.flac" || p == "/cand-02.flac", p.c_str());
    }
    // At exploration=100 (effectiveTopK=25, T=2.0), picks explore well beyond top 5.
    NT_VERIFY2(highExpPicks.size() >= 10, std::to_string(highExpPicks.size()));
}

void RadioTest::radioSessionPermanentAnchorBatchScoringMatchesSinglePicksAcrossDecay()
{
    std::vector<TrackScorer::Candidate> pool;
    std::unordered_map<std::string, TrackScorer::Affinity> affinities;
    for (int i = 0; i < 20; ++i) {
        TrackScorer::Candidate c;
        c.path = "/decay-" + padInt(i, 2) + ".flac";
        c.songKey = std::string("song-") + std::to_string(i) + "";
        c.artistFolded = std::string("artist-") + std::to_string(i % 7) + "";
        c.albumKey = std::string("album-") + std::to_string(i) + "";
        c.genresFolded = {"shoegaze"};
        c.year = 1990 + (i % 10);
        c.effectiveRating0To100 = 40 + (i * 3) % 61;
        c.hasUserRating = (i % 2 == 0);
        pool.push_back(c);

        TrackScorer::Affinity a;
        a.playEvents = i % 4;
        a.listenCount = i % 3;
        affinities.emplace(c.path, a);
    }

    TrackScorer::Candidate seed;
    seed.path = "/seed.flac";
    seed.songKey = "song-seed";
    seed.artistFolded = "artist-0";
    seed.albumKey = "album-seed";
    seed.genresFolded = {"shoegaze"};
    seed.year = 1995;

    TrackScorer::RadioSessionDecay decay;
    decay.decayStartTrack = 3;
    decay.decayCurve = 0.0; // linear drop reaching 0 to test component erasure & floor behavior
    decay.noveltyDecayFloor = 0.0;
    decay.ratingDecayFloor = 0.0;

    const std::unordered_map<std::string, double> idf{{"shoegaze", 2.5}};
    const auto resolve = [](const std::string &path) {
        Track t;
        t.path = path;
        return t;
    };

    std::mt19937_64 batchRng(20261128);
    RadioSession batchSession(pool, affinities, idf, seed, /*exploration=*/30, 1'700'000'000,
                              &batchRng, TrackScorer::defaultWeights(), {}, decay);
    const std::vector<Track> batchPicks = batchSession.nextTracks(8, {}, resolve);
    NT_COMPARE(batchPicks.size(), 8);

    // Reference: step one pick at a time while syncing only the batch-local artist window,
    // verifying every pick's exact score components match fresh TrackScorer::score().
    std::vector<std::string> recentArtists{seed.artistFolded};
    for (std::size_t step = 0; step < batchPicks.size(); ++step) {
        const std::string &pickedPath = batchPicks.at(step).path;
        const auto candIt = std::find_if(pool.cbegin(), pool.cend(), [&](const auto &c) {
            return c.path == pickedPath;
        });
        NT_VERIFY(candIt != pool.cend());
        TrackScorer::SeedContext ctx;
        ctx.genresFolded = seed.genresFolded;
        ctx.genreIdf = idf;
        ctx.year = seed.year;
        ctx.nowSecs = 1'700'000'000;
        ctx.exploration0To100 = 30;
        ctx.sessionTrackNumber = static_cast<int>(step) + 1;
        ctx.sessionDecay = decay;
        const TrackScorer::Scored fresh = TrackScorer::score(*candIt, mapVal(affinities, pickedPath), ctx);
        const auto recorded = batchSession.reasonComponentsFor(pickedPath);
        NT_COMPARE(recorded.size(), fresh.components.size());
        for (std::size_t ci = 0; ci < recorded.size(); ++ci) {
            NT_COMPARE(recorded.at(ci).name, fresh.components.at(ci).name);
            NT_VERIFY(nt::fuzzyCompare(recorded.at(ci).value + 1.0, fresh.components.at(ci).value + 1.0));
        }
        recentArtists.push_back(candIt->artistFolded);
        while (recentArtists.size() > 3) recentArtists.erase(recentArtists.begin());
    }
}

NT_MAIN(RadioTest)
