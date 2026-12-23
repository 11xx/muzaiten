#include "core/FoldKey.h"
#include "core/GenreTags.h"
#include "runtime/JsonQt.h"
#include "core/MetadataBlob.h"
#include "db/Database.h"
#include "TestSqlUtilQt.h"
#include "features/FeatureStore.h"
#include "features/QualityRank.h"
#include "features/SongIdentity.h"
#include "indexer/DspVersion.h"
#include "reco/AffinityPool.h"
#include "reco/ArtistRadio.h"
#include "reco/RadioFilters.h"
#include "reco/RadioMix.h"
#include "reco/RadioSession.h"
#include "reco/ReasonText.h"
#include "reco/TrackScorer.h"
#include "reco/WeightLearner.h"
#include "reco/WeightLearnerData.h"
#include "scrobble/ListenHistoryStore.h"

#include <random>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QTemporaryDir>
#include <QUuid>
#include <QtTest>
#include <QVariant>

#include <algorithm>
#include <cmath>
#include <limits>

namespace {

QJsonObject toQObj(const muzaiten::native::Json &j)
{
    return QJsonDocument::fromJson(muzaiten::jsonqt::toJsonBytes(j)).object();
}

muzaiten::native::Json fromQObj(const QJsonObject &o)
{
    return muzaiten::jsonqt::parseJsonObject(QJsonDocument(o).toJson(QJsonDocument::Compact))
        .value_or(muzaiten::native::Json::object());
}

TrackScorer::Candidate makeCandidate(const QString &path, const QString &artistFolded,
                                     const QStringList &genresFolded, int year = 0,
                                     int rating = -1, bool hasUserRating = false,
                                     const QString &albumKey = {}, const QString &songKey = {},
                                     double tempoBpm = -1.0, double energy = -1.0,
                                     std::int64_t contentGroupId = -1)
{
    TrackScorer::Candidate candidate;
    candidate.path = path.toStdString();
    candidate.contentGroupId = contentGroupId;
    candidate.songKey = songKey.isEmpty() ? ("path:" + candidate.path) : songKey.toStdString();
    candidate.artistFolded = artistFolded.toStdString();
    candidate.albumKey = albumKey.isEmpty() ? (candidate.artistFolded + "\nalbum") : albumKey.toStdString();
    for (const QString &g : genresFolded) candidate.genresFolded.push_back(g.toStdString());
    candidate.year = year;
    candidate.tempoBpm = tempoBpm;
    candidate.energy = energy;
    candidate.effectiveRating0To100 = rating;
    candidate.hasUserRating = hasUserRating;
    return candidate;
}

double componentValue(const TrackScorer::Scored &scored, const QString &name)
{
    const std::string target = name.toStdString();
    for (const TrackScorer::Component &component : scored.components) {
        if (component.name == target) {
            return component.value;
        }
    }
    return 0.0;
}

bool hasComponent(const TrackScorer::Scored &scored, const QString &name)
{
    const std::string target = name.toStdString();
    for (const TrackScorer::Component &component : scored.components) {
        if (component.name == target) {
            return true;
        }
    }
    return false;
}

double componentValue(const std::vector<TrackScorer::Component> &components, const QString &name)
{
    const std::string target = name.toStdString();
    for (const TrackScorer::Component &component : components) {
        if (component.name == target) {
            return component.value;
        }
    }
    return 0.0;
}

bool hasComponent(const std::vector<TrackScorer::Component> &components, const QString &name)
{
    const std::string target = name.toStdString();
    for (const TrackScorer::Component &component : components) {
        if (component.name == target) {
            return true;
        }
    }
    return false;
}

WeightLearner::Sample learnerSample(bool earlySkip,
                                    std::initializer_list<QPair<QString, double>> features,
                                    double weight = 1.0)
{
    WeightLearner::Sample sample;
    sample.earlySkip = earlySkip;
    sample.weight = weight;
    for (const QPair<QString, double> &feature : features) {
        sample.features.emplace(feature.first.toStdString(), feature.second);
    }
    return sample;
}

double learnedMultiplier(const WeightLearner::Result &result, const QString &componentName)
{
    const std::string target = componentName.toStdString();
    for (const WeightLearner::ComponentResult &row : result.components) {
        if (row.componentName == target) {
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

TrackScorer::Candidate makeCandidate(const std::string &path, const QString &artistFolded,
                                     const QStringList &genresFolded, int year = 0,
                                     int rating = -1, bool hasUserRating = false,
                                     const QString &albumKey = {}, const QString &songKey = {},
                                     double tempoBpm = -1.0, double energy = -1.0,
                                     std::int64_t contentGroupId = -1)
{
    return makeCandidate(QString::fromStdString(path), artistFolded, genresFolded, year, rating,
                         hasUserRating, albumKey, songKey, tempoBpm, energy, contentGroupId);
}

Track playedTrack(const std::string &path, const std::string &artistName)
{
    Track track = resolvePathToTrack(path);
    track.artistName = artistName;
    return track;
}

Track playedTrack(const std::string &path, const QString &artistName)
{
    return playedTrack(path, artistName.toStdString());
}

Track playedTrack(const QString &path, const QString &artistName)
{
    return playedTrack(path.toStdString(), artistName.toStdString());
}

QStringList trackPaths(const std::vector<Track> &tracks)
{
    QStringList paths;
    paths.reserve(static_cast<qsizetype>(tracks.size()));
    for (const Track &track : tracks) {
        paths.push_back(QString::fromStdString(track.path));
    }
    return paths;
}

TrackScorer::Affinity makeAffinity(int playEvents, int finished, int skipped,
                                   qint64 lastPlayedAtSecs, int listenCount, int baselineMax)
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

void QCOMPARE_AFFINITY(const TrackScorer::Affinity &actual, const TrackScorer::Affinity &expected)
{
    QCOMPARE(actual.playEvents, expected.playEvents);
    QCOMPARE(actual.finished, expected.finished);
    QCOMPARE(actual.skipped, expected.skipped);
    QCOMPARE(actual.lastPlayedAtSecs, expected.lastPlayedAtSecs);
    QCOMPARE(actual.listenCount, expected.listenCount);
    QCOMPARE(actual.baselineMax, expected.baselineMax);
}

bool containsCandidatePath(const std::vector<TrackScorer::Candidate> &candidates, const QString &path)
{
    const std::string target = path.toStdString();
    for (const TrackScorer::Candidate &candidate : candidates) {
        if (candidate.path == target) {
            return true;
        }
    }
    return false;
}

bool containsCandidatePath(const std::vector<TrackScorer::Candidate> &candidates, const std::string &path)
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

class RadioTest final : public QObject {
    Q_OBJECT

private slots:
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
    void weightLearnerClampsExtremeSuggestions();
    void weightLearnerRefusesSparseData();
    void weightLearnerScalesSamplesByWeight();
    void eraDecaysWithYearGap();
    void tempoAndEnergyUseSonicProximity();
    void unknownTempoOrEnergyYieldsNoComponent();
    void audioComponentUsesEmbeddingCosine();
    void unknownAudioEmbeddingYieldsNoComponent();
    void skipPenaltyScalesWithSkipRate();
    void recencyPenaltyDecaysWithTime();
    void noveltyAtZeroHistoryScalesWithExploration();
    void decayInactiveBeforeThreshold();
    void linearDecayProgression();
    void exponentialDecayProgression();
    void decayFloorsAreEnforced();
    void sessionDepthDecaysBehavioralWeights();
    void sessionDecayPreservesSonicHierarchy();
    void componentsSumAndSignsMatchScore();
    void unratedAndUnknownYearYieldNoComponent();

    // RadioSession
    void mutationGenerationMovesEvenWhenNoPickResolves();
    void unresolvedPinnedCandidateLeavesConstraintsUntouched();
    void artistThrottleNeverPicksSameArtistConsecutively();
    void albumCapLimitsTracksPerAlbum();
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
    void artistConstraintStateMetadataRoundTrips();

    // Database + ListenHistoryStore round-trips
    void radioCandidatesJoinsGenresAndFallback();
    void unplayableTracksAreNeverRadioCandidates();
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
    QCOMPARE(FoldKey::songKey("recording-1", "Artist", "Title"),
             "mbid:recording-1");
}

void RadioTest::songKeyFallsBackToFoldedArtistTitle()
{
    QCOMPARE(FoldKey::songKey({}, "  The  Artist  ", "  The  Title  "),
             "at:the artist\nthe title");
}

void RadioTest::albumGroupKeyPrefersReleaseGroupMbid()
{
    QCOMPARE(FoldKey::albumGroupKey("release-group-1", "Artist",
                                    "Album"),
             "rg:release-group-1");
    QCOMPARE(FoldKey::albumGroupKey({}, "  Album  Artist  ", "  Album  "),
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

    QCOMPARE_AFFINITY(pooled.at("/album.flac"), expected);
    QCOMPARE_AFFINITY(pooled.at("/compilation.opus"), expected);
    QCOMPARE_AFFINITY(pooled.at("/portable.mp3"), expected);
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

    QCOMPARE(pooled.size(), 1);
    QCOMPARE_AFFINITY(pooled.at("/unmapped.flac"), original);
}

void RadioTest::affinityPoolEmptyMapIsNoOp()
{
    const TrackScorer::Affinity original = makeAffinity(3, 2, 1, 123, 5, 11);
    const std::unordered_map<std::string, TrackScorer::Affinity> byPath{
        {"/song.flac", original},
    };

    const std::unordered_map<std::string, TrackScorer::Affinity> pooled =
        AffinityPool::poolBySongKey(byPath, {});

    QCOMPARE(pooled.size(), 1);
    QCOMPARE_AFFINITY(pooled.at("/song.flac"), original);
}

// ---- RadioMix --------------------------------------------------------------

void RadioTest::rediscoveryLovedOldPasses()
{
    constexpr qint64 now = 1'000'000'000;
    const std::vector<TrackScorer::Candidate> filtered = RadioMix::filterCandidates(
        RadioMix::Mode::Rediscovery,
        {makeCandidate(QStringLiteral("/old-loved"), QStringLiteral("artist"), {}, 0, 80, true)},
        {{"/old-loved", makeAffinity(0, 0, 0, now - 181 * 86400, 0, 0)}},
        now);

    QCOMPARE(filtered.size(), 1);
    QCOMPARE(filtered.front().path, std::string("/old-loved"));
}

void RadioTest::rediscoveryRecentFails()
{
    constexpr qint64 now = 1'000'000'000;
    const std::vector<TrackScorer::Candidate> filtered = RadioMix::filterCandidates(
        RadioMix::Mode::Rediscovery,
        {makeCandidate(QStringLiteral("/recent-loved"), QStringLiteral("artist"), {}, 0, 90, true)},
        {{"/recent-loved", makeAffinity(0, 0, 0, now - 30 * 86400, 0, 0)}},
        now);

    QVERIFY(filtered.empty());
}

void RadioTest::rediscoveryUnlovedFails()
{
    constexpr qint64 now = 1'000'000'000;
    const std::vector<TrackScorer::Candidate> filtered = RadioMix::filterCandidates(
        RadioMix::Mode::Rediscovery,
        {makeCandidate(QStringLiteral("/old-unloved"), QStringLiteral("artist"), {}, 0, 40, true)},
        {{"/old-unloved", makeAffinity(0, 4, 0, now - 220 * 86400, 0, 0)}},
        now);

    QVERIFY(filtered.empty());
}

void RadioTest::rediscoveryRelaxationKicksIn()
{
    constexpr qint64 now = 1'000'000'000;
    std::vector<TrackScorer::Candidate> candidates;
    std::unordered_map<std::string, TrackScorer::Affinity> affinities;
    for (int i = 0; i < 49; ++i) {
        const QString path = QStringLiteral("/strict%1").arg(i);
        candidates.push_back(makeCandidate(path, QStringLiteral("artist%1").arg(i), {}, 0, 75, true));
        affinities.emplace(path.toStdString(), makeAffinity(0, 0, 0, now - 220 * 86400, 0, 0));
    }
    candidates.push_back(makeCandidate(QStringLiteral("/relaxed"), QStringLiteral("artist-relaxed"),
                                       {}, 0, 80, true));
    affinities.emplace("/relaxed", makeAffinity(0, 0, 0, now - 120 * 86400, 0, 0));

    const std::vector<TrackScorer::Candidate> filtered =
        RadioMix::filterCandidates(RadioMix::Mode::Rediscovery, candidates, affinities, now);

    QCOMPARE(filtered.size(), 50);
    QVERIFY(containsCandidatePath(filtered, QStringLiteral("/relaxed")));
}

void RadioTest::deepCutsLikedArtistRarePasses()
{
    const std::vector<TrackScorer::Candidate> candidates{
        makeCandidate(QStringLiteral("/hit"), QStringLiteral("liked-artist"), {}),
        makeCandidate(QStringLiteral("/rare"), QStringLiteral("liked-artist"), {}),
    };
    const std::unordered_map<std::string, TrackScorer::Affinity> affinities{
        {"/hit", makeAffinity(0, 0, 0, 100, 20, 0)},
        {"/rare", makeAffinity(0, 0, 0, 100, 1, 0)},
    };

    const std::vector<TrackScorer::Candidate> filtered =
        RadioMix::filterCandidates(RadioMix::Mode::DeepCuts, candidates, affinities, 1000);

    QVERIFY(containsCandidatePath(filtered, QStringLiteral("/rare")));
    QVERIFY(!containsCandidatePath(filtered, QStringLiteral("/hit")));
}

void RadioTest::deepCutsOverplayedFails()
{
    const std::vector<TrackScorer::Candidate> candidates{
        makeCandidate(QStringLiteral("/hit"), QStringLiteral("liked-artist"), {}),
        makeCandidate(QStringLiteral("/overplayed"), QStringLiteral("liked-artist"), {}),
    };
    const std::unordered_map<std::string, TrackScorer::Affinity> affinities{
        {"/hit", makeAffinity(0, 0, 0, 100, 20, 0)},
        {"/overplayed", makeAffinity(0, 0, 0, 100, 3, 0)},
    };

    const std::vector<TrackScorer::Candidate> filtered =
        RadioMix::filterCandidates(RadioMix::Mode::DeepCuts, candidates, affinities, 1000);

    QVERIFY(!containsCandidatePath(filtered, QStringLiteral("/overplayed")));
}

void RadioTest::deepCutsSkipStainedFails()
{
    const std::vector<TrackScorer::Candidate> candidates{
        makeCandidate(QStringLiteral("/hit"), QStringLiteral("liked-artist"), {}),
        makeCandidate(QStringLiteral("/skipped"), QStringLiteral("liked-artist"), {}),
    };
    const std::unordered_map<std::string, TrackScorer::Affinity> affinities{
        {"/hit", makeAffinity(0, 0, 0, 100, 20, 0)},
        {"/skipped", makeAffinity(0, 0, 1, 100, 1, 0)},
    };

    const std::vector<TrackScorer::Candidate> filtered =
        RadioMix::filterCandidates(RadioMix::Mode::DeepCuts, candidates, affinities, 1000);

    QVERIFY(!containsCandidatePath(filtered, QStringLiteral("/skipped")));
}

// ---- RadioFilters ----------------------------------------------------------

void RadioTest::radioFiltersExcludeFlaggedCandidates()
{
    const std::vector<TrackScorer::Candidate> candidates = {
        makeCandidate(QStringLiteral("/music/a.flac"), QStringLiteral("artist"), {QStringLiteral("rock")}),
        makeCandidate(QStringLiteral("/music/b.flac"), QStringLiteral("artist"), {QStringLiteral("rock")}),
        makeCandidate(QStringLiteral("/music/c.flac"), QStringLiteral("artist"), {QStringLiteral("rock")}),
    };

    const std::vector<TrackScorer::Candidate> filtered = RadioFilters::excludeFlaggedCandidates(
        candidates, std::unordered_set<std::string>({"/music/b.flac"}));

    QCOMPARE(filtered.size(), 2);
    QVERIFY(containsCandidatePath(filtered, QStringLiteral("/music/a.flac")));
    QVERIFY(!containsCandidatePath(filtered, QStringLiteral("/music/b.flac")));
    QVERIFY(containsCandidatePath(filtered, QStringLiteral("/music/c.flac")));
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

    QVERIFY(!pooled.contains("/music/compilation.flac"));
    QCOMPARE_AFFINITY(pooled.at("/music/album.flac"),
                      makeAffinity(2, 1, 0, 100, 3, 10));
    QCOMPARE_AFFINITY(pooled.at("/music/other.flac"),
                      makeAffinity(1, 1, 0, 50, 1, 0));
}

// ---- TrackScorer -----------------------------------------------------------

void RadioTest::genreOverlapDominates()
{
    TrackScorer::SeedContext seed;
    seed.genresFolded = {"dream pop", "shoegaze"};
    seed.genreIdf = {{"dream pop", 2.0}, {"shoegaze", 2.5}};

    const TrackScorer::Scored match = TrackScorer::score(
        makeCandidate(QStringLiteral("/m"), QStringLiteral("a"),
                      {"dream pop", "shoegaze"}),
        {}, seed);
    const TrackScorer::Scored miss = TrackScorer::score(
        makeCandidate(QStringLiteral("/x"), QStringLiteral("b"), {QStringLiteral("techno")}),
        {}, seed);

    QVERIFY(hasComponent(match, QStringLiteral("genre")));
    QVERIFY(!hasComponent(miss, QStringLiteral("genre")));  // no overlap, no floor
    QVERIFY(componentValue(match, QStringLiteral("genre")) > 0.0);
    QVERIFY(match.score > miss.score);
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
        makeCandidate(QStringLiteral("/m"), QStringLiteral("a"), {QStringLiteral("noise")}), {}, seed);

    QVERIFY(qFuzzyCompare(componentValue(scored, QStringLiteral("genre")), 3.0 * 1.0 * 1.10));
}

void RadioTest::genreIdfPartialOnBroadSharedGenre()
{
    // A single broad shared genre (idf ~= 1.8, e.g. "rock") should land well
    // short of saturation: genreScore = 1.8 / 4.0 = 0.45, real but weak.
    TrackScorer::SeedContext seed;
    seed.genresFolded = {"rock"};
    seed.genreIdf = {{"rock", 1.8}};

    const TrackScorer::Scored scored = TrackScorer::score(
        makeCandidate(QStringLiteral("/m"), QStringLiteral("a"), {QStringLiteral("rock")}), {}, seed);

    QVERIFY(qFuzzyCompare(componentValue(scored, QStringLiteral("genre")), 3.0 * 0.45 * 1.10));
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
        makeCandidate(QStringLiteral("/soup"), QStringLiteral("a"),
                      {QStringLiteral("electronic"), QStringLiteral("trance"), QStringLiteral("pop"),
                       QStringLiteral("jazz"), QStringLiteral("alternative")});
    const double damped = componentValue(TrackScorer::score(soup, {}, seed), QStringLiteral("genre"));

    TrackScorer::Weights noCrowding = TrackScorer::defaultWeights();
    noCrowding.genreCrowdingSoftLimit = 99.0;
    const double undamped = componentValue(TrackScorer::score(soup, {}, seed, noCrowding), QStringLiteral("genre"));

    QVERIFY(damped > 0.0);
    QVERIFY(damped < undamped);
    QVERIFY(qFuzzyCompare(undamped, 3.0 * 1.0 * 1.10));
}

void RadioTest::genreAbsentWithNoSharedGenres()
{
    TrackScorer::SeedContext seed;
    seed.genresFolded = {"rock"};
    seed.genreIdf = {{"rock", 2.0}};

    const TrackScorer::Scored scored = TrackScorer::score(
        makeCandidate(QStringLiteral("/m"), QStringLiteral("a"), {QStringLiteral("jazz")}), {}, seed);

    QVERIFY(!hasComponent(scored, QStringLiteral("genre")));
}

void RadioTest::genreAbsentWithEmptyIdfMap()
{
    // Full genre overlap, but an empty idf map (the SeedContext default) means
    // every genre resolves to IDF 0 — the component must not appear.
    TrackScorer::SeedContext seed;
    seed.genresFolded = {"rock"};
    QVERIFY(seed.genreIdf.empty());

    const TrackScorer::Scored scored = TrackScorer::score(
        makeCandidate(QStringLiteral("/m"), QStringLiteral("a"), {QStringLiteral("rock")}), {}, seed);

    QVERIFY(!hasComponent(scored, QStringLiteral("genre")));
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
        QStringLiteral("/complete"), QStringLiteral("a"), {QStringLiteral("rock")}, 0, -1, false,
        {}, {}, 120.0, 0.5, 10);
    QVERIFY(candidate.hasValidDspClap());
    QVERIFY(seed.hasValidDspClap());
    QVERIFY(candidate.hasValidGenre());
    QVERIFY(seed.hasValidGenre());

    const TrackScorer::Weights effective = TrackScorer::getWeights(true);
    QCOMPARE(effective.genreWeight, 0.0);
    QVERIFY(effective.tempoWeight > 0.0);
    QVERIFY(effective.energyWeight > 0.0);
    QVERIFY(effective.audioWeight > 0.0);

    const TrackScorer::Scored scored = TrackScorer::score(candidate, {}, seed);
    QVERIFY(!hasComponent(scored, QStringLiteral("genre")));
    QVERIFY(hasComponent(scored, QStringLiteral("tempo")));
    QVERIFY(hasComponent(scored, QStringLiteral("energy")));
    QVERIFY(hasComponent(scored, QStringLiteral("audio")));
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
        QStringLiteral("/missing-vector"), QStringLiteral("a"), {QStringLiteral("rock")}, 0, -1, false,
        {}, {}, 120.0, -1.0, 11);
    QVERIFY(candidate.hasValidDspClap());
    QVERIFY(seed.hasValidDspClap());

    const TrackScorer::Weights effective = TrackScorer::getWeights(false);
    QVERIFY(effective.genreWeight > 0.0);
    QCOMPARE(effective.tempoWeight, 0.0);
    QCOMPARE(effective.energyWeight, 0.0);
    QCOMPARE(effective.audioWeight, 0.0);

    const TrackScorer::Scored scored = TrackScorer::score(candidate, {}, seed);
    QVERIFY(hasComponent(scored, QStringLiteral("genre")));
    QVERIFY(!hasComponent(scored, QStringLiteral("tempo")));
    QVERIFY(!hasComponent(scored, QStringLiteral("energy")));
    QVERIFY(!hasComponent(scored, QStringLiteral("audio")));
}

void RadioTest::mixedDspClapAvailabilityFallsBackToGenre()
{
    TrackScorer::SeedContext seed;
    seed.genresFolded = {"rock"};
    seed.genreIdf = {{"rock", 6.0}};

    const TrackScorer::Candidate incomplete = makeCandidate(
        QStringLiteral("/missing-context"), QStringLiteral("a"), {QStringLiteral("rock")}, 0, -1, false,
        {}, {}, 120.0, 0.5, 10);
    QVERIFY(incomplete.hasValidDspClap());
    QVERIFY(!seed.hasValidDspClap());
    QVERIFY(incomplete.hasValidGenre());

    const TrackScorer::Scored scored = TrackScorer::score(incomplete, {}, seed);
    QVERIFY(hasComponent(scored, QStringLiteral("genre")));
    QVERIFY(!hasComponent(scored, QStringLiteral("tempo")));
    QVERIFY(!hasComponent(scored, QStringLiteral("audio")));

    TrackScorer::Candidate placeholders = incomplete;
    placeholders.genresFolded = {"Unknown", "untagged"};
    QVERIFY(!placeholders.hasValidGenre());
}

void RadioTest::scoringWeightsJsonOverridesDefaults()
{
    std::string error;
    const TrackScorer::Weights weights = TrackScorer::weightsFromJson(
        R"({"ratingWeight":0.75,"genreWeight":2.0,"tempoWeight":0.9,"energyWeight":1.1,"audioWeight":1.3,"skipPenalty":-3.5,"genreCrowdingSoftLimit":2})",
        &error);
    QVERIFY(error.empty());
    QVERIFY(qFuzzyCompare(weights.ratingWeight, 0.75));
    QVERIFY(qFuzzyCompare(weights.genreWeight, 2.0));
    QVERIFY(qFuzzyCompare(weights.tempoWeight, 0.9));
    QVERIFY(qFuzzyCompare(weights.energyWeight, 1.1));
    QVERIFY(qFuzzyCompare(weights.audioWeight, 1.3));
    QVERIFY(qFuzzyCompare(weights.skipPenalty, -3.5));
    QVERIFY(qFuzzyCompare(weights.genreCrowdingSoftLimit, 2.0));

    TrackScorer::SeedContext seed;
    const TrackScorer::Scored scored = TrackScorer::score(
        makeCandidate(QStringLiteral("/rated"), QStringLiteral("a"), {}, 0, 100), {}, seed, weights);
    QVERIFY(qFuzzyCompare(componentValue(scored, QStringLiteral("rating")), 0.75));

    const TrackScorer::Weights fallback = TrackScorer::weightsFromJson("{", &error);
    QVERIFY(!error.empty());
    QVERIFY(qFuzzyCompare(fallback.ratingWeight, TrackScorer::defaultWeights().ratingWeight));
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
    QVERIFY(error.empty());
    QVERIFY(qFuzzyCompare(roundTrip.genreWeight, weights.genreWeight));
    QVERIFY(qFuzzyCompare(roundTrip.genreIdfSaturation, weights.genreIdfSaturation));
    QVERIFY(qFuzzyCompare(roundTrip.genreCrowdingSoftLimit, weights.genreCrowdingSoftLimit));
    QVERIFY(qFuzzyCompare(roundTrip.eraWeight, weights.eraWeight));
    QVERIFY(qFuzzyCompare(roundTrip.eraSpanYears, weights.eraSpanYears));
    QVERIFY(qFuzzyCompare(roundTrip.tempoWeight, weights.tempoWeight));
    QVERIFY(qFuzzyCompare(roundTrip.energyWeight, weights.energyWeight));
    QVERIFY(qFuzzyCompare(roundTrip.audioWeight, weights.audioWeight));
    QVERIFY(qFuzzyCompare(roundTrip.ratingWeight, weights.ratingWeight));
    QVERIFY(qFuzzyCompare(roundTrip.userRatingBoost, weights.userRatingBoost));
    QVERIFY(qFuzzyCompare(roundTrip.historyWeight, weights.historyWeight));
    QVERIFY(qFuzzyCompare(roundTrip.historySaturation, weights.historySaturation));
    QVERIFY(qFuzzyCompare(roundTrip.noveltyWeight, weights.noveltyWeight));
    QVERIFY(qFuzzyCompare(roundTrip.noveltyZeroAt, weights.noveltyZeroAt));
    QVERIFY(qFuzzyCompare(roundTrip.recencyPenalty, weights.recencyPenalty));
    QVERIFY(qFuzzyCompare(roundTrip.recencyHalfLifeDays, weights.recencyHalfLifeDays));
    QVERIFY(qFuzzyCompare(roundTrip.skipPenalty, weights.skipPenalty));
    QVERIFY(qFuzzyCompare(roundTrip.sameArtistPenalty, weights.sameArtistPenalty));
}

void RadioTest::scoringWeightSpecsRoundTripThroughJson()
{
    const std::vector<TrackScorer::WeightSpec> specs = TrackScorer::weightSpecs();
    TrackScorer::Weights weights = TrackScorer::defaultWeights();
    for (const TrackScorer::WeightSpec &spec : specs) {
        QVERIFY(!spec.key.empty());
        QVERIFY(!spec.label.empty());
        QVERIFY(!spec.tooltip.empty());
        QVERIFY(spec.minimum <= spec.defaultValue);
        QVERIFY(spec.defaultValue <= spec.maximum);
        double current = 0.0;
        QVERIFY(TrackScorer::weightValue(weights, spec.key, &current));
        QVERIFY(qFuzzyCompare(current, spec.defaultValue));
        const double adjusted = spec.maximum <= 0.0 ? spec.maximum : spec.minimum;
        QVERIFY(TrackScorer::setWeightValue(weights, spec.key, adjusted));
    }

    const QJsonObject json = QJsonDocument::fromJson(QByteArray::fromStdString(TrackScorer::weightsToJson(weights))).object();
    QCOMPARE(json.size(), specs.size());
    std::string error;
    const TrackScorer::Weights roundTrip = TrackScorer::weightsFromJson(TrackScorer::weightsToJson(weights), &error);
    QVERIFY(error.empty());
    for (const TrackScorer::WeightSpec &spec : specs) {
        double expected = 0.0;
        double actual = 0.0;
        QVERIFY(TrackScorer::weightValue(weights, spec.key, &expected));
        QVERIFY(TrackScorer::weightValue(roundTrip, spec.key, &actual));
        QVERIFY(json.contains(QString::fromStdString(spec.key)));
        QVERIFY(qFuzzyCompare(json.value(QString::fromStdString(spec.key)).toDouble(), expected));
        QVERIFY(qFuzzyCompare(expected, actual));
    }
}

void RadioTest::genreWeightSpecsAreMarkedFallbackOnly()
{
    const std::vector<TrackScorer::WeightSpec> specs = TrackScorer::weightSpecs();
    QCOMPARE(specs.size(), 18);

    const std::unordered_set<std::string> fallbackKeys{
        "genreWeight",
        "genreIdfSaturation",
        "genreCrowdingSoftLimit",
    };
    std::unordered_set<std::string> markedFallbackKeys;
    for (const TrackScorer::WeightSpec &spec : specs) {
        QCOMPARE(spec.fallbackOnly, fallbackKeys.contains(spec.key));
        if (spec.fallbackOnly) {
            markedFallbackKeys.insert(spec.key);
        }
    }
    QCOMPARE(markedFallbackKeys, fallbackKeys);
}

void RadioTest::scoringWeightsJsonRejectsUnknownAndInvalidFields()
{
    std::string error;
    TrackScorer::weightsFromJson(R"({"unknownWeight":1.0})", &error);
    QVERIFY((error.find("unknownWeight") != std::string::npos));

    TrackScorer::weightsFromJson(R"({"genreWeight":"loud"})", &error);
    QVERIFY((error.find("genreWeight") != std::string::npos));

    TrackScorer::weightsFromJson(R"({"recencyPenalty":1.0})", &error);
    QVERIFY((error.find("recencyPenalty") != std::string::npos));

    TrackScorer::weightsFromJson(R"({"energyWeight":-0.1})", &error);
    QVERIFY((error.find("energyWeight") != std::string::npos));

    TrackScorer::weightsFromJson(R"({"audioWeight":-0.1})", &error);
    QVERIFY((error.find("audioWeight") != std::string::npos));

    // Rejection is all-or-nothing: a valid key before the failing one must not
    // survive into the returned weights.
    const TrackScorer::Weights partial =
        TrackScorer::weightsFromJson(R"({"genreWeight":9.0,"skipPenalty":1.0})", &error);
    QVERIFY((error.find("skipPenalty") != std::string::npos));
    QVERIFY(qFuzzyCompare(partial.genreWeight, TrackScorer::defaultWeights().genreWeight));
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
    QVERIFY2(result.ok, result.error.c_str());
    QCOMPARE(result.sampleCount, 240);
    QCOMPARE(result.positiveLabels, 40);
    QVERIFY(learnedMultiplier(result, QStringLiteral("genre")) < 1.0);
    QVERIFY(learnedMultiplier(result, QStringLiteral("rating")) > 1.0);
    QVERIFY(std::abs(learnedMultiplier(result, QStringLiteral("tempo")) - 1.0) < 0.10);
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
    QVERIFY2(result.ok, result.error.c_str());
    QVERIFY(learnedMultiplier(result, QStringLiteral("recency")) > 1.0);
    QVERIFY(result.suggestedWeights.recencyPenalty
            < TrackScorer::defaultWeights().recencyPenalty);
    QVERIFY(result.suggestedWeights.recencyPenalty <= 0.0);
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
    QVERIFY2(result.ok, result.error.c_str());
    QVERIFY(learnedMultiplier(result, QStringLiteral("skips")) < 1.0);
    QVERIFY(result.suggestedWeights.skipPenalty
            > TrackScorer::defaultWeights().skipPenalty);
    QVERIFY(result.suggestedWeights.skipPenalty <= 0.0);
}

void RadioTest::weightLearnerDataPreservesPenaltyGradientSign()
{
    const TrackScorer::Weights defaults = TrackScorer::defaultWeights();
    const std::string weightsJson = TrackScorer::weightsToJson(defaults);

    const auto runScenario = [&](bool penalizedSkipped) {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString historyPath = dir.filePath(QStringLiteral("history.sqlite"));
        {
            ListenHistoryStore store(historyPath.toStdString());
            QVERIFY(store.isOpen());
            QVERIFY(store.beginBatch());
            for (int i = 0; i < 60; ++i) {
                Track track;
                track.path = (QStringLiteral("/music/penalized-%1.flac").arg(i)).toStdString();
                track.title = (QStringLiteral("Penalized %1").arg(i)).toStdString();
                track.artistName = "Artist";
                track.durationMs = 240000;
                const qint64 pickAt = 10000 + i * 100;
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
                QVERIFY(store.recordRadioPick(pick) > 0);

                ListenHistoryStore::PlayEvent play;
                play.startedAtSecs = pickAt + 10;
                play.endedAtSecs = pickAt + (penalizedSkipped ? 20 : 250);
                play.playedMs = penalizedSkipped ? 10000 : 240000;
                play.durationMs = 240000;
                play.outcome = penalizedSkipped ? "skipped" : "finished";
                play.source = "radio";
                play.sessionId = "sess-1";
                play.track = track;
                QVERIFY(store.recordPlayEvent(play) > 0);
            }
            for (int i = 0; i < 180; ++i) {
                Track track;
                track.path = (QStringLiteral("/music/clean-%1.flac").arg(i)).toStdString();
                track.title = (QStringLiteral("Clean %1").arg(i)).toStdString();
                track.artistName = "Other";
                track.durationMs = 240000;
                const qint64 pickAt = 50000 + i * 100;
                ListenHistoryStore::RadioPickEvent pick;
                pick.occurredAtSecs = pickAt;
                pick.sessionKind = "track";
                pick.track = track;
                pick.score = 1.0;
                pick.weightsJson = weightsJson;
                pick.components = {
                    {"genre", defaults.genreWeight * 0.5},
                };
                QVERIFY(store.recordRadioPick(pick) > 0);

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
                QVERIFY(store.recordPlayEvent(play) > 0);
            }
            QVERIFY(store.commitBatch());
        }

        WeightLearnerData::LoadResult loaded;
        {
            auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(historyPath));
            QVERIFY(db.has_value());
            loaded = WeightLearnerData::loadSamples(*db);
        }
        QVERIFY2(loaded.error.empty(), loaded.error.c_str());
        QCOMPARE(loaded.samples.size(), qsizetype(240));

        // Penalty features extracted from negative TrackScorer contributions
        // must remain negative so logistic regression updates penalties in the
        // mathematically correct direction.
        QVERIFY(mapVal(loaded.samples.front().features, std::string("recency")) < 0.0);
        QVERIFY(mapVal(loaded.samples.front().features, std::string("skips")) < 0.0);
        QVERIFY(mapVal(loaded.samples.front().features, std::string("same-artist")) < 0.0);

        const WeightLearner::Result learned = WeightLearner::learn(loaded.samples);
        QVERIFY2(learned.ok, learned.error.c_str());
        if (penalizedSkipped) {
            QVERIFY(learnedMultiplier(learned, QStringLiteral("recency")) > 1.0);
            QVERIFY(learnedMultiplier(learned, QStringLiteral("skips")) > 1.0);
            QVERIFY(learnedMultiplier(learned, QStringLiteral("same-artist")) > 1.0);
            QVERIFY(learned.suggestedWeights.recencyPenalty < defaults.recencyPenalty);
            QVERIFY(learned.suggestedWeights.skipPenalty < defaults.skipPenalty);
            QVERIFY(learned.suggestedWeights.sameArtistPenalty < defaults.sameArtistPenalty);
        } else {
            QVERIFY(learnedMultiplier(learned, QStringLiteral("recency")) < 1.0);
            QVERIFY(learnedMultiplier(learned, QStringLiteral("skips")) < 1.0);
            QVERIFY(learnedMultiplier(learned, QStringLiteral("same-artist")) < 1.0);
            QVERIFY(learned.suggestedWeights.recencyPenalty > defaults.recencyPenalty);
            QVERIFY(learned.suggestedWeights.skipPenalty > defaults.skipPenalty);
            QVERIFY(learned.suggestedWeights.sameArtistPenalty > defaults.sameArtistPenalty);
            QVERIFY(learned.suggestedWeights.recencyPenalty <= 0.0);
            QVERIFY(learned.suggestedWeights.skipPenalty <= 0.0);
            QVERIFY(learned.suggestedWeights.sameArtistPenalty <= 0.0);
        }
    };

    runScenario(/*penalizedSkipped=*/true);
    runScenario(/*penalizedSkipped=*/false);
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
    QVERIFY(first.ok);
    QVERIFY(second.ok);
    QCOMPARE(first.suggestedWeightsJson, second.suggestedWeightsJson);
    QCOMPARE(first.components.size(), second.components.size());
    for (qsizetype i = 0; i < first.components.size(); ++i) {
        QCOMPARE(first.components.at(i).componentName, second.components.at(i).componentName);
        QVERIFY(qFuzzyCompare(first.components.at(i).multiplier, second.components.at(i).multiplier));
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
    QVERIFY2(result.ok, result.error.c_str());
    QVERIFY(qFuzzyCompare(learnedMultiplier(result, QStringLiteral("genre")), 0.25));
    QVERIFY(qFuzzyCompare(learnedMultiplier(result, QStringLiteral("rating")), 4.0));
    QVERIFY(qFuzzyCompare(result.suggestedWeights.genreWeight,
                          TrackScorer::defaultWeights().genreWeight * 0.25));
    QVERIFY(qFuzzyCompare(result.suggestedWeights.ratingWeight,
                          TrackScorer::defaultWeights().ratingWeight * 4.0));
}

void RadioTest::weightLearnerRefusesSparseData()
{
    std::vector<WeightLearner::Sample> samples;
    samples.push_back(learnerSample(true, {{"genre", 1.0}}));
    const WeightLearner::Result tooFew = WeightLearner::learn(samples);
    QVERIFY(!tooFew.ok);
    QVERIFY((tooFew.error.find("have 1, need 200") != std::string::npos));

    samples.clear();
    for (int i = 0; i < 200; ++i) {
        samples.push_back(learnerSample(false, {{"genre", 0.5}}));
    }
    const WeightLearner::Result noSkips = WeightLearner::learn(samples);
    QVERIFY(!noSkips.ok);
    QVERIFY(noSkips.error.find("have 0, need 20") != std::string::npos);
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
    QVERIFY2(alone.ok, alone.error.c_str());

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
    QVERIFY2(ignored.ok, ignored.error.c_str());
    QCOMPARE(ignored.sampleCount, 480);
    QCOMPARE(ignored.positiveLabels, 240);
    QCOMPARE(ignored.suggestedWeightsJson, alone.suggestedWeightsJson);

    // Full-weight mirrors cancel the signal; half-weight mirrors only dilute it.
    const WeightLearner::Result cancelled = WeightLearner::learn(mirrored(1.0));
    const WeightLearner::Result diluted = WeightLearner::learn(mirrored(0.5));
    QVERIFY2(cancelled.ok, cancelled.error.c_str());
    QVERIFY2(diluted.ok, diluted.error.c_str());
    const double aloneGenre = learnedMultiplier(alone, QStringLiteral("genre"));
    const double dilutedGenre = learnedMultiplier(diluted, QStringLiteral("genre"));
    const double cancelledGenre = learnedMultiplier(cancelled, QStringLiteral("genre"));
    QVERIFY(aloneGenre < 1.0);
    QVERIFY(std::abs(cancelledGenre - 1.0) < 0.01);
    QVERIFY(aloneGenre < dilutedGenre);
    QVERIFY(dilutedGenre < cancelledGenre);
}

void RadioTest::eraDecaysWithYearGap()
{
    TrackScorer::SeedContext seed;
    seed.year = 2000;

    const double same = componentValue(
        TrackScorer::score(makeCandidate(QStringLiteral("/a"), QStringLiteral("a"), {}, 2000), {}, seed),
        QStringLiteral("era"));
    const double near = componentValue(
        TrackScorer::score(makeCandidate(QStringLiteral("/b"), QStringLiteral("b"), {}, 2015), {}, seed),
        QStringLiteral("era"));
    const TrackScorer::Scored farScored =
        TrackScorer::score(makeCandidate(QStringLiteral("/c"), QStringLiteral("c"), {}, 2031), {}, seed);

    QVERIFY(qFuzzyCompare(same, 1.0));
    QVERIFY(qFuzzyCompare(near, 0.5));
    QVERIFY(!hasComponent(farScored, QStringLiteral("era")));  // capped at 30 years → 0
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
        makeCandidate(QStringLiteral("/near"), QStringLiteral("a"), {}, 0, -1, false,
                      QStringLiteral("album"), QStringLiteral("song"), 150.0, 0.25, 1),
        {}, seed, weights);
    QVERIFY(qFuzzyCompare(componentValue(adjacent, QStringLiteral("tempo")),
                           0.4 * (1.0 - std::log2(1.25))));
    QVERIFY(qFuzzyCompare(componentValue(adjacent, QStringLiteral("energy")), 0.6 * 0.5));

    const TrackScorer::Scored exact = TrackScorer::score(
        makeCandidate(QStringLiteral("/exact"), QStringLiteral("a"), {}, 0, -1, false,
                      QStringLiteral("album"), QStringLiteral("song"), 120.0, 0.75, 1),
        {}, seed, weights);
    QVERIFY(qFuzzyCompare(componentValue(exact, QStringLiteral("tempo")), 0.4));
    QVERIFY(qFuzzyCompare(componentValue(exact, QStringLiteral("energy")), 0.6));

    const TrackScorer::Scored distant = TrackScorer::score(
        makeCandidate(QStringLiteral("/far"), QStringLiteral("a"), {}, 0, -1, false,
                      QStringLiteral("album"), QStringLiteral("song"), 480.0, 1.9, 1),
        {}, seed, weights);
    QVERIFY(!hasComponent(distant, QStringLiteral("tempo")));
    QVERIFY(!hasComponent(distant, QStringLiteral("energy")));

    // Tempo estimation can fold an otherwise matching rhythm to a half or
    // double octave. Those estimates must score as exact tempo matches.
    seed.contextTempoBpm = 85.0;
    const TrackScorer::Scored sameOctave = TrackScorer::score(
        makeCandidate(QStringLiteral("/85"), QStringLiteral("a"), {}, 0, -1, false,
                      QStringLiteral("album"), QStringLiteral("song"), 85.0, 0.75, 1),
        {}, seed, weights);
    const TrackScorer::Scored nearby = TrackScorer::score(
        makeCandidate(QStringLiteral("/95"), QStringLiteral("a"), {}, 0, -1, false,
                      QStringLiteral("album"), QStringLiteral("song"), 95.0, 0.75, 1),
        {}, seed, weights);
    const TrackScorer::Scored doubleOctave = TrackScorer::score(
        makeCandidate(QStringLiteral("/170"), QStringLiteral("a"), {}, 0, -1, false,
                      QStringLiteral("album"), QStringLiteral("song"), 170.0, 0.75, 1),
        {}, seed, weights);
    const double sameTempo = componentValue(sameOctave, QStringLiteral("tempo"));
    const double nearbyTempo = componentValue(nearby, QStringLiteral("tempo"));
    const double doubleOctaveTempo = componentValue(doubleOctave, QStringLiteral("tempo"));
    QVERIFY(sameTempo > nearbyTempo);
    QVERIFY(nearbyTempo > 0.0);
    QVERIFY(qFuzzyCompare(doubleOctaveTempo, sameTempo));

    seed.contextTempoBpm = 90.0;
    const TrackScorer::Scored halfOctave = TrackScorer::score(
        makeCandidate(QStringLiteral("/45"), QStringLiteral("a"), {}, 0, -1, false,
                      QStringLiteral("album"), QStringLiteral("song"), 45.0, 0.75),
        {}, seed, weights);
    QVERIFY(qFuzzyCompare(componentValue(halfOctave, QStringLiteral("tempo")), 0.4));
}

void RadioTest::unknownTempoOrEnergyYieldsNoComponent()
{
    TrackScorer::SeedContext knownContext;
    knownContext.contextTempoBpm = 120.0;
    knownContext.contextEnergy = 0.5;

    const TrackScorer::Scored unknownCandidate = TrackScorer::score(
        makeCandidate(QStringLiteral("/unknown"), QStringLiteral("a"), {}), {}, knownContext);
    QVERIFY(!hasComponent(unknownCandidate, QStringLiteral("tempo")));
    QVERIFY(!hasComponent(unknownCandidate, QStringLiteral("energy")));

    TrackScorer::SeedContext unknownContext;
    const TrackScorer::Scored knownCandidate = TrackScorer::score(
        makeCandidate(QStringLiteral("/known"), QStringLiteral("a"), {}, 0, -1, false,
                      QStringLiteral("album"), QStringLiteral("song"), 120.0, 0.5),
        {}, unknownContext);
    QVERIFY(!hasComponent(knownCandidate, QStringLiteral("tempo")));
    QVERIFY(!hasComponent(knownCandidate, QStringLiteral("energy")));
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

    TrackScorer::Candidate same = makeCandidate(QStringLiteral("/same"), QStringLiteral("a"), {}, 0, -1, false,
                                                  {}, {}, 120.0, 0.5, 10);
    TrackScorer::Candidate near = makeCandidate(QStringLiteral("/near"), QStringLiteral("b"), {}, 0, -1, false,
                                                  {}, {}, 120.0, 0.5, 11);
    TrackScorer::Candidate inverse = makeCandidate(QStringLiteral("/inverse"), QStringLiteral("c"), {}, 0, -1, false,
                                                     {}, {}, 120.0, 0.5, 12);

    const TrackScorer::Scored sameScored = TrackScorer::score(same, {}, seed, weights);
    QVERIFY(qFuzzyCompare(componentValue(sameScored, QStringLiteral("audio")), 2.0));

    const TrackScorer::Scored nearScored = TrackScorer::score(near, {}, seed, weights);
    QVERIFY(std::abs(componentValue(nearScored, QStringLiteral("audio")) - 1.2) < 0.000001);

    const TrackScorer::Scored inverseScored = TrackScorer::score(inverse, {}, seed, weights);
    QVERIFY(!hasComponent(inverseScored, QStringLiteral("audio")));
}

void RadioTest::unknownAudioEmbeddingYieldsNoComponent()
{
    const std::unordered_map<std::int64_t, std::vector<float>> embeddings{
        {10, std::vector<float>{1.0F, 0.0F}},
        {11, std::vector<float>{1.0F}},
    };
    TrackScorer::Candidate candidate = makeCandidate(QStringLiteral("/known"), QStringLiteral("a"), {});
    candidate.contentGroupId = 10;

    TrackScorer::SeedContext noCentroid;
    noCentroid.embeddingsByGroup = &embeddings;
    QVERIFY(!hasComponent(TrackScorer::score(candidate, {}, noCentroid), QStringLiteral("audio")));

    TrackScorer::SeedContext noLookup;
    noLookup.audioCentroid = {1.0F, 0.0F};
    QVERIFY(!hasComponent(TrackScorer::score(candidate, {}, noLookup), QStringLiteral("audio")));

    TrackScorer::SeedContext knownContext;
    knownContext.audioCentroid = {1.0F, 0.0F};
    knownContext.embeddingsByGroup = &embeddings;
    TrackScorer::Candidate missing = makeCandidate(QStringLiteral("/missing"), QStringLiteral("b"), {});
    missing.contentGroupId = 999;
    QVERIFY(!hasComponent(TrackScorer::score(missing, {}, knownContext), QStringLiteral("audio")));

    TrackScorer::Candidate mismatched = makeCandidate(QStringLiteral("/mismatch"), QStringLiteral("c"), {});
    mismatched.contentGroupId = 11;
    QVERIFY(!hasComponent(TrackScorer::score(mismatched, {}, knownContext), QStringLiteral("audio")));
}

void RadioTest::skipPenaltyScalesWithSkipRate()
{
    TrackScorer::SeedContext seed;
    TrackScorer::Affinity affinity;
    affinity.playEvents = 10;
    affinity.skipped = 5;

    // Smoothed rate: skipped / (playEvents + 2), so evidence tempers the blow.
    const TrackScorer::Scored scored =
        TrackScorer::score(makeCandidate(QStringLiteral("/a"), QStringLiteral("a"), {}), affinity, seed);
    QVERIFY(qFuzzyCompare(componentValue(scored, QStringLiteral("skips")), -2.5 * (5.0 / 12.0)));

    // A lone "not right now" skip on a barely-played track is a light touch,
    // not the maximum penalty the raw ratio would give.
    TrackScorer::Affinity lone;
    lone.playEvents = 1;
    lone.skipped = 1;
    const TrackScorer::Scored loneScored =
        TrackScorer::score(makeCandidate(QStringLiteral("/b"), QStringLiteral("b"), {}), lone, seed);
    QVERIFY(qFuzzyCompare(componentValue(loneScored, QStringLiteral("skips")), -2.5 * (1.0 / 3.0)));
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
        TrackScorer::score(makeCandidate(QStringLiteral("/a"), QStringLiteral("a"), {}), justPlayed, seed),
        QStringLiteral("recency"));
    const double older = componentValue(
        TrackScorer::score(makeCandidate(QStringLiteral("/b"), QStringLiteral("b"), {}), twoWeeks, seed),
        QStringLiteral("recency"));

    QVERIFY(recent < 0.0);
    QVERIFY(older < 0.0);
    QVERIFY(recent < older);  // more negative when played more recently
    QVERIFY(qFuzzyCompare(recent, -2.0));
}

void RadioTest::noveltyAtZeroHistoryScalesWithExploration()
{
    TrackScorer::SeedContext conservative;
    conservative.exploration0To100 = 0;
    TrackScorer::SeedContext exploratory;
    exploratory.exploration0To100 = 100;

    const double low = componentValue(
        TrackScorer::score(makeCandidate(QStringLiteral("/a"), QStringLiteral("a"), {}), {}, conservative),
        QStringLiteral("novelty"));
    const double high = componentValue(
        TrackScorer::score(makeCandidate(QStringLiteral("/a"), QStringLiteral("a"), {}), {}, exploratory),
        QStringLiteral("novelty"));

    QVERIFY(qFuzzyCompare(low, 0.8 * 1.0 * 0.5));   // (0.5 + 0/100)
    QVERIFY(qFuzzyCompare(high, 0.8 * 1.0 * 1.5));  // (0.5 + 100/100)
    QVERIFY(high > low);

    // Novelty fully decays once a track has been heard enough.
    TrackScorer::Affinity heard;
    heard.playEvents = 12;
    const TrackScorer::Scored scored =
        TrackScorer::score(makeCandidate(QStringLiteral("/a"), QStringLiteral("a"), {}), heard, exploratory);
    QVERIFY(!hasComponent(scored, QStringLiteral("novelty")));
}

void RadioTest::decayInactiveBeforeThreshold()
{
    const TrackScorer::RadioSessionDecay decay = TrackScorer::defaultSessionDecay();
    QVERIFY(qFuzzyCompare(TrackScorer::computeDecayFactor(1, decay), 1.0));
    QVERIFY(qFuzzyCompare(TrackScorer::computeDecayFactor(4, decay), 1.0));
    QVERIFY(qFuzzyCompare(TrackScorer::computeDecayFactor(5, decay), 1.0));
}

void RadioTest::linearDecayProgression()
{
    const TrackScorer::RadioSessionDecay decay = TrackScorer::defaultSessionDecay();
    QVERIFY(qFuzzyCompare(TrackScorer::computeDecayFactor(5, decay), 1.0));
    QVERIFY(qFuzzyCompare(TrackScorer::computeDecayFactor(6, decay), 0.9));
    QVERIFY(qFuzzyCompare(TrackScorer::computeDecayFactor(7, decay), 0.8));
}

void RadioTest::exponentialDecayProgression()
{
    TrackScorer::RadioSessionDecay decay = TrackScorer::defaultSessionDecay();
    decay.decayCurve = 1.0;

    QVERIFY(qFuzzyCompare(TrackScorer::computeDecayFactor(5, decay), 1.0));
    QVERIFY(std::abs(TrackScorer::computeDecayFactor(10, decay) - std::exp(-0.75)) < 0.000001);
    QVERIFY(std::abs(TrackScorer::computeDecayFactor(20, decay) - std::exp(-2.25)) < 0.000001);
}

void RadioTest::decayFloorsAreEnforced()
{
    TrackScorer::RadioSessionDecay decay = TrackScorer::defaultSessionDecay();
    decay.decayStartTrack = 0;

    QVERIFY(qFuzzyCompare(TrackScorer::applyDecayToNoveltyWeight(0.8, 100, decay),
                           decay.noveltyDecayFloor));
    QVERIFY(qFuzzyCompare(TrackScorer::applyDecayToRatingWeight(1.5, 100, decay),
                           decay.ratingDecayFloor));
    QCOMPARE(TrackScorer::applyDecayToNoveltyWeight(0.0, 100, decay), 0.0);
    QCOMPARE(TrackScorer::applyDecayToRatingWeight(0.0, 100, decay), 0.0);
}

void RadioTest::sessionDepthDecaysBehavioralWeights()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 6; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/track%1").arg(i), QStringLiteral("artist%1").arg(i),
                                     {}, 0, 100));
    }
    std::mt19937_64 rng(71u);
    RadioSession session(pool, {}, {}, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(6, {}, resolvePathToTrack);
    QCOMPARE(picks.size(), 6);
    const std::vector<TrackScorer::Component> fifth = session.reasonComponentsFor(picks.at(4).path);
    const std::vector<TrackScorer::Component> sixth = session.reasonComponentsFor(picks.at(5).path);
    QVERIFY(qFuzzyCompare(componentValue(fifth, QStringLiteral("rating")), 1.5));
    QVERIFY(qFuzzyCompare(componentValue(sixth, QStringLiteral("rating")), 1.5 * 0.9));
    QVERIFY(qFuzzyCompare(componentValue(fifth, QStringLiteral("novelty")), 0.8 * 0.8));
    QVERIFY(qFuzzyCompare(componentValue(sixth, QStringLiteral("novelty")), 0.8 * 0.9 * 0.8));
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
        QStringLiteral("/complete"), QStringLiteral("artist"), {QStringLiteral("rock")}, 0, 100, false,
        {}, {}, 120.0, 0.5, 10);
    TrackScorer::SeedContext deep = early;
    deep.sessionTrackNumber = 100;

    const TrackScorer::Scored earlyScored = TrackScorer::score(candidate, {}, early);
    const TrackScorer::Scored deepScored = TrackScorer::score(candidate, {}, deep);
    QVERIFY(!hasComponent(earlyScored, QStringLiteral("genre")));
    QVERIFY(!hasComponent(deepScored, QStringLiteral("genre")));
    QVERIFY(qFuzzyCompare(componentValue(earlyScored, QStringLiteral("tempo")),
                           componentValue(deepScored, QStringLiteral("tempo"))));
    QVERIFY(qFuzzyCompare(componentValue(earlyScored, QStringLiteral("energy")),
                           componentValue(deepScored, QStringLiteral("energy"))));
    QVERIFY(qFuzzyCompare(componentValue(earlyScored, QStringLiteral("audio")),
                           componentValue(deepScored, QStringLiteral("audio"))));
    QVERIFY(componentValue(deepScored, QStringLiteral("rating"))
            < componentValue(earlyScored, QStringLiteral("rating")));
    QVERIFY(componentValue(deepScored, QStringLiteral("novelty"))
            < componentValue(earlyScored, QStringLiteral("novelty")));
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
        makeCandidate(QStringLiteral("/a"), QStringLiteral("a"), {QStringLiteral("rock")}), affinity, seed);

    double sum = 0.0;
    for (const TrackScorer::Component &component : scored.components) {
        sum += component.value;
        QVERIFY(component.value != 0.0);  // zero-valued components are skipped
    }
    QVERIFY(qFuzzyCompare(sum, scored.score));
    QVERIFY(componentValue(scored, QStringLiteral("genre")) > 0.0);
    QVERIFY(componentValue(scored, QStringLiteral("skips")) < 0.0);
    QVERIFY(componentValue(scored, QStringLiteral("same-artist")) < 0.0);
}

void RadioTest::unratedAndUnknownYearYieldNoComponent()
{
    TrackScorer::SeedContext seed;
    seed.year = 2000;  // known, but the candidate's year is unknown

    const TrackScorer::Scored scored = TrackScorer::score(
        makeCandidate(QStringLiteral("/a"), QStringLiteral("a"), {}, /*year=*/0, /*rating=*/-1), {}, seed);

    QVERIFY(!hasComponent(scored, QStringLiteral("rating")));
    QVERIFY(!hasComponent(scored, QStringLiteral("era")));
}

// ---- RadioSession ----------------------------------------------------------

void RadioTest::mutationGenerationMovesEvenWhenNoPickResolves()
{
    // A moving-context batch whose candidates all fail to resolve still
    // advances the owned RNG even though no pick enters the queue.
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/a.flac"), QStringLiteral("artist-a"), {QStringLiteral("rock")}, 2000),
        makeCandidate(QStringLiteral("/b.flac"), QStringLiteral("artist-b"), {QStringLiteral("rock")}, 2000),
        makeCandidate(QStringLiteral("/c.flac"), QStringLiteral("artist-c"), {QStringLiteral("rock")}, 2000),
    };
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"),
                                                {QStringLiteral("rock")}, 2000);
    std::mt19937_64 rng(7u);
    RadioSession session(pool, {}, {}, std::vector<TrackScorer::Candidate>{seed},
                         RadioSession::ContextMode::MovingContext, 30, 1'000'000'000, &rng);

    const quint64 before = session.mutationGeneration();
    const std::vector<Track> picks = session.nextTracks(3, {}, [](const std::string &) { return Track{}; });

    QVERIFY(picks.empty());
    QVERIFY2(session.mutationGeneration() != before,
             "a queue-silent moving-context batch still advanced the owned RNG");
    QVERIFY(session.reasonFor("/a.flac").empty());
    QVERIFY(session.reasonFor("/b.flac").empty());
    QVERIFY(session.reasonFor("/c.flac").empty());
}

void RadioTest::unresolvedPinnedCandidateLeavesConstraintsUntouched()
{
    // In permanent single-anchor mode, a candidate whose resolver returns an
    // empty Track must not consume repeat, song-key, artist, album-cap, or
    // reason state before falling through to playable candidates.
    TrackScorer::Candidate unresolvable = makeCandidate(
        QStringLiteral("/missing.flac"), QStringLiteral("same-artist"), {QStringLiteral("rock")},
        2000, 100, true, QStringLiteral("shared-album"), QStringLiteral("shared-song"));
    TrackScorer::Candidate sameSongAndArtist = makeCandidate(
        QStringLiteral("/playable-same.flac"), QStringLiteral("same-artist"), {QStringLiteral("rock")},
        2000, 90, true, QStringLiteral("shared-album"), QStringLiteral("shared-song"));
    TrackScorer::Candidate secondFromSameAlbum = makeCandidate(
        QStringLiteral("/playable-album-2.flac"), QStringLiteral("other-artist"), {QStringLiteral("rock")},
        2000, 80, true, QStringLiteral("shared-album"), QStringLiteral("other-song"));
    TrackScorer::Candidate seed = makeCandidate(
        QStringLiteral("/seed.flac"), QStringLiteral("seed-artist"), {QStringLiteral("rock")}, 2000);

    // 1. All-unresolvable draw leaves mutationGeneration and constraints intact
    // so the candidate remains eligible once resolvable again.
    {
        std::mt19937_64 rng(7u);
        RadioSession session({unresolvable}, {}, {}, seed, 0, 1'000'000'000, &rng);
        const quint64 before = session.mutationGeneration();
        const std::vector<Track> empty = session.nextTracks(1, {}, [](const std::string &) { return Track{}; });
        QVERIFY(empty.empty());
        QCOMPARE(session.mutationGeneration(), before);
        QVERIFY(session.reasonFor(unresolvable.path).empty());

        const std::vector<Track> recovered = session.nextTracks(1, {}, resolvePathToTrack);
        QCOMPARE(recovered.size(), 1);
        QCOMPARE(recovered.front().path, unresolvable.path);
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
        QCOMPARE(picks.size(), 2);
        const std::unordered_set<std::string> pickedPaths{picks.at(0).path, picks.at(1).path};
        QVERIFY(pickedPaths.contains(sameSongAndArtist.path));
        QVERIFY(pickedPaths.contains(secondFromSameAlbum.path));
        QVERIFY(session.reasonFor(unresolvable.path).empty());
        QVERIFY(!session.reasonFor(sameSongAndArtist.path).empty());
        QVERIFY(!session.reasonFor(secondFromSameAlbum.path).empty());
    }

    // 3. Large all-unresolvable pools bound runtime resolver work without
    // quadratic rescoring, while keeping constraints untouched.
    {
        std::vector<TrackScorer::Candidate> largePool;
        largePool.reserve(4000);
        for (int i = 0; i < 4000; ++i) {
            largePool.push_back(makeCandidate(
                QStringLiteral("/bulk-%1.flac").arg(i),
                QStringLiteral("artist-%1").arg(i),
                {QStringLiteral("rock")}, 2000, 50 + (i % 50), true,
                QStringLiteral("album-%1").arg(i),
                QStringLiteral("song-%1").arg(i)));
        }

        // Single-anchor permanent mode.
        {
            std::mt19937_64 rng(17u);
            RadioSession session(largePool, {}, {}, seed, 0, 1'000'000'000, &rng);
            const quint64 before = session.mutationGeneration();
            int resolveCalls = 0;
            const std::vector<Track> empty = session.nextTracks(1, {}, [&resolveCalls](const std::string &) {
                ++resolveCalls;
                return Track{};
            });
            QVERIFY(empty.empty());
            QVERIFY2(resolveCalls > 0 && resolveCalls <= 64,
                     qPrintable(QStringLiteral("expected bounded resolver calls, got %1").arg(resolveCalls)));
            QCOMPARE(session.mutationGeneration(), before);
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
            QVERIFY(empty.empty());
            QVERIFY2(resolveCalls > 0 && resolveCalls <= 64,
                     qPrintable(QStringLiteral("expected bounded moving-context resolver calls, got %1").arg(resolveCalls)));
        }
    }

    // 4. When the top candidates fail to resolve, ranking reuse falls through
    // to the next playable candidate without leaving failed candidates consumed.
    {
        std::vector<TrackScorer::Candidate> pool;
        std::unordered_set<std::string> missingPaths;
        pool.reserve(500);
        for (int i = 0; i < 500; ++i) {
            const QString path = QStringLiteral("/ranked-%1.flac").arg(i, 4, 10, QLatin1Char('0'));
            const int rating = i < 10 ? 100 : (90 - (i % 40));
            if (i < 10) {
                missingPaths.insert(path.toStdString());
            }
            pool.push_back(makeCandidate(
                path, QStringLiteral("artist-%1").arg(i), {QStringLiteral("rock")}, 2000, rating, true,
                QStringLiteral("album-%1").arg(i), QStringLiteral("song-%1").arg(i)));
        }
        std::mt19937_64 rng(23u);
        RadioSession session(pool, {}, {}, seed, 0, 1'000'000'000, &rng);
        int resolveCalls = 0;
        const std::vector<Track> picks = session.nextTracks(1, {}, [&](const std::string &path) {
            ++resolveCalls;
            return missingPaths.contains(path) ? Track{} : resolvePathToTrack(path);
        });
        QCOMPARE(picks.size(), 1);
        QVERIFY(!missingPaths.contains(picks.front().path));
        QVERIFY2(resolveCalls <= 15,
                 qPrintable(QStringLiteral("expected reuse without excessive retries, got %1").arg(resolveCalls)));
        for (const std::string &missing : std::as_const(missingPaths)) {
            QVERIFY(session.reasonFor(missing).empty());
        }
    }
}

void RadioTest::artistThrottleNeverPicksSameArtistConsecutively()
{
    // Four strong same-artist candidates (distinct albums) plus filler; the hard
    // throttle must keep any artist out of three consecutive picks.
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 4; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/hot%1").arg(i), QStringLiteral("hot"),
                                     {QStringLiteral("rock")}, 2000, 100, true,
                                     QStringLiteral("hot\nalbum%1").arg(i)));
    }
    for (int i = 0; i < 6; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/f%1").arg(i), QStringLiteral("filler%1").arg(i),
                                     {QStringLiteral("rock")}, 2000, 40, false));
    }

    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"),
                                                {QStringLiteral("rock")}, 2000);
    std::mt19937_64 rng(12345u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(8, {}, resolvePathToTrack);
    QVERIFY(picks.size() >= 4);
    // Reconstruct each pick's artist (all "hot" tracks share one artist; each
    // filler is its own) and assert no artist is ever picked back-to-back.
    const auto artistOf = [](const std::string &path) {
        return path.starts_with("/hot") ? std::string("hot") : path.substr(2);
    };
    for (int i = 1; i < picks.size(); ++i) {
        QVERIFY(artistOf(picks.at(i - 1).path) != artistOf(picks.at(i).path));
    }
}

void RadioTest::albumCapLimitsTracksPerAlbum()
{
    // Three tracks share one album (distinct artists so the artist throttle does
    // not interfere); at most two may be committed per session.
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 3; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/alb%1").arg(i), QStringLiteral("artist%1").arg(i),
                                     {QStringLiteral("rock")}, 2000, 100, true,
                                     QStringLiteral("shared\nalbum")));
    }
    for (int i = 0; i < 6; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/o%1").arg(i), QStringLiteral("other%1").arg(i),
                                     {QStringLiteral("rock")}, 2000, 30, false,
                                     QStringLiteral("other%1\nalbum").arg(i)));
    }

    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"),
                                                {QStringLiteral("rock")}, 2000);
    std::mt19937_64 rng(999u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(9, {}, resolvePathToTrack);
    int albumCount = 0;
    for (const Track &pick : picks) {
        if (pick.path.starts_with("/alb")) {
            ++albumCount;
        }
    }
    QVERIFY2(albumCount <= 2, "more than two tracks from one album in a session");
}

void RadioTest::songKeyDedupUsesRecordingMbid()
{
    const std::string sharedSong = FoldKey::songKey("recording-1", {}, {});
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/copy-a"), QStringLiteral("artist-a"), {QStringLiteral("rock")}, 2000,
                      100, true, QStringLiteral("album-a"), QString::fromStdString(sharedSong)),
        makeCandidate(QStringLiteral("/copy-b"), QStringLiteral("artist-b"), {QStringLiteral("rock")}, 2000,
                      100, true, QStringLiteral("album-b"), QString::fromStdString(sharedSong)),
    };
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"),
                                                {QStringLiteral("rock")}, 2000);
    std::mt19937_64 rng(11u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(2, {}, resolvePathToTrack);
    QCOMPARE(picks.size(), 1);
    QVERIFY(picks.front().path == "/copy-a" || picks.front().path == "/copy-b");
}

void RadioTest::songKeyDedupFallsBackToArtistTitle()
{
    const std::string sharedSong = FoldKey::songKey({}, "  The Artist  ",
                                                "  The Song  ");
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/lossless.flac"), QStringLiteral("artist-a"), {QStringLiteral("rock")},
                      2000, 100, true, QStringLiteral("album-a"), QString::fromStdString(sharedSong)),
        makeCandidate(QStringLiteral("/portable.opus"), QStringLiteral("artist-b"), {QStringLiteral("rock")},
                      2000, 100, true, QStringLiteral("album-b"), QString::fromStdString(sharedSong)),
    };
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"),
                                                {QStringLiteral("rock")}, 2000);
    std::mt19937_64 rng(12u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(2, {}, resolvePathToTrack);
    QCOMPARE(picks.size(), 1);
    QVERIFY(picks.front().path == "/lossless.flac"
            || picks.front().path == "/portable.opus");
}

void RadioTest::albumCapUsesReleaseGroupKey()
{
    const std::string sharedAlbum = FoldKey::albumGroupKey("release-group-1",
                                                       "Album Artist",
                                                       "Original Edition");
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 3; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/rg%1").arg(i), QStringLiteral("rg-artist%1").arg(i),
                                     {QStringLiteral("rock")}, 2000, 100, true, QString::fromStdString(sharedAlbum)));
    }
    for (int i = 0; i < 6; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/other%1").arg(i), QStringLiteral("other%1").arg(i),
                                     {QStringLiteral("rock")}, 2000, 30, false,
                                     QStringLiteral("other%1\nalbum").arg(i)));
    }

    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"),
                                                {QStringLiteral("rock")}, 2000);
    std::mt19937_64 rng(13u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(9, {}, resolvePathToTrack);
    int albumCount = 0;
    for (const Track &pick : picks) {
        if (pick.path.starts_with("/rg")) {
            ++albumCount;
        }
    }
    QVERIFY2(albumCount <= 2, "more than two tracks from one release group in a session");
}

void RadioTest::noRepeatsWithinSession()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 5; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/t%1").arg(i), QStringLiteral("artist%1").arg(i),
                                     {QStringLiteral("rock")}, 2000));
    }
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"),
                                                {QStringLiteral("rock")}, 2000);
    std::mt19937_64 rng(7u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(20, {}, resolvePathToTrack);  // more than the pool
    std::unordered_set<std::string> seen;
    for (const Track &pick : picks) {
        QVERIFY2(!seen.contains(pick.path), "a path was picked twice in one session");
        seen.insert(pick.path);
    }
    QVERIFY(picks.size() <= pool.size());
}

void RadioTest::excludePathsAreRespected()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 5; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/t%1").arg(i), QStringLiteral("artist%1").arg(i),
                                     {QStringLiteral("rock")}, 2000));
    }
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"),
                                                {QStringLiteral("rock")}, 2000);
    std::mt19937_64 rng(3u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::unordered_set<std::string> exclude{"/t0", "/t3"};
    const std::vector<Track> picks = session.nextTracks(20, exclude, resolvePathToTrack);
    for (const Track &pick : picks) {
        QVERIFY(!exclude.contains(pick.path));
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
        pool.push_back(makeCandidate(QStringLiteral("/rockA"), QStringLiteral("rocka"),
                                     {QStringLiteral("rock")}, 2000));
        pool.push_back(makeCandidate(QStringLiteral("/rockB"), QStringLiteral("rockb"),
                                     {QStringLiteral("rock")}, 2000));
        for (int i = 0; i < 3; ++i) {
            pool.push_back(makeCandidate(QStringLiteral("/r%1").arg(i), QStringLiteral("feed%1").arg(i),
                                         {QStringLiteral("rock")}, 2000));
        }
        return pool;
    };
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"),
                                                {QStringLiteral("pop")}, 2000);

    // A non-empty IDF map is needed so a genre match actually contributes: an
    // empty map (the default) makes every genre score as IDF 0.
    const std::unordered_map<std::string, double> genreIdf{{"pop", 2.0}, {"rock", 2.0}};

    std::mt19937_64 rngA(42u);
    RadioSession noDrift(buildPool(), {}, genreIdf, seed, 30, 1'000'000'000, &rngA);
    const std::vector<Track> before = noDrift.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(before.size(), 1);
    QVERIFY2(!(noDrift.reasonFor(before.front().path).find("genre") != std::string::npos),
             "genre matched before any rock was played");

    std::mt19937_64 rngB(42u);
    RadioSession drifted(buildPool(), {}, genreIdf, seed, 30, 1'000'000'000, &rngB);
    for (int i = 0; i < 3; ++i) {
        drifted.notePlayed(resolvePathToTrack(QStringLiteral("/r%1").arg(i).toStdString()));
    }
    const std::vector<Track> after = drifted.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(after.size(), 1);
    QVERIFY2(after.front().path == "/rockA" || after.front().path == "/rockB",
             "feed tracks should be exhausted, leaving the rock candidates");
    QVERIFY2((drifted.reasonFor(after.front().path).find("genre") != std::string::npos),
             "rolling window did not drift genre toward rock");
}

void RadioTest::rollingSonicContextUsesPlayedMean()
{
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/target"), QStringLiteral("target"), {}, 0, -1, false,
                      QStringLiteral("album-target"), QStringLiteral("song-target"), 110.0, 0.5),
        makeCandidate(QStringLiteral("/feed-a"), QStringLiteral("feed-a"), {}, 0, -1, false,
                      QStringLiteral("album-feed-a"), QStringLiteral("song-feed-a"), 90.0, 0.2),
        makeCandidate(QStringLiteral("/feed-b"), QStringLiteral("feed-b"), {}, 0, -1, false,
                      QStringLiteral("album-feed-b"), QStringLiteral("song-feed-b"), 130.0, 0.8),
        makeCandidate(QStringLiteral("/feed-unknown"), QStringLiteral("feed-unknown"), {}, 0, -1, false,
                      QStringLiteral("album-feed-u"), QStringLiteral("song-feed-u")),
    };
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"), {}, 0, -1, false,
                                                QStringLiteral("album-seed"), QStringLiteral("song-seed"), 60.0, 0.0);
    std::mt19937_64 rng(7u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    session.notePlayed(resolvePathToTrack("/feed-a"));
    session.notePlayed(resolvePathToTrack("/feed-b"));
    session.notePlayed(resolvePathToTrack("/feed-unknown"));

    const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(picks.size(), 1);
    QCOMPARE(picks.front().path, std::string("/target"));

    const std::vector<TrackScorer::Component> components = session.reasonComponentsFor("/target");
    QVERIFY(qFuzzyCompare(componentValue(components, QStringLiteral("tempo")), 0.4));
    QVERIFY(qFuzzyCompare(componentValue(components, QStringLiteral("energy")), 0.6));
}

void RadioTest::anchorlessInitialContextUsesScalarsAndEmbedding()
{
    const std::unordered_map<std::int64_t, std::vector<float>> embeddings{
        {1, std::vector<float>{1.0F, 0.0F}},
        {2, std::vector<float>{1.0F, 0.0F}},
    };
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/target"), QStringLiteral("target"), {QStringLiteral("rock")},
                      2000, -1, false, QStringLiteral("album-target"), QStringLiteral("song-target"),
                      120.0, 0.5, 2),
        makeCandidate(QStringLiteral("/current"), QStringLiteral("current"), {QStringLiteral("rock")},
                      2000, -1, false, QStringLiteral("album-current"), QStringLiteral("song-current"),
                      120.0, 0.5, 1),
    };
    std::mt19937_64 rng(9u);
    RadioSession session(pool, {}, {{"rock", 1.0}}, 30, 1'000'000'000, &rng,
                         TrackScorer::defaultWeights(), embeddings);
    // Radio Shuffle remains anchorless, but registers the enriched current
    // candidate before feeding the audible track into its rolling context.
    session.notePlayed(playedTrack(QStringLiteral("/current"), QStringLiteral("current")));

    const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(picks.size(), 1);
    QCOMPARE(picks.front().path, std::string("/target"));

    const std::vector<TrackScorer::Component> components = session.reasonComponentsFor("/target");
    QVERIFY(hasComponent(components, QStringLiteral("tempo")));
    QVERIFY(hasComponent(components, QStringLiteral("energy")));
    QVERIFY(hasComponent(components, QStringLiteral("audio")));
}

void RadioTest::substitutedBestCopyFeedsRollingContext()
{
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/dup-a"), QStringLiteral("dup"), {}, 0, -1, false,
                      QStringLiteral("album-dup"), QStringLiteral("song-dup"), 100.0, 0.4),
        makeCandidate(QStringLiteral("/target"), QStringLiteral("target"), {}, 0, -1, false,
                      QStringLiteral("album-target"), QStringLiteral("song-target"), 100.0, 0.4),
    };
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"), {});
    std::mt19937_64 rng(9u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    // Force the dup pick, substituted by the resolver to a non-pool best copy.
    const std::vector<Track> firstPicks =
        session.nextTracks(1, {"/target"}, [](const std::string &path) {
            Q_UNUSED(path);
            return playedTrack(QStringLiteral("/dup-best"), QStringLiteral("dup"));
        });
    QCOMPARE(firstPicks.size(), 1);
    QCOMPARE(firstPicks.front().path, std::string("/dup-best"));

    session.notePlayed(firstPicks.front());

    const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(picks.size(), 1);
    QCOMPARE(picks.front().path, std::string("/target"));

    // The played best copy resolves through the aliased candidate row, so the
    // rolling sonic context knows its scalars and the target scores on them.
    const std::vector<TrackScorer::Component> components = session.reasonComponentsFor("/target");
    QVERIFY(qFuzzyCompare(componentValue(components, QStringLiteral("tempo")), 0.4));
    QVERIFY(qFuzzyCompare(componentValue(components, QStringLiteral("energy")), 0.6));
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
        makeCandidate(QStringLiteral("/target"), QStringLiteral("target"), {}, 0, -1, false,
                      QStringLiteral("album-target"), QStringLiteral("song-target"), -1.0, -1.0, 4),
        makeCandidate(QStringLiteral("/feed-a"), QStringLiteral("feed-a"), {}, 0, -1, false,
                      QStringLiteral("album-feed-a"), QStringLiteral("song-feed-a"), -1.0, -1.0, 2),
        makeCandidate(QStringLiteral("/feed-b"), QStringLiteral("feed-b"), {}, 0, -1, false,
                      QStringLiteral("album-feed-b"), QStringLiteral("song-feed-b"), -1.0, -1.0, 3),
        makeCandidate(QStringLiteral("/feed-unknown"), QStringLiteral("feed-unknown"), {}, 0, -1, false,
                      QStringLiteral("album-feed-u"), QStringLiteral("song-feed-u")),
    };
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"), {}, 0, -1, false,
                                                QStringLiteral("album-seed"), QStringLiteral("song-seed"),
                                                -1.0, -1.0, 1);
    std::mt19937_64 rng(8u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng,
                         TrackScorer::defaultWeights(), embeddings);

    session.notePlayed(resolvePathToTrack("/feed-a"));
    session.notePlayed(resolvePathToTrack("/feed-b"));
    session.notePlayed(resolvePathToTrack("/feed-unknown"));

    const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(picks.size(), 1);
    QCOMPARE(picks.front().path, std::string("/target"));

    const std::vector<TrackScorer::Component> components = session.reasonComponentsFor("/target");
    QVERIFY(std::abs(componentValue(components, QStringLiteral("audio")) - 1.2) < 0.000001);
}

void RadioTest::reasonForNonEmptyOnPick()
{
    std::vector<TrackScorer::Candidate> pool{makeCandidate(QStringLiteral("/t0"), QStringLiteral("a"),
                                                       {QStringLiteral("rock")}, 2000, 90, true)};
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"),
                                                {QStringLiteral("rock")}, 2000);
    std::mt19937_64 rng(1u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(picks.size(), 1);
    QVERIFY(!session.reasonFor(picks.front().path).empty());
    QVERIFY(session.reasonFor("/never").empty());
}

void RadioTest::reasonComponentsRoundTripFromPick()
{
    std::vector<TrackScorer::Candidate> pool{makeCandidate(QStringLiteral("/t0"), QStringLiteral("a"),
                                                       {QStringLiteral("rock")}, 2000, 90, true)};
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"),
                                                {QStringLiteral("rock")}, 2000);
    std::mt19937_64 rng(1u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(picks.size(), 1);
    QVERIFY(!session.reasonComponentsFor(picks.front().path).empty());
    QVERIFY(session.reasonComponentsFor("/never").empty());
}

void RadioTest::resolvedPickStoresReasonUnderResolvedPath()
{
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/low-quality.flac"), QStringLiteral("a"), {QStringLiteral("rock")}, 2000, 90, true,
                      QStringLiteral("album-low"), QStringLiteral("song:shared")),
        makeCandidate(QStringLiteral("/best-copy.flac"), QStringLiteral("b"), {QStringLiteral("rock")}, 2000, 50, true,
                      QStringLiteral("album-best"), QStringLiteral("song:other")),
    };
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"),
                                                {QStringLiteral("rock")}, 2000);
    std::mt19937_64 rng(1u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::unordered_set<std::string> excludeBest{"/best-copy.flac"};
    const auto resolveBestCopy = [](const std::string &path) {
        return resolvePathToTrack(path == "/low-quality.flac" ? std::string("/best-copy.flac") : path);
    };

    const std::vector<Track> picks = session.nextTracks(1, excludeBest, resolveBestCopy);
    QCOMPARE(picks.size(), 1);
    QCOMPARE(picks.front().path, std::string("/best-copy.flac"));
    QVERIFY(!session.reasonComponentsFor("/low-quality.flac").empty());
    QVERIFY(!session.reasonComponentsFor("/best-copy.flac").empty());

    const std::vector<RadioSession::PickReason> reasons = session.pickReasons();
    QCOMPARE(reasons.size(), 1);
    QCOMPARE(reasons.front().path, std::string("/best-copy.flac"));

    const QJsonArray usedPaths = toQObj(session.constraintState()).value(QStringLiteral("usedPaths")).toArray();
    QStringList used;
    used.reserve(usedPaths.size());
    for (const QJsonValue &value : usedPaths) {
        used.push_back(value.toString());
    }
    QVERIFY(used.contains(QStringLiteral("/low-quality.flac")));
    QVERIFY(used.contains(QStringLiteral("/best-copy.flac")));

    const std::vector<Track> later = session.nextTracks(2, {}, resolvePathToTrack);
    QVERIFY(later.empty());
}

void RadioTest::deferredResolutionAliasesWorkerPick()
{
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/candidate.flac"), QStringLiteral("artist"),
                      {QStringLiteral("rock")}, 2000, 90, true),
    };
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"),
                                                {QStringLiteral("rock")}, 2000);
    std::mt19937_64 rng(1u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> workerPicks = session.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(workerPicks.size(), 1);
    session.aliasResolvedPath(workerPicks.front().path, "/preferred.flac");

    QVERIFY(!session.reasonComponentsFor("/preferred.flac").empty());
    QCOMPARE(session.pickReasons().front().path, std::string("/preferred.flac"));
    const QJsonArray usedPaths = toQObj(session.constraintState()).value(QStringLiteral("usedPaths")).toArray();
    QVERIFY(usedPaths.contains(QJsonValue(QStringLiteral("/candidate.flac"))));
    QVERIFY(usedPaths.contains(QJsonValue(QStringLiteral("/preferred.flac"))));
}

void RadioTest::pickReasonsEnumeratesStoredComponents()
{
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/t0"), QStringLiteral("a"), {QStringLiteral("rock")}, 2000, 90, true),
        makeCandidate(QStringLiteral("/t1"), QStringLiteral("b"), {QStringLiteral("rock")}, 2001, 70, true),
    };
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"),
                                                {QStringLiteral("rock")}, 2000);
    std::mt19937_64 rng(1u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(2, {}, resolvePathToTrack);
    QCOMPARE(picks.size(), 2);

    const std::vector<RadioSession::PickReason> reasons = session.pickReasons();
    QCOMPARE(reasons.size(), picks.size());
    for (qsizetype i = 0; i < reasons.size(); ++i) {
        QCOMPARE(reasons.at(i).path, picks.at(i).path);
        const std::vector<TrackScorer::Component> byPath = session.reasonComponentsFor(reasons.at(i).path);
        QCOMPARE(reasons.at(i).components.size(), byPath.size());
        for (qsizetype j = 0; j < reasons.at(i).components.size(); ++j) {
            QCOMPARE(reasons.at(i).components.at(j).name, byPath.at(j).name);
            QCOMPARE(reasons.at(i).components.at(j).value, byPath.at(j).value);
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

    QCOMPARE(ReasonText::sentence(components),
             QStringLiteral("Radio pick: matches the session's mood · you rate it highly "
	                            "(held back: heard recently)"));
}

void RadioTest::reasonSentenceNamesAudio()
{
    const std::vector<TrackScorer::Component> components{
        {"audio", 1.2},
        {"energy", 0.6},
    };

    QCOMPARE(ReasonText::sentence(components),
             QStringLiteral("Radio pick: sounds similar · similar energy"));
}

void RadioTest::reasonSentenceNamesTempoAndEnergy()
{
    const std::vector<TrackScorer::Component> components{
        {"tempo", 0.4},
        {"energy", 0.6},
    };

    QCOMPARE(ReasonText::sentence(components),
             QStringLiteral("Radio pick: similar energy · matches the pace"));
}

void RadioTest::reasonSentenceHandlesPenaltyOnly()
{
    const std::vector<TrackScorer::Component> components{
        {"skips", -0.8},
        {"recency", -0.6},
    };

    QCOMPARE(ReasonText::sentence(components),
             QStringLiteral("Radio pick (held back): often skipped early · heard recently"));
}

void RadioTest::reasonSentenceEmptyOnEmptyInput()
{
    QVERIFY(ReasonText::sentence({}).empty());
}

void RadioTest::reasonBreakdownFormatsSigned()
{
    const std::vector<TrackScorer::Component> components{
        {"recency", -0.6},
        {"genre", 2.1},
    };

    QCOMPARE(ReasonText::breakdown(components), QStringLiteral("genre +2.1 · recency -0.6"));
}

void RadioTest::setExplorationTakesEffectOnSubsequentPicks()
{
    // Two candidates, no genre/year/rating overlap with the seed and no
    // affinity history: the only component in play is novelty, which scales
    // directly with the exploration knob (see
    // RadioTest::noveltyAtZeroHistoryScalesWithExploration for the same math
    // against TrackScorer directly).
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/a"), QStringLiteral("artist-a"), {}),
        makeCandidate(QStringLiteral("/b"), QStringLiteral("artist-b"), {}),
    };
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"), {});
    std::mt19937_64 rng(1u);
    RadioSession session(pool, {}, {}, seed, /*exploration=*/0, 1'000'000'000, &rng);

    const std::vector<Track> first = session.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(first.size(), 1);
    // kNoveltyWeight(0.8) * noveltyRatio(1.0) * explorationScale(0.5 + 0/100).
    QVERIFY2((session.reasonFor(first.front().path).find("novelty +0.4") != std::string::npos),
             session.reasonFor(first.front().path).c_str());

    session.setExploration(100);
    const std::vector<Track> second = session.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(second.size(), 1);
    // kNoveltyWeight(0.8) * noveltyRatio(1.0) * explorationScale(0.5 + 100/100).
    QVERIFY2((session.reasonFor(second.front().path).find("novelty +1.2") != std::string::npos),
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
        pool.push_back(makeCandidate(QStringLiteral("/hot%1").arg(i), QStringLiteral("hot"),
                                     {QStringLiteral("rock")}, 2000, 100, true,
                                     QStringLiteral("hot\nalbum%1").arg(i)));
    }
    for (int i = 0; i < 15; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/f%1").arg(i), QStringLiteral("filler%1").arg(i),
                                     {QStringLiteral("rock")}, 2000, 40, false));
    }
    TrackScorer::Candidate seed = makeCandidate(QStringLiteral("/seed"), QStringLiteral("seed"),
                                                {QStringLiteral("rock")}, 2000);
    std::mt19937_64 rng(2024u);
    RadioSession session(pool, {}, {}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(15, {}, resolvePathToTrack);
    QCOMPARE(picks.size(), 15);
    QStringList paths;
    for (const Track &pick : picks) {
        paths.push_back(QString::fromStdString(pick.path));
    }
    std::reverse(pool.begin(), pool.end());
    std::mt19937_64 replayRng(2024u);
    RadioSession replay(pool, {}, {}, seed, 30, 1'000'000'000, &replayRng);
    QStringList expectedPaths;
    for (const Track &pick : replay.nextTracks(15, {}, resolvePathToTrack)) expectedPaths.push_back(QString::fromStdString(pick.path));
    QCOMPARE(paths, expectedPaths);

    const auto artistOf = [](const std::string &path) {
        return path.starts_with("/hot") ? std::string("hot") : path.substr(2);
    };
    std::unordered_set<std::string> seen;
    for (int i = 0; i < picks.size(); ++i) {
        QVERIFY2(!seen.contains(picks.at(i).path), "a path repeated within a 15-pick batch");
        seen.insert(picks.at(i).path);
        if (i > 0) {
            QVERIFY2(artistOf(picks.at(i - 1).path) != artistOf(picks.at(i).path),
                     "same artist picked back-to-back in a 15-pick batch");
        }
    }
}

void RadioTest::movingBatchMatchesRepeatedSingles()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 10; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/moving%1").arg(i), QStringLiteral("artist%1").arg(i),
                                     {QStringLiteral("rock")}, 2000));
    }
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(QStringLiteral("/anchor-rock"), QStringLiteral("anchor-rock"),
                      {QStringLiteral("rock")}, 2000),
        makeCandidate(QStringLiteral("/anchor-jazz"), QStringLiteral("anchor-jazz"),
                      {QStringLiteral("jazz")}, 2000),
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

    QCOMPARE(trackPaths(batchPicks), trackPaths(singlePicks));
    QCOMPARE(QJsonDocument(toQObj(batch.constraintState())).toJson(QJsonDocument::Compact),
             QJsonDocument(toQObj(singles.constraintState())).toJson(QJsonDocument::Compact));
}

void RadioTest::movingPendingArtistThrottlePersistsAcrossCalls()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 12; ++i) {
        const QString artist = QStringLiteral("artist%1").arg(i % 4);
        pool.push_back(makeCandidate(QStringLiteral("/pending-artist%1").arg(i), artist, {}, 2000,
                                     -1, false, QStringLiteral("album%1\n%2").arg(artist).arg(i)));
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

    QCOMPARE(trackPaths(batchPicks), trackPaths(singlePicks));
    QCOMPARE(QJsonDocument(toQObj(batch.constraintState())).toJson(QJsonDocument::Compact),
             QJsonDocument(toQObj(singles.constraintState())).toJson(QJsonDocument::Compact));
}

void RadioTest::retainPendingPathsReportsNoOpRemovalAndReorder()
{
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/pending-a"), QStringLiteral("artist-a"), {QStringLiteral("rock")}),
        makeCandidate(QStringLiteral("/pending-b"), QStringLiteral("artist-b"), {QStringLiteral("rock")}),
        makeCandidate(QStringLiteral("/pending-c"), QStringLiteral("artist-c"), {QStringLiteral("rock")}),
    };
    std::mt19937_64 rng(37u);
    RadioSession session(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000, &rng);
    QCOMPARE(session.nextTracks(2, {}, resolvePathToTrack).size(), 2);

    const QJsonArray pendingJson = toQObj(session.constraintState()).value(QStringLiteral("pendingPaths")).toArray();
    std::vector<std::string> pending;
    for (const QJsonValue &value : pendingJson) {
        pending.push_back(value.toString().toStdString());
    }
    QCOMPARE(pending.size(), std::size_t(2));
    QVERIFY(!session.retainPendingPaths(pending));

    const std::vector<std::string> reordered{pending.at(1), pending.at(0)};
    QVERIFY(session.retainPendingPaths(reordered));
    QVERIFY(!session.retainPendingPaths(reordered));
    QVERIFY(session.retainPendingPaths({reordered.front()}));
    QVERIFY(!session.retainPendingPaths({reordered.front()}));
}

void RadioTest::movingConfirmationReplacesPendingContext()
{
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/started"), QStringLiteral("started"), {QStringLiteral("rock")}, 2000,
                      100, true),
        makeCandidate(QStringLiteral("/future"), QStringLiteral("future"), {QStringLiteral("rock")}, 2000),
    };
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(QStringLiteral("/anchor"), QStringLiteral("anchor"), {QStringLiteral("jazz")}, 2000),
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
    QCOMPARE(started.size(), 1);
    QCOMPARE(trackPaths(started), trackPaths(pendingStarted));
    QCOMPARE(started.front().path, std::string("/started"));

    const QJsonObject pendingBefore = toQObj(confirmed.constraintState());
    QCOMPARE(pendingBefore.value(QStringLiteral("confirmedContext")).toArray().size(), 0);
    QCOMPARE(pendingBefore.value(QStringLiteral("pendingPaths")).toArray().size(), 1);

    confirmed.notePlayed(started.front());
    const QJsonObject confirmedState = toQObj(confirmed.constraintState());
    QCOMPARE(confirmedState.value(QStringLiteral("pendingPaths")).toArray().size(), 0);
    const QJsonArray confirmedRows = confirmedState.value(QStringLiteral("confirmedContext")).toArray();
    QCOMPARE(confirmedRows.size(), 1);
    QCOMPARE(confirmedRows.first().toObject().value(QStringLiteral("path")).toString(), started.front().path);
    QCOMPARE(confirmedRows.first().toObject().value(QStringLiteral("weight")).toDouble(), 1.0);

    const std::vector<Track> futureConfirmed = confirmed.nextTracks(1, {}, resolvePathToTrack);
    const std::vector<Track> futurePending = pending.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(futureConfirmed.size(), 1);
    QCOMPARE(futurePending.size(), 1);
    QCOMPARE(futureConfirmed.front().path, std::string("/future"));
    QCOMPARE(futurePending.front().path, std::string("/future"));
    const double confirmedGenre = componentValue(confirmed.reasonComponentsFor("/future"),
                                                 QStringLiteral("genre"));
    const double pendingGenre = componentValue(pending.reasonComponentsFor("/future"),
                                               QStringLiteral("genre"));
    QVERIFY(confirmedGenre > pendingGenre);
}

void RadioTest::movingPendingInvalidationDoesNotConfirm()
{
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/pending"), QStringLiteral("pending"), {QStringLiteral("rock")}, 2000,
                      100, true),
        makeCandidate(QStringLiteral("/future"), QStringLiteral("future"), {QStringLiteral("rock")}, 2000),
    };
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(QStringLiteral("/anchor"), QStringLiteral("anchor"), {QStringLiteral("jazz")}, 2000),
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
    QCOMPARE(retained.nextTracks(1, holdFuture, resolvePathToTrack).size(), 1);
    QCOMPARE(invalidated.nextTracks(1, holdFuture, resolvePathToTrack).size(), 1);
    invalidated.retainPendingPaths({"/not-pending"});

    const QJsonObject invalidatedState = toQObj(invalidated.constraintState());
    QCOMPARE(invalidatedState.value(QStringLiteral("pendingPaths")).toArray().size(), 0);
    QCOMPARE(invalidatedState.value(QStringLiteral("confirmedContext")).toArray().size(), 0);

    const std::vector<Track> retainedFuture = retained.nextTracks(1, {}, resolvePathToTrack);
    const std::vector<Track> invalidatedFuture = invalidated.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(retainedFuture.size(), 1);
    QCOMPARE(invalidatedFuture.size(), 1);
    QCOMPARE(retainedFuture.front().path, std::string("/future"));
    QCOMPARE(invalidatedFuture.front().path, std::string("/future"));
    const double retainedGenre = componentValue(retained.reasonComponentsFor("/future"),
                                                QStringLiteral("genre"));
    QVERIFY(retainedGenre > 0.0);
    QVERIFY((invalidated.reasonFor("/future").find("genre") == std::string::npos));
}

void RadioTest::movingConfirmedContextSurvivesPendingReconciliation()
{
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/started"), QStringLiteral("started"), {QStringLiteral("rock")}, 2000,
                      100, true),
        makeCandidate(QStringLiteral("/future"), QStringLiteral("future"), {QStringLiteral("rock")}, 2000),
    };
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(QStringLiteral("/anchor"), QStringLiteral("anchor"), {QStringLiteral("jazz")}, 2000),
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
    QCOMPARE(started.size(), 1);
    session.notePlayed(started.front());
    session.retainPendingPaths({});

    const QJsonObject state = toQObj(session.constraintState());
    QCOMPARE(state.value(QStringLiteral("pendingPaths")).toArray().size(), 0);
    QCOMPARE(state.value(QStringLiteral("confirmedContext")).toArray().size(), 1);
    const std::vector<Track> future = session.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(future.size(), 1);
    QCOMPARE(future.front().path, std::string("/future"));
    QVERIFY((session.reasonFor("/future").find("genre") != std::string::npos));
}

void RadioTest::movingConfirmedWeightsOutliveArtistThrottle()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 5; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/confirmed%1").arg(i), QStringLiteral("artist%1").arg(i),
                                     {QStringLiteral("genre%1").arg(i)}, 2000));
    }
    RadioSession session(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000);
    for (int i = 0; i < pool.size(); ++i) {
        session.notePlayed(playedTrack(pool.at(i).path, QStringLiteral("Artist %1").arg(i)));
    }

    const QJsonObject state = toQObj(session.constraintState());
    QCOMPARE(state.value(QStringLiteral("recentArtists")).toArray().size(), 3);
    const QJsonArray rows = state.value(QStringLiteral("confirmedContext")).toArray();
    QCOMPARE(rows.size(), 5);
    const double decay = std::exp2(-1.0 / 3.0);
    for (int i = 0; i < rows.size(); ++i) {
        const double expected = std::pow(decay, rows.size() - i - 1);
        QVERIFY(std::abs(rows.at(i).toObject().value(QStringLiteral("weight")).toDouble() - expected) < 0.000001);
    }
}

void RadioTest::movingConfirmedContextPrunesAtBoundedSize()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 300; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/long-context%1").arg(i),
                                     QStringLiteral("long-artist%1").arg(i), {}, 2000));
    }
    RadioSession session(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000);
    for (const TrackScorer::Candidate &candidate : pool) {
        session.notePlayed(playedTrack(candidate.path, candidate.artistFolded));
    }

    const QJsonObject state = toQObj(session.constraintState());
    const QJsonArray rows = state.value(QStringLiteral("confirmedContext")).toArray();
    QVERIFY(rows.size() < 70);
    QVERIFY(rows.size() > 1);
    QCOMPARE(rows.last().toObject().value(QStringLiteral("path")).toString(), QStringLiteral("/long-context299"));
    QCOMPARE(rows.last().toObject().value(QStringLiteral("weight")).toDouble(), 1.0);
    QVERIFY(rows.first().toObject().value(QStringLiteral("weight")).toDouble() < 1.0);
    QCOMPARE(state.value(QStringLiteral("contextCandidates")).toArray().size(), rows.size());
}

void RadioTest::movingWeightedContextUsesConfirmedFields()
{
    {
        const std::vector<TrackScorer::Candidate> pool{
            makeCandidate(QStringLiteral("/played-genre"), QStringLiteral("played"), {QStringLiteral("jazz")}),
            makeCandidate(QStringLiteral("/target-genre"), QStringLiteral("target"), {QStringLiteral("jazz")}),
        };
        std::mt19937_64 rng(1u);
        RadioSession session(pool, {}, {{"jazz", 2.0}}, {},
                             RadioSession::ContextMode::MovingContext, 30, 1'000'000'000, &rng);
        session.notePlayed(resolvePathToTrack("/played-genre"));
        const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
        QCOMPARE(picks.size(), 1);
        QVERIFY(hasComponent(session.reasonComponentsFor(picks.front().path), QStringLiteral("genre")));
    }

    {
        const std::vector<TrackScorer::Candidate> pool{
            makeCandidate(QStringLiteral("/played-year"), QStringLiteral("played"), {}, 1990),
            makeCandidate(QStringLiteral("/target-year"), QStringLiteral("target"), {}, 1990),
        };
        std::mt19937_64 rng(2u);
        RadioSession session(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                             30, 1'000'000'000, &rng);
        session.notePlayed(resolvePathToTrack("/played-year"));
        const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
        QCOMPARE(picks.size(), 1);
        QVERIFY(hasComponent(session.reasonComponentsFor(picks.front().path), QStringLiteral("era")));
    }

    {
        const std::vector<TrackScorer::Candidate> pool{
            makeCandidate(QStringLiteral("/played-sonic"), QStringLiteral("played"), {}, 0, -1, false,
                          {}, {}, 120.0, 0.5),
            makeCandidate(QStringLiteral("/target-sonic"), QStringLiteral("target"), {}, 0, -1, false,
                          {}, {}, 120.0, 0.5),
        };
        std::mt19937_64 rng(3u);
        RadioSession session(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                             30, 1'000'000'000, &rng);
        session.notePlayed(resolvePathToTrack("/played-sonic"));
        const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
        QCOMPARE(picks.size(), 1);
        const std::vector<TrackScorer::Component> components = session.reasonComponentsFor(picks.front().path);
        QVERIFY(hasComponent(components, QStringLiteral("tempo")));
        QVERIFY(hasComponent(components, QStringLiteral("energy")));
    }

    {
        const std::unordered_map<std::int64_t, std::vector<float>> embeddings{
            {1, {1.0F, 0.0F}},
            {2, {1.0F, 0.0F}},
        };
        const std::vector<TrackScorer::Candidate> pool{
            makeCandidate(QStringLiteral("/played-audio"), QStringLiteral("played"), {}, 0, -1, false,
                          {}, {}, -1.0, -1.0, 1),
            makeCandidate(QStringLiteral("/target-audio"), QStringLiteral("target"), {}, 0, -1, false,
                          {}, {}, -1.0, -1.0, 2),
        };
        std::mt19937_64 rng(4u);
        RadioSession session(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                             30, 1'000'000'000, &rng, TrackScorer::defaultWeights(), embeddings);
        session.notePlayed(resolvePathToTrack("/played-audio"));
        const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
        QCOMPARE(picks.size(), 1);
        QVERIFY(hasComponent(session.reasonComponentsFor(picks.front().path), QStringLiteral("audio")));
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
        return toQObj(session.constraintState());
    };
    const auto componentFor = [](const QJsonObject &state, TrackScorer::Candidate target,
                                 const std::unordered_map<std::string, double> &genreIdf,
                                 const std::unordered_map<std::int64_t, std::vector<float>> &embeddings,
                                 const QString &component) {
        std::mt19937_64 rng(502u);
        RadioSession session({std::move(target)}, {}, genreIdf, {},
                             RadioSession::ContextMode::MovingContext, 30, 1'000'000'000,
                             &rng, TrackScorer::defaultWeights(), embeddings);
        session.restoreConstraintState(fromQObj(state));
        const std::vector<Track> picks = session.nextTracks(1, {}, resolvePathToTrack);
        if (picks.size() != 1) {
            return -1.0;
        }
        return componentValue(session.reasonComponentsFor(picks.front().path), component);
    };

    {
        const std::vector<TrackScorer::Candidate> history{
            makeCandidate(QStringLiteral("/old-genre"), QStringLiteral("old-genre"), {QStringLiteral("old")}),
            makeCandidate(QStringLiteral("/new-genre"), QStringLiteral("new-genre"), {QStringLiteral("new")}),
        };
        const std::unordered_map<std::string, double> idf{{"old", 4.0}, {"new", 4.0}};
        const QJsonObject state = historyState(history, idf, {});
        const double recent = componentFor(
            state, makeCandidate(QStringLiteral("/target-new-genre"), QStringLiteral("target"), {QStringLiteral("new")}),
            idf, {}, QStringLiteral("genre"));
        const double older = componentFor(
            state, makeCandidate(QStringLiteral("/target-old-genre"), QStringLiteral("target"), {QStringLiteral("old")}),
            idf, {}, QStringLiteral("genre"));
        QVERIFY(recent > older + 0.01);
    }

    {
        const std::vector<TrackScorer::Candidate> history{
            makeCandidate(QStringLiteral("/old-year"), QStringLiteral("old-year"), {}, 1980),
            makeCandidate(QStringLiteral("/new-year"), QStringLiteral("new-year"), {}, 2020),
        };
        const QJsonObject state = historyState(history, {}, {});
        const double recent = componentFor(
            state, makeCandidate(QStringLiteral("/target-new-year"), QStringLiteral("target"), {}, 2020),
            {}, {}, QStringLiteral("era"));
        const double older = componentFor(
            state, makeCandidate(QStringLiteral("/target-old-year"), QStringLiteral("target"), {}, 1980),
            {}, {}, QStringLiteral("era"));
        QVERIFY(recent > older + 0.01);
    }

    {
        const std::vector<TrackScorer::Candidate> history{
            makeCandidate(QStringLiteral("/old-tempo"), QStringLiteral("old-tempo"), {}, 0, -1, false,
                          {}, {}, 100.0, 0.5),
            makeCandidate(QStringLiteral("/new-tempo"), QStringLiteral("new-tempo"), {}, 0, -1, false,
                          {}, {}, 130.0, 0.5),
        };
        const QJsonObject state = historyState(history, {}, {});
        const double recent = componentFor(
            state, makeCandidate(QStringLiteral("/target-new-tempo"), QStringLiteral("target"), {}, 0, -1, false,
                                 {}, {}, 130.0, 0.5), {}, {}, QStringLiteral("tempo"));
        const double older = componentFor(
            state, makeCandidate(QStringLiteral("/target-old-tempo"), QStringLiteral("target"), {}, 0, -1, false,
                                 {}, {}, 100.0, 0.5), {}, {}, QStringLiteral("tempo"));
        QVERIFY(recent > older + 0.01);
    }

    {
        const std::vector<TrackScorer::Candidate> history{
            makeCandidate(QStringLiteral("/old-energy"), QStringLiteral("old-energy"), {}, 0, -1, false,
                          {}, {}, 120.0, 0.0),
            makeCandidate(QStringLiteral("/new-energy"), QStringLiteral("new-energy"), {}, 0, -1, false,
                          {}, {}, 120.0, 1.0),
        };
        const QJsonObject state = historyState(history, {}, {});
        const double recent = componentFor(
            state, makeCandidate(QStringLiteral("/target-new-energy"), QStringLiteral("target"), {}, 0, -1, false,
                                 {}, {}, 120.0, 1.0), {}, {}, QStringLiteral("energy"));
        const double older = componentFor(
            state, makeCandidate(QStringLiteral("/target-old-energy"), QStringLiteral("target"), {}, 0, -1, false,
                                 {}, {}, 120.0, 0.0), {}, {}, QStringLiteral("energy"));
        QVERIFY(recent > older + 0.01);
    }

    {
        const std::unordered_map<std::int64_t, std::vector<float>> embeddings{
            {1, {1.0F, 0.0F}},
            {2, {0.0F, 1.0F}},
        };
        const std::vector<TrackScorer::Candidate> history{
            makeCandidate(QStringLiteral("/old-audio"), QStringLiteral("old-audio"), {}, 0, -1, false,
                          {}, {}, -1.0, -1.0, 1),
            makeCandidate(QStringLiteral("/new-audio"), QStringLiteral("new-audio"), {}, 0, -1, false,
                          {}, {}, -1.0, -1.0, 2),
        };
        const QJsonObject state = historyState(history, {}, embeddings);
        const double recent = componentFor(
            state, makeCandidate(QStringLiteral("/target-new-audio"), QStringLiteral("target"), {}, 0, -1, false,
                                 {}, {}, -1.0, -1.0, 2), {}, embeddings, QStringLiteral("audio"));
        const double older = componentFor(
            state, makeCandidate(QStringLiteral("/target-old-audio"), QStringLiteral("target"), {}, 0, -1, false,
                                 {}, {}, -1.0, -1.0, 1), {}, embeddings, QStringLiteral("audio"));
        QVERIFY(recent > older + 0.01);
    }
}

void RadioTest::movingRestoredStateValidatesSnapshots()
{
    const TrackScorer::Candidate live = makeCandidate(
        QStringLiteral("/live"), QStringLiteral("live"), {QStringLiteral("live")}, 2020, 80, true,
        QStringLiteral("live\nalbum"), QStringLiteral("song:live"), 120.0, 0.5, 7);
    std::mt19937_64 rng(503u);
    RadioSession source({live}, {}, {{"live", 2.0}}, {},
                        RadioSession::ContextMode::MovingContext, 30, 1'000'000'000, &rng);
    source.notePlayed(resolvePathToTrack(live.path));
    QJsonObject state = toQObj(source.constraintState());

    const QJsonArray originalCandidates = state.value(QStringLiteral("contextCandidates")).toArray();
    QCOMPARE(originalCandidates.size(), 1);
    const QJsonObject liveRow = originalCandidates.first().toObject();

    QJsonObject malformedLive = liveRow;
    malformedLive.insert(QStringLiteral("contentGroupId"), QStringLiteral("9223372036854775808"));
    malformedLive.insert(QStringLiteral("genresFolded"), QJsonArray{QStringLiteral("corrupt")});
    malformedLive.insert(QStringLiteral("hasUserRating"), 1);

    QJsonObject unreferenced = liveRow;
    unreferenced.insert(QStringLiteral("path"), QStringLiteral("/unreferenced"));
    unreferenced.insert(QStringLiteral("sourcePath"), QStringLiteral("/unreferenced"));
    unreferenced.insert(QStringLiteral("songKey"), QStringLiteral("song:unreferenced"));

    QJsonObject foreign = liveRow;
    foreign.insert(QStringLiteral("path"), QStringLiteral("/foreign"));
    foreign.insert(QStringLiteral("sourcePath"), QStringLiteral("/foreign"));
    foreign.insert(QStringLiteral("songKey"), QStringLiteral("song:foreign"));
    foreign.insert(QStringLiteral("artistFolded"), QStringLiteral("foreign"));
    foreign.insert(QStringLiteral("albumKey"), QStringLiteral("foreign\nalbum"));
    foreign.insert(QStringLiteral("contentGroupId"), QStringLiteral("9223372036854775808"));

    QJsonObject mismatchedAlias = liveRow;
    mismatchedAlias.insert(QStringLiteral("path"), QStringLiteral("/alias"));
    mismatchedAlias.insert(QStringLiteral("sourcePath"), QString::fromStdString(live.path));
    mismatchedAlias.insert(QStringLiteral("songKey"), QStringLiteral("song:mismatch"));

    state.insert(QStringLiteral("confirmedContext"), QJsonArray{
        QJsonObject{{QStringLiteral("path"), QString::fromStdString(live.path)}, {"weight", 1.0}},
        QJsonObject{{"path", "/foreign"}, {"weight", 1.0}},
    });
    state.insert(QStringLiteral("pendingPaths"), QJsonArray{QStringLiteral("/alias")});
    state.insert(QStringLiteral("contextCandidates"), QJsonArray{
        malformedLive, liveRow, unreferenced, foreign, mismatchedAlias,
    });

    RadioSession restored({live}, {}, {{"live", 2.0}}, {},
                          RadioSession::ContextMode::MovingContext, 30, 1'000'000'000);
    restored.restoreConstraintState(fromQObj(state));
    const QJsonObject restoredState = toQObj(restored.constraintState());
    const QJsonArray confirmed = restoredState.value(QStringLiteral("confirmedContext")).toArray();
    QCOMPARE(confirmed.size(), 1);
    QCOMPARE(confirmed.first().toObject().value(QStringLiteral("path")).toString(), live.path);
    QCOMPARE(restoredState.value(QStringLiteral("pendingPaths")).toArray().size(), 0);

    const QJsonArray candidates = restoredState.value(QStringLiteral("contextCandidates")).toArray();
    QCOMPARE(candidates.size(), 1);
    const QJsonObject restoredLive = candidates.first().toObject();
    QCOMPARE(restoredLive.value(QStringLiteral("path")).toString(), live.path);
    QCOMPARE(restoredLive.value(QStringLiteral("contentGroupId")).toString(), QStringLiteral("7"));
    QCOMPARE(restoredLive.value(QStringLiteral("genresFolded")).toArray(),
             QJsonArray{QStringLiteral("live")});
    QCOMPARE(restoredLive.value(QStringLiteral("hasUserRating")).toBool(), true);
}

void RadioTest::movingRestoredHistoryIsBounded()
{
    std::mt19937_64 rng(504u);
    RadioSession session({}, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000, &rng);
    QJsonObject state = toQObj(session.constraintState());
    QJsonArray confirmed;
    QJsonArray candidates;
    for (int i = 0; i < 80; ++i) {
        const QString path = QStringLiteral("/restored-history%1").arg(i);
        confirmed.append(QJsonObject{{QStringLiteral("path"), path}, {"weight", 1.0}});
        candidates.append(QJsonObject{
            {QStringLiteral("path"), path},
            {"contentGroupId", "-1"},
            {QStringLiteral("songKey"), QStringLiteral("path:") + path},
            {QStringLiteral("artistFolded"), QStringLiteral("artist%1").arg(i)},
            {QStringLiteral("albumKey"), QStringLiteral("album%1").arg(i)},
            {QStringLiteral("genresFolded"), QJsonArray{}},
            {"year", 0},
            {"tempoBpm", -1.0},
            {"energy", -1.0},
            {"effectiveRating0To100", -1},
            {QStringLiteral("hasUserRating"), false},
            {QStringLiteral("sourcePath"), path},
        });
    }
    state.insert(QStringLiteral("confirmedContext"), confirmed);
    state.insert(QStringLiteral("contextCandidates"), candidates);

    session.restoreConstraintState(fromQObj(state));
    const QJsonArray restored = toQObj(session.constraintState()).value(QStringLiteral("confirmedContext")).toArray();
    QCOMPARE(restored.size(), 60);
    QCOMPARE(restored.first().toObject().value(QStringLiteral("path")).toString(),
             QStringLiteral("/restored-history20"));
    QCOMPARE(restored.last().toObject().value(QStringLiteral("path")).toString(),
             QStringLiteral("/restored-history79"));
    QCOMPARE(toQObj(session.constraintState()).value(QStringLiteral("contextCandidates")).toArray().size(), 60);
}

void RadioTest::movingRestoredConfirmedRowsFilterBeforeBound()
{
    std::mt19937_64 rng(506u);
    RadioSession session({}, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000, &rng);
    QJsonObject state = toQObj(session.constraintState());
    QJsonArray confirmed;
    QJsonArray candidates;
    for (int i = 0; i < 60; ++i) {
        const QString path = QStringLiteral("/valid-confirmed%1").arg(i);
        confirmed.append(QJsonObject{{QStringLiteral("path"), path}, {"weight", 1.0}});
        candidates.append(QJsonObject{
            {QStringLiteral("path"), path},
            {"contentGroupId", "-1"},
            {QStringLiteral("songKey"), QStringLiteral("song:") + path},
            {QStringLiteral("artistFolded"), QStringLiteral("artist%1").arg(i)},
            {QStringLiteral("albumKey"), QStringLiteral("album%1").arg(i)},
            {QStringLiteral("genresFolded"), QJsonArray{}},
            {"year", 0},
            {"tempoBpm", -1.0},
            {"energy", -1.0},
            {"effectiveRating0To100", -1},
            {QStringLiteral("hasUserRating"), false},
            {QStringLiteral("sourcePath"), path},
        });
    }
    confirmed.append(QJsonObject{{"path", "/missing-confirmed"},
                                 {"weight", 1.0}});
    state.insert(QStringLiteral("confirmedContext"), confirmed);
    state.insert(QStringLiteral("contextCandidates"), candidates);

    session.restoreConstraintState(fromQObj(state));
    const QJsonArray restored = toQObj(session.constraintState()).value(QStringLiteral("confirmedContext")).toArray();
    QCOMPARE(restored.size(), 60);
    QCOMPARE(restored.first().toObject().value(QStringLiteral("path")).toString(),
             QStringLiteral("/valid-confirmed0"));
    QCOMPARE(restored.last().toObject().value(QStringLiteral("path")).toString(),
             QStringLiteral("/valid-confirmed59"));
}

void RadioTest::movingPendingOnlyGhostSnapshotIsRejected()
{
    std::mt19937_64 rng(507u);
    RadioSession session({}, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000, &rng);
    QJsonObject state = toQObj(session.constraintState());
    const QString path = QStringLiteral("/pending-ghost");
    state.insert(QStringLiteral("pendingPaths"), QJsonArray{path});
    state.insert(QStringLiteral("contextCandidates"), QJsonArray{QJsonObject{
        {QStringLiteral("path"), path},
        {"contentGroupId", "-1"},
        {"songKey", "song:pending-ghost"},
        {"artistFolded", "ghost"},
        {"albumKey", "ghost\nalbum"},
        {QStringLiteral("genresFolded"), QJsonArray{}},
        {"year", 0},
        {"tempoBpm", -1.0},
        {"energy", -1.0},
        {"effectiveRating0To100", -1},
        {QStringLiteral("hasUserRating"), false},
        {QStringLiteral("sourcePath"), path},
    }});

    session.restoreConstraintState(fromQObj(state));
    const QJsonObject restored = toQObj(session.constraintState());
    QCOMPARE(restored.value(QStringLiteral("pendingPaths")).toArray().size(), 0);
    QCOMPARE(restored.value(QStringLiteral("confirmedContext")).toArray().size(), 0);
    QCOMPARE(restored.value(QStringLiteral("contextCandidates")).toArray().size(), 0);
}

void RadioTest::movingAliasCollisionRejectsUnrelatedDestination()
{
    const TrackScorer::Candidate source = makeCandidate(
        QStringLiteral("/alias-source"), QStringLiteral("source"), {QStringLiteral("rock")}, 2000,
        -1, false, QStringLiteral("source\nalbum"), QStringLiteral("song:source"));
    const TrackScorer::Candidate destination = makeCandidate(
        QStringLiteral("/alias-destination"), QStringLiteral("destination"), {QStringLiteral("jazz")}, 1990,
        -1, false, QStringLiteral("destination\nalbum"), QStringLiteral("song:destination"));
    std::mt19937_64 rng(508u);
    RadioSession session({source, destination}, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000, &rng);
    QJsonObject state = toQObj(session.constraintState());
    state.insert(QStringLiteral("confirmedContext"), QJsonArray{
        QJsonObject{{QStringLiteral("path"), QString::fromStdString(destination.path)}, {"weight", 1.0}},
    });
    state.insert(QStringLiteral("pendingPaths"), QJsonArray{QString::fromStdString(destination.path)});
    state.insert(QStringLiteral("contextCandidates"), QJsonArray{QJsonObject{
        {QStringLiteral("path"), QString::fromStdString(destination.path)},
        {"contentGroupId", "-1"},
        {QStringLiteral("songKey"), QString::fromStdString(source.songKey)},
        {QStringLiteral("artistFolded"), QString::fromStdString(source.artistFolded)},
        {QStringLiteral("albumKey"), QString::fromStdString(source.albumKey)},
        {QStringLiteral("genresFolded"), QJsonArray{QStringLiteral("rock")}},
        {QStringLiteral("year"), source.year},
        {"tempoBpm", -1.0},
        {"energy", -1.0},
        {"effectiveRating0To100", -1},
        {QStringLiteral("hasUserRating"), false},
        {QStringLiteral("sourcePath"), QString::fromStdString(source.path)},
    }});

    session.restoreConstraintState(fromQObj(state));
    const QJsonObject restored = toQObj(session.constraintState());
    QCOMPARE(restored.value(QStringLiteral("confirmedContext")).toArray().size(), 0);
    QCOMPARE(restored.value(QStringLiteral("pendingPaths")).toArray().size(), 0);
    QCOMPARE(restored.value(QStringLiteral("contextCandidates")).toArray().size(), 0);
}

void RadioTest::movingSinglePermanentVectorPreservesLegacySequence()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 8; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/legacy%1").arg(i),
                                     QStringLiteral("legacy-artist%1").arg(i),
                                     {QStringLiteral("rock")}, 2000));
    }
    const TrackScorer::Candidate seed = makeCandidate(
        QStringLiteral("/legacy-seed"), QStringLiteral("legacy-seed"), {QStringLiteral("rock")}, 2000);
    std::mt19937_64 legacyRng(505u);
    std::mt19937_64 vectorRng(505u);
    RadioSession legacy(pool, {}, {{"rock", 2.0}}, seed,
                        30, 1'000'000'000, &legacyRng);
    RadioSession vector(pool, {}, {{"rock", 2.0}}, {seed},
                        RadioSession::ContextMode::PermanentAnchor, 30, 1'000'000'000,
                        &vectorRng);

    QCOMPARE(trackPaths(legacy.nextTracks(5, {}, resolvePathToTrack)),
             trackPaths(vector.nextTracks(5, {}, resolvePathToTrack)));
    QCOMPARE(legacyRng(), vectorRng());
    const QJsonObject legacyState = toQObj(legacy.constraintState());
    QVERIFY(!legacyState.contains(QStringLiteral("pendingPaths")));
    QVERIFY(!legacyState.contains(QStringLiteral("rngState")));
    QVERIFY(!legacyState.contains(QStringLiteral("confirmedContext")));
}

void RadioTest::movingAnchorsRoundRobinIsReproducible()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 8; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/round%1").arg(i), QStringLiteral("artist%1").arg(i), {}));
    }
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(QStringLiteral("/anchor0"), QStringLiteral("anchor0"), {}),
        makeCandidate(QStringLiteral("/anchor1"), QStringLiteral("anchor1"), {}),
        makeCandidate(QStringLiteral("/anchor2"), QStringLiteral("anchor2"), {}),
    };
    std::mt19937_64 rngA(34u);
    std::mt19937_64 rngB(34u);
    RadioSession first(pool, {}, {}, anchors, RadioSession::ContextMode::MovingContext,
                       30, 1'000'000'000, &rngA);
    RadioSession second(pool, {}, {}, anchors, RadioSession::ContextMode::MovingContext,
                        30, 1'000'000'000, &rngB);

    const std::vector<Track> firstRound = first.nextTracks(3, {}, resolvePathToTrack);
    const QJsonObject firstState = toQObj(first.constraintState());
    const QJsonArray firstOrder = firstState.value(QStringLiteral("anchorRoundOrder")).toArray();
    QCOMPARE(firstRound.size(), 3);
    QCOMPARE(firstOrder.size(), 3);
    QCOMPARE(firstState.value(QStringLiteral("anchorCursor")).toInt(), 3);
    std::unordered_set<std::string> firstIdentities;
    for (const QJsonValue &value : firstOrder) {
        firstIdentities.insert(value.toString().toStdString());
    }
    QCOMPARE(firstIdentities, std::unordered_set<std::string>({"path:/anchor0",
                                              "path:/anchor1",
                                              "path:/anchor2"}));

    const std::vector<Track> secondRound = first.nextTracks(3, {}, resolvePathToTrack);
    const QJsonObject secondState = toQObj(first.constraintState());
    const QJsonArray secondOrder = secondState.value(QStringLiteral("anchorRoundOrder")).toArray();
    QCOMPARE(secondRound.size(), 3);
    QCOMPARE(secondOrder.size(), 3);
    QCOMPARE(secondState.value(QStringLiteral("anchorCursor")).toInt(), 3);
    std::unordered_set<std::string> secondIdentities;
    for (const QJsonValue &value : secondOrder) {
        secondIdentities.insert(value.toString().toStdString());
    }
    QCOMPARE(secondIdentities, std::unordered_set<std::string>({"path:/anchor0",
                                               "path:/anchor1",
                                               "path:/anchor2"}));

    const std::vector<Track> secondFirstRound = second.nextTracks(3, {}, resolvePathToTrack);
    const std::vector<Track> secondSecondRound = second.nextTracks(3, {}, resolvePathToTrack);
    QCOMPARE(trackPaths(firstRound), trackPaths(secondFirstRound));
    QCOMPARE(trackPaths(secondRound), trackPaths(secondSecondRound));
}

void RadioTest::multiAnchorSchedulingAndExclusion()
{
    const TrackScorer::Candidate rockAnchor = makeCandidate(
        QStringLiteral("/anchor-rock"), QStringLiteral("anchor-rock"), {QStringLiteral("rock")}, 2000,
        -1, false, QStringLiteral("anchor-rock\nalbum"), QStringLiteral("song:anchor-rock"));
    const TrackScorer::Candidate jazzAnchor = makeCandidate(
        QStringLiteral("/anchor-jazz"), QStringLiteral("anchor-jazz"), {QStringLiteral("jazz")}, 2000,
        -1, false, QStringLiteral("anchor-jazz\nalbum"), QStringLiteral("song:anchor-jazz"));
    std::vector<TrackScorer::Candidate> pool{rockAnchor, jazzAnchor,
        makeCandidate(QStringLiteral("/anchor-rock-copy"), QStringLiteral("anchor-rock-copy"),
                      {QStringLiteral("rock")}, 2000, -1, false, {}, QString::fromStdString(rockAnchor.songKey)),
        makeCandidate(QStringLiteral("/anchor-jazz-copy"), QStringLiteral("anchor-jazz-copy"),
                      {QStringLiteral("jazz")}, 2000, -1, false, {}, QString::fromStdString(jazzAnchor.songKey))};
    for (int i = 0; i < 7; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/rock-pool%1").arg(i),
                                     QStringLiteral("rock-pool%1").arg(i), {QStringLiteral("rock")}, 2000,
                                     -1, false, QStringLiteral("rock-album%1").arg(i)));
        pool.push_back(makeCandidate(QStringLiteral("/jazz-pool%1").arg(i),
                                     QStringLiteral("jazz-pool%1").arg(i), {QStringLiteral("jazz")}, 2000,
                                     -1, false, QStringLiteral("jazz-album%1").arg(i)));
    }
    const std::vector<TrackScorer::Candidate> anchors{rockAnchor, jazzAnchor};
    const std::unordered_map<std::string, double> genreIdf{{"rock", 4.0},
                                          {"jazz", 4.0}};

    const auto checkMode = [&](RadioSession::ContextMode mode) {
        std::mt19937_64 rng(77u);
        RadioSession session(pool, {}, genreIdf, anchors, mode, 30, 1'000'000'000, &rng);
        const std::vector<Track> picks = session.nextTracks(2, {}, resolvePathToTrack);
        QCOMPARE(picks.size(), 2);
        const QJsonArray order = toQObj(session.constraintState()).value(QStringLiteral("anchorRoundOrder")).toArray();
        QCOMPARE(order.size(), 2);
        for (int i = 0; i < picks.size(); ++i) {
            const QString expectedGenre = order.at(i).toString().contains(QStringLiteral("rock"))
                ? QStringLiteral("rock") : QStringLiteral("jazz");
            QVERIFY(picks.at(i).path.starts_with(QStringLiteral("/%1-pool").arg(expectedGenre).toStdString()));
            QVERIFY(hasComponent(session.reasonComponentsFor(picks.at(i).path), QStringLiteral("genre")));
        }
        QVERIFY(!trackPaths(picks).contains(QStringLiteral("/anchor-rock")));
        QVERIFY(!trackPaths(picks).contains(QStringLiteral("/anchor-jazz")));
        QVERIFY(!trackPaths(picks).contains(QStringLiteral("/anchor-rock-copy")));
        QVERIFY(!trackPaths(picks).contains(QStringLiteral("/anchor-jazz-copy")));
    };

    checkMode(RadioSession::ContextMode::MovingContext);
    checkMode(RadioSession::ContextMode::PermanentAnchor);
}

void RadioTest::movingConstraintStateRoundTrips()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 8; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/state%1").arg(i), QStringLiteral("artist%1").arg(i),
                                     {QStringLiteral("genre%1").arg(i % 2)}));
    }
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(QStringLiteral("/state-anchor0"), QStringLiteral("state-anchor0"),
                      {QStringLiteral("genre0")}),
        makeCandidate(QStringLiteral("/state-anchor1"), QStringLiteral("state-anchor1"),
                      {QStringLiteral("genre1")}),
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
    QCOMPARE(trackPaths(originalPrefix), trackPaths(restoredPrefix));
    original.notePlayed(originalPrefix.front());
    restored.notePlayed(restoredPrefix.front());
    QCOMPARE(trackPaths(original.nextTracks(1, {}, resolvePathToTrack)),
             trackPaths(restored.nextTracks(1, {}, resolvePathToTrack)));
    const QJsonObject state = toQObj(original.constraintState());
    QVERIFY(state.contains(QStringLiteral("generatedPickCount")));
    QVERIFY(state.contains(QStringLiteral("confirmedContext")));
    QVERIFY(state.contains(QStringLiteral("pendingPaths")));
    QVERIFY(state.contains(QStringLiteral("anchorRoundOrder")));
    QVERIFY(state.contains(QStringLiteral("anchorCursor")));

    restored.restoreConstraintState(fromQObj(state));
    const std::vector<Track> originalContinuation = original.nextTracks(3, {}, resolvePathToTrack);
    const std::vector<Track> restoredContinuation = restored.nextTracks(3, {}, resolvePathToTrack);
    QCOMPARE(trackPaths(originalContinuation), trackPaths(restoredContinuation));
    QCOMPARE(QJsonDocument(toQObj(original.constraintState())).toJson(QJsonDocument::Compact),
             QJsonDocument(toQObj(restored.constraintState())).toJson(QJsonDocument::Compact));
}

void RadioTest::movingStateRestoresAliasesAndRngAcrossReorderedAnchors()
{
    std::vector<TrackScorer::Candidate> pool;
    for (int i = 0; i < 12; ++i) {
        pool.push_back(makeCandidate(QStringLiteral("/restore%1").arg(i),
                                     QStringLiteral("restore-artist%1").arg(i), {}, 2000));
    }
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(QStringLiteral("/restore-anchor0"), QStringLiteral("anchor0"), {}),
        makeCandidate(QStringLiteral("/restore-anchor1"), QStringLiteral("anchor1"), {}),
        makeCandidate(QStringLiteral("/restore-anchor2"), QStringLiteral("anchor2"), {}),
    };
    std::mt19937_64 originalRng(88u);
    RadioSession original(pool, {}, {}, anchors, RadioSession::ContextMode::MovingContext,
                          30, 1'000'000'000, &originalRng);
    QCOMPARE(original.nextTracks(1, {}, resolvePathToTrack).size(), 1);
    const QJsonObject state = toQObj(original.constraintState());
    QVERIFY(state.value(QStringLiteral("rngState")).isString());
    QVERIFY(state.value(QStringLiteral("anchorRoundOrder")).toArray().first().isString());

    const std::vector<TrackScorer::Candidate> reordered{anchors.at(2), anchors.at(0), anchors.at(1)};
    std::mt19937_64 restoredRng(999u);
    (void)restoredRng();
    RadioSession restored(pool, {}, {}, reordered, RadioSession::ContextMode::MovingContext,
                          30, 1'000'000'000, &restoredRng);

    const std::vector<Track> originalContinuation = original.nextTracks(4, {}, resolvePathToTrack);
    restored.restoreConstraintState(fromQObj(state));
    const std::vector<Track> restoredContinuation = restored.nextTracks(4, {}, resolvePathToTrack);
    QCOMPARE(trackPaths(restoredContinuation), trackPaths(originalContinuation));
    QCOMPARE(QJsonDocument(toQObj(restored.constraintState())).toJson(QJsonDocument::Compact),
             QJsonDocument(toQObj(original.constraintState())).toJson(QJsonDocument::Compact));
}

void RadioTest::movingUnresolvedAttemptsDoNotRecordState()
{
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/unresolved"), QStringLiteral("unresolved"), {}, 2000),
        makeCandidate(QStringLiteral("/resolved"), QStringLiteral("resolved"), {}, 2000),
    };
    const std::vector<TrackScorer::Candidate> anchors{
        makeCandidate(QStringLiteral("/unresolved-anchor0"), QStringLiteral("anchor0"), {}),
        makeCandidate(QStringLiteral("/unresolved-anchor1"), QStringLiteral("anchor1"), {}),
    };
    std::mt19937_64 rng(90u);
    RadioSession session(pool, {}, {}, anchors, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000, &rng);
    QStringList attempts;
    const std::vector<Track> picks = session.nextTracks(1, {}, [&](const std::string &path) {
        attempts.push_back(QString::fromStdString(path));
        return attempts.size() == 1 ? Track{} : resolvePathToTrack(path);
    });

    QCOMPARE(attempts.size(), 2);
    QCOMPARE(picks.size(), 1);
    QVERIFY(attempts.first() != picks.front().path);
    const QJsonObject state = toQObj(session.constraintState());
    QCOMPARE(state.value(QStringLiteral("generatedPickCount")).toInt(), 1);
    QCOMPARE(state.value(QStringLiteral("pendingPaths")).toArray().size(), 1);
    QCOMPARE(state.value(QStringLiteral("confirmedContext")).toArray().size(), 0);
    QCOMPARE(state.value(QStringLiteral("anchorCursor")).toInt(), 1);
    QVERIFY(!state.value(QStringLiteral("usedPaths")).toArray().contains(QJsonValue(attempts.first())));
    QVERIFY(session.reasonFor(attempts.first().toStdString()).empty());
    QVERIFY(!session.reasonFor(picks.front().path).empty());

    std::vector<TrackScorer::Candidate> sameAlbum;
    for (int i = 0; i < 4; ++i) {
        sameAlbum.push_back(makeCandidate(QStringLiteral("/same-album%1").arg(i),
                                          QStringLiteral("same-album-artist%1").arg(i), {}, 2000,
                                          -1, false, QStringLiteral("same-album")));
    }
    std::mt19937_64 albumRng(91u);
    RadioSession albumSession(sameAlbum, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                              30, 1'000'000'000, &albumRng);
    int albumAttempts = 0;
    const std::vector<Track> albumPicks = albumSession.nextTracks(1, {}, [&](const std::string &path) {
        ++albumAttempts;
        return albumAttempts <= 3 ? Track{} : resolvePathToTrack(path);
    });
    QCOMPARE(albumAttempts, 4);
    QCOMPARE(albumPicks.size(), 1);
    QCOMPARE(toQObj(albumSession.constraintState()).value(QStringLiteral("albumGroupCounts"))
                 .toObject().value(QStringLiteral("same-album")).toInt(), 1);
}

void RadioTest::movingAliasRewritesPendingIdentity()
{
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/worker"), QStringLiteral("worker"), {QStringLiteral("rock")}),
    };
    RadioSession session(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                         30, 1'000'000'000);
    const std::vector<Track> picks = session.nextTracks(1, {}, [](const std::string &path) {
        return resolvePathToTrack(path);
    });
    QCOMPARE(picks.size(), 1);
    const QJsonArray pending = toQObj(session.constraintState()).value(QStringLiteral("pendingPaths")).toArray();
    QCOMPARE(pending.size(), 1);
    QCOMPARE(pending.first().toString(), QStringLiteral("/worker"));

    session.aliasResolvedPath("/worker", "/resolved");
    const QJsonObject aliased = toQObj(session.constraintState());
    const QJsonArray aliasedPending = aliased.value(QStringLiteral("pendingPaths")).toArray();
    QCOMPARE(aliasedPending.size(), 1);
    QCOMPARE(aliasedPending.first().toString(), QStringLiteral("/resolved"));
    const QJsonArray contextCandidates = aliased.value(QStringLiteral("contextCandidates")).toArray();
    QCOMPARE(contextCandidates.size(), 1);
    QCOMPARE(contextCandidates.first().toObject().value(QStringLiteral("sourcePath")).toString(),
             QStringLiteral("/worker"));

    RadioSession fresh(pool, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                       30, 1'000'000'000);
    fresh.restoreConstraintState(fromQObj(aliased));
    QCOMPARE(toQObj(fresh.constraintState()).value(QStringLiteral("pendingPaths")).toArray().size(), 1);
    fresh.notePlayed(resolvePathToTrack("/resolved"));
    const QJsonArray confirmed = toQObj(fresh.constraintState()).value(QStringLiteral("confirmedContext")).toArray();
    QCOMPARE(confirmed.size(), 1);
    QCOMPARE(confirmed.first().toObject().value(QStringLiteral("path")).toString(), QStringLiteral("/resolved"));

    QJsonObject corruptedAlias = aliased;
    QJsonObject aliasRow = corruptedAlias.value(QStringLiteral("contextCandidates")).toArray().first().toObject();
    aliasRow.insert(QStringLiteral("genresFolded"), QJsonArray{QStringLiteral("jazz")});
    aliasRow.insert(QStringLiteral("year"), 1900);
    aliasRow.insert(QStringLiteral("tempoBpm"), 60.0);
    aliasRow.insert(QStringLiteral("energy"), 0.1);
    corruptedAlias.insert(QStringLiteral("contextCandidates"), QJsonArray{aliasRow});

    const TrackScorer::Candidate targetRock = makeCandidate(
        QStringLiteral("/target-rock"), QStringLiteral("target-rock"), {QStringLiteral("rock")});
    const TrackScorer::Candidate targetJazz = makeCandidate(
        QStringLiteral("/target-jazz"), QStringLiteral("target-jazz"), {QStringLiteral("jazz")});
    std::mt19937_64 scoringRng(92u);
    RadioSession scoring({pool.front(), targetRock, targetJazz}, {},
                         {{"rock", 4.0}, {"jazz", 4.0}}, {},
                         RadioSession::ContextMode::MovingContext, 30, 1'000'000'000, &scoringRng);
    scoring.restoreConstraintState(fromQObj(corruptedAlias));
    const QJsonObject restoredAlias = toQObj(scoring.constraintState()).value(QStringLiteral("contextCandidates"))
                                          .toArray().first().toObject();
    QCOMPARE(restoredAlias.value(QStringLiteral("genresFolded")).toArray(),
             QJsonArray{QStringLiteral("rock")});
    scoring.notePlayed(resolvePathToTrack("/resolved"));
    const std::vector<Track> scoringPick = scoring.nextTracks(
        1, std::unordered_set<std::string>{"/target-jazz"}, resolvePathToTrack);
    QCOMPARE(scoringPick.size(), 1);
    QVERIFY(hasComponent(scoring.reasonComponentsFor(scoringPick.front().path), QStringLiteral("genre")));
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

    const QJsonObject state = toQObj(session.constraintState());
    QCOMPARE(state.value(QStringLiteral("confirmedContext")).toArray().size(), 1);
    const QJsonArray candidates = state.value(QStringLiteral("contextCandidates")).toArray();
    QCOMPARE(candidates.size(), 1);
    const QJsonObject candidate = candidates.first().toObject();
    QCOMPARE(candidate.value(QStringLiteral("path")).toString(), foreign.path);
    QCOMPARE(candidate.value(QStringLiteral("artistFolded")).toString(), QStringLiteral("foreign artist"));
    QCOMPARE(candidate.value(QStringLiteral("year")).toInt(), 1999);
    QCOMPARE(candidate.value(QStringLiteral("songKey")).toString(),
             QStringLiteral("mbid:foreign-recording"));

    RadioSession restored({}, {}, {}, {}, RadioSession::ContextMode::MovingContext,
                          30, 1'000'000'000);
    restored.restoreConstraintState(fromQObj(state));
    const QJsonObject restoredState = toQObj(restored.constraintState());
    QCOMPARE(restoredState.value(QStringLiteral("confirmedContext")).toArray().size(), 1);
    QCOMPARE(restoredState.value(QStringLiteral("confirmedContext")).toArray().first()
                 .toObject().value(QStringLiteral("path")).toString(), foreign.path);
}

void RadioTest::isEarlySkipUsesHalfDurationCappedAtFourMinutes()
{
    // Half-duration rule for a short track (mirrors the ListenHistoryStore /
    // ListenTracker examples: a 4-minute track's threshold is 120 s).
    QVERIFY(RadioSession::isEarlySkip(30000, 240000));
    QVERIFY(!RadioSession::isEarlySkip(200000, 240000));

    // The 4-minute cap kicks in for a long track (here ~16.7 min): half the
    // duration would be 500 s, but the threshold caps at 240 s.
    QVERIFY(RadioSession::isEarlySkip(200000, 1000000));
    QVERIFY(!RadioSession::isEarlySkip(250000, 1000000));

    // Unknown duration (<= 0) falls back to the 4-minute cap outright.
    QVERIFY(RadioSession::isEarlySkip(200000, 0));
    QVERIFY(!RadioSession::isEarlySkip(250000, 0));
}

void RadioTest::anchorlessSessionDriftsFromPlayedContext()
{
    const auto buildPool = []() {
        return std::vector<TrackScorer::Candidate>{
            makeCandidate(QStringLiteral("/feed"), QStringLiteral("feed"), {QStringLiteral("rock")}, 2000),
            makeCandidate(QStringLiteral("/rock"), QStringLiteral("rock"), {QStringLiteral("rock")}, 2000),
        };
    };
    const std::unordered_map<std::string, double> genreIdf{{"rock", 2.0}};

    std::mt19937_64 rngA(44u);
    RadioSession noContext(buildPool(), {}, genreIdf, 30, 1'000'000'000, &rngA);
    const std::vector<Track> before = noContext.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(before.size(), 1);
    QVERIFY2(!(noContext.reasonFor(before.front().path).find("genre") != std::string::npos),
             "anchorless session had genre context before notePlayed");

    std::mt19937_64 rngB(44u);
    RadioSession drifted(buildPool(), {}, genreIdf, 30, 1'000'000'000, &rngB);
    drifted.notePlayed(resolvePathToTrack("/feed"));
    const std::vector<Track> after = drifted.nextTracks(1, {}, resolvePathToTrack);
    QCOMPARE(after.size(), 1);
    QCOMPARE(after.front().path, std::string("/rock"));
    QVERIFY2((drifted.reasonFor(after.front().path).find("genre") != std::string::npos),
             "anchorless session did not use notePlayed genre context");
}

void RadioTest::syntheticArtistSeedThrottlesSeedArtistAndIsNotPickable()
{
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/same"), QStringLiteral("seed artist"), {QStringLiteral("rock")}, 2000, 100, true),
        makeCandidate(QStringLiteral("/other"), QStringLiteral("other artist"), {QStringLiteral("rock")}, 2000, 60, true),
    };
    TrackScorer::Candidate seed = ArtistRadio::syntheticSeedCandidate(
        "Seed Artist", {"rock"}, 2000);
    std::mt19937_64 rng(7u);
    RadioSession session(pool, {}, {{"rock", 2.0}}, seed, 30, 1'000'000'000, &rng);

    const std::vector<Track> picks = session.nextTracks(2, {}, resolvePathToTrack);
    QCOMPARE(picks.size(), 1);
    QCOMPARE(picks.front().path, std::string("/other"));
    for (const Track &pick : picks) {
        QVERIFY(!pick.path.empty());
    }
}

void RadioTest::foreignNotePlayedEntersRollingConstraints()
{
    const std::string foreignSongKey = FoldKey::songKey("foreign-rec", "Foreign",
                                                    "Manual Song");
    const std::string foreignAlbum = FoldKey::albumKey("Foreign", "Manual Album");
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/manual-foreign"), QStringLiteral("foreign"),
                      {QStringLiteral("rock")}, 2000, 100, true,
                      QString::fromStdString(foreignAlbum), QString::fromStdString(foreignSongKey)),
        makeCandidate(QStringLiteral("/same-artist"), QStringLiteral("foreign"),
                      {QStringLiteral("rock")}, 2000, 100, true,
                      QStringLiteral("same-artist\nalbum"), QStringLiteral("song:same-artist")),
        makeCandidate(QStringLiteral("/same-song"), QStringLiteral("other"),
                      {QStringLiteral("rock")}, 2000, 100, true,
                      QStringLiteral("same-song\nalbum"), QString::fromStdString(foreignSongKey)),
        makeCandidate(QStringLiteral("/same-album"), QStringLiteral("album-a"),
                      {QStringLiteral("rock")}, 2000, 100, true,
                      QString::fromStdString(foreignAlbum), QStringLiteral("song:album-a")),
        makeCandidate(QStringLiteral("/same-album-2"), QStringLiteral("album-b"),
                      {QStringLiteral("rock")}, 2000, 100, true,
                      QString::fromStdString(foreignAlbum), QStringLiteral("song:album-b")),
        makeCandidate(QStringLiteral("/same-album-3"), QStringLiteral("album-c"),
                      {QStringLiteral("rock")}, 2000, 100, true,
                      QString::fromStdString(foreignAlbum), QStringLiteral("song:album-c")),
        makeCandidate(QStringLiteral("/rock-target"), QStringLiteral("target"),
                      {QStringLiteral("rock")}, 2000, 100, true,
                      QStringLiteral("target\nalbum"), QStringLiteral("song:target")),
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

    QVERIFY(!pickedPaths.contains("/same-artist"));
    QVERIFY(!pickedPaths.contains("/same-song"));
    int sameAlbumPicks = 0;
    for (const std::string &path : {std::string("/same-album"), std::string("/same-album-2"),
                                   std::string("/same-album-3")}) {
        if (pickedPaths.contains(path)) {
            ++sameAlbumPicks;
        }
    }
    QCOMPARE(sameAlbumPicks, 1);
    QVERIFY(pickedPaths.contains("/rock-target"));
    QVERIFY2((session.reasonFor("/rock-target").find("genre") != std::string::npos),
             "foreign notePlayed track did not enter the rolling genre context");
}

void RadioTest::constraintStateRoundTripPreservesSequencing()
{
    const QString usedSongKey = QStringLiteral("song:already-used");
    const QString cappedAlbum = QStringLiteral("album:already-capped");
    std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/used-a"), QStringLiteral("used-a"), {}, 0, -1, false,
                      QStringLiteral("album:used-a"), usedSongKey),
        makeCandidate(QStringLiteral("/used-b"), QStringLiteral("used-b"), {}, 0, -1, false,
                      QStringLiteral("album:used-b"), usedSongKey),
        makeCandidate(QStringLiteral("/album-a"), QStringLiteral("album-a"), {}, 0, -1, false,
                      cappedAlbum, QStringLiteral("song:album-a")),
        makeCandidate(QStringLiteral("/album-b"), QStringLiteral("album-b"), {}, 0, -1, false,
                      cappedAlbum, QStringLiteral("song:album-b")),
        makeCandidate(QStringLiteral("/album-c"), QStringLiteral("album-c"), {}, 0, -1, false,
                      cappedAlbum, QStringLiteral("song:album-c")),
        makeCandidate(QStringLiteral("/recent-feed"), QStringLiteral("recent"), {}, 0, -1, false,
                      QStringLiteral("album:recent-feed"), QStringLiteral("song:recent-feed")),
        makeCandidate(QStringLiteral("/recent-c"), QStringLiteral("recent"), {}, 0, -1, false,
                      QStringLiteral("album:recent-c"), QStringLiteral("song:recent-c")),
        makeCandidate(QStringLiteral("/allowed"), QStringLiteral("allowed"), {}, 0, -1, false,
                      QStringLiteral("album:allowed"), QStringLiteral("song:allowed")),
    };

    RadioSession original(pool, {}, {}, 30, 1'000'000'000);
    original.notePlayed(playedTrack(QStringLiteral("/used-a"), QStringLiteral("Used A")));
    original.notePlayed(playedTrack(QStringLiteral("/album-a"), QStringLiteral("Album A")));
    original.notePlayed(playedTrack(QStringLiteral("/album-b"), QStringLiteral("Album B")));
    original.notePlayed(playedTrack(QStringLiteral("/recent-feed"), QStringLiteral("Recent")));

    RadioSession restored(pool, {}, {}, 30, 1'000'000'000);
    restored.restoreConstraintState(original.constraintState());
    const std::vector<Track> picks = restored.nextTracks(10, {}, resolvePathToTrack);

    std::unordered_set<std::string> pickedPaths;
    for (const Track &track : picks) {
        pickedPaths.insert(track.path);
    }
    QVERIFY(pickedPaths.contains("/allowed"));
    QVERIFY(!pickedPaths.contains("/used-b"));
    QVERIFY(!pickedPaths.contains("/album-c"));
    QVERIFY(!pickedPaths.contains("/recent-c"));
}

void RadioTest::artistConstraintStateMetadataRoundTrips()
{
    RadioSession session({}, {}, {}, ArtistRadio::syntheticSeedCandidate("The Artist", {"rock"}, 1999),
                         30, 1'000'000'000);

    QJsonObject root = toQObj(session.constraintState());
    root.insert(QStringLiteral("active"), true);
    root.insert(QStringLiteral("kind"), QStringLiteral("artist"));
    root.insert(QStringLiteral("artistName"), QStringLiteral("The Artist"));
    root.insert(QStringLiteral("exploration"), 30);

    const QJsonObject restored = QJsonDocument(root).object();
    QCOMPARE(restored.value(QStringLiteral("kind")).toString(), QStringLiteral("artist"));
    QCOMPARE(restored.value(QStringLiteral("artistName")).toString(), QStringLiteral("The Artist"));
    QVERIFY(restored.value(QStringLiteral("seedPath")).toString().isEmpty());
}

// ---- Database + ListenHistoryStore -----------------------------------------

namespace {

Track makeDbTrack(const QTemporaryDir &dir, const QString &filename, const QStringList &genres,
                  const QString &originalDate, const QString &recordingId = {},
                  const QString &releaseGroupId = {},
                  const QStringList &mediaTags = QStringList())
{
    Track track;
    track.path = dir.filePath(QStringLiteral("Artist/Album/%1").arg(filename)).toStdString();
    track.parentDir = dir.filePath(QStringLiteral("Artist/Album")).toStdString();
    track.filename = filename.toStdString();
    track.title = filename.toStdString();
    track.artistName = "Artist";
    track.albumArtistName = "Album Artist";
    track.albumTitle = "Album";
    track.originalDate = originalDate.toStdString();
    track.musicBrainz.recordingId = recordingId.toStdString();
    track.musicBrainz.releaseGroupId = releaseGroupId.toStdString();
    track.fileSize = 10;
    track.fileMtime = 20;
    // A scanned track always has a length; radio candidacy now depends on it.
    track.durationMs = 210'000;
    if (!genres.empty() || !mediaTags.isEmpty()) {
        MetadataBlob::FullMetadata meta;
        if (!genres.empty()) {
            std::vector<std::string> gs;
            for (const QString &g : genres) gs.push_back(g.toStdString());
            meta.tags.emplace("GENRE", std::move(gs));
        }
        if (!mediaTags.isEmpty()) {
            std::vector<std::string> ms;
            for (const QString &m : mediaTags) ms.push_back(m.toStdString());
            meta.tags.emplace("MEDIA", std::move(ms));
        }
        const MetadataBlob::Encoded encoded = MetadataBlob::encode(meta);
        track.fullMetadataBlob = encoded.data;
        track.fullMetadataRawSize = encoded.rawSize;
    }
    return track;
}

struct FeatureNeighborRow {
    qint64 contentGroupId = -1;
    qint64 neighborGroupId = -1;
    int rank = 0;
    double cosine = 0.0;
};

struct FeatureScalarRow {
    double tempoBpm = -1.0;
    double energy = -1.0;
};

bool execFeatureFixtureSql(muzaiten::native::SqliteDb &db, std::string_view sql, QString *error)
{
    if (auto res = db.exec(sql); res.has_value()) {
        return true;
    } else if (error != nullptr) {
        *error = SqlUtil::fromUtf8(res.error()) + QStringLiteral(": ") + SqlUtil::fromUtf8(sql);
    }
    return false;
}

QString createRadioFeatureFixture(const QTemporaryDir &dir,
                                  const std::unordered_map<std::string, std::int64_t> &contentGroups,
                                  QString *error,
                                  const QList<FeatureNeighborRow> &neighbors = {},
                                  QHash<qint64, FeatureScalarRow> scalars = {})
{
    const QString path = dir.filePath(QStringLiteral("features.sqlite"));
    auto opened = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path));
    if (!opened) {
        if (error != nullptr) *error = SqlUtil::fromUtf8(opened.error());
        return QString();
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
    if (!neighbors.isEmpty()) {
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

    QSet<qint64> insertedGroups;
    if (ok) {
        auto group = fixture.prepare("INSERT INTO content_groups(id) VALUES(?)");
        if (!group) {
            if (error != nullptr) *error = SqlUtil::fromUtf8(group.error());
            ok = false;
        } else {
            for (const auto &[k, v] : contentGroups) {
                Q_UNUSED(k);
                if (v < 0 || insertedGroups.contains(v)) continue;
                group->resetAndClear();
                group->bind(1, v);
                if (auto res = group->exec(); !res) {
                    if (error != nullptr) *error = SqlUtil::fromUtf8(res.error());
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
            if (error != nullptr) *error = SqlUtil::fromUtf8(insert.error());
            ok = false;
        } else {
            const QByteArray fp = QByteArray::fromHex("01020304");
            for (const auto &[k, v] : contentGroups) {
                insert->resetAndClear();
                SqlUtil::bindText(*insert, 1, k);
                SqlUtil::bindText(*insert, 2, QStringLiteral("hash-%1").arg(v));
                SqlUtil::bindBlob(*insert, 3, fp);
                if (v >= 0) insert->bind(4, v);
                else insert->bindNull(4);
                if (auto res = insert->exec(); !res) {
                    if (error != nullptr) *error = SqlUtil::fromUtf8(res.error());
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
            if (error != nullptr) *error = SqlUtil::fromUtf8(insert.error());
            ok = false;
        } else {
            for (auto it = scalars.cbegin(); it != scalars.cend(); ++it) {
                insert->resetAndClear();
                insert->bind(1, it.key());
                if (it.value().tempoBpm > 0.0) insert->bind(2, it.value().tempoBpm);
                else insert->bindNull(2);
                if (it.value().energy >= 0.0) insert->bind(3, it.value().energy);
                else insert->bindNull(3);
                insert->bind(4, std::string_view(Dsp::kDspVersion));
                if (auto res = insert->exec(); !res) {
                    if (error != nullptr) *error = SqlUtil::fromUtf8(res.error());
                    ok = false;
                    break;
                }
            }
        }
    }

    if (ok && !neighbors.isEmpty()) {
        auto insert = fixture.prepare(
            "INSERT INTO track_neighbors(content_group_id, neighbor_group_id, rank, cosine) "
            "VALUES(?, ?, ?, ?)");
        if (!insert) {
            if (error != nullptr) *error = SqlUtil::fromUtf8(insert.error());
            ok = false;
        } else {
            for (const FeatureNeighborRow &neighbor : neighbors) {
                insert->resetAndClear();
                insert->bind(1, neighbor.contentGroupId);
                insert->bind(2, neighbor.neighborGroupId);
                insert->bind(3, neighbor.rank);
                insert->bind(4, neighbor.cosine);
                if (auto res = insert->exec(); !res) {
                    if (error != nullptr) *error = SqlUtil::fromUtf8(res.error());
                    ok = false;
                    break;
                }
            }
        }
    }

    return ok ? path : QString();
}

std::unordered_map<std::string, std::string> resolvedSongKeysFromFixture(Database &db, FeatureStore &features)
{
    const auto rows = db.trackMatchRows();
    std::vector<std::string> paths;
    paths.reserve(rows.size());
    for (const auto &[path, artist, title, recordingMbid] : rows) {
        Q_UNUSED(artist);
        Q_UNUSED(title);
        Q_UNUSED(recordingMbid);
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
        if (QString::fromStdString(key).compare(QStringLiteral("MEDIA"), Qt::CaseInsensitive) == 0) {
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
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Database db((QStringLiteral("radio-cand-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))).toStdString());
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

    const Track rockPop = makeDbTrack(dir, QStringLiteral("01.flac"),
                                      {"Rock", "Pop"},
                                      QStringLiteral("2004-05-06"), QStringLiteral("recording-1"),
                                      QStringLiteral("release-group-1"));
    const Track jazz = makeDbTrack(dir, QStringLiteral("02.flac"), {QStringLiteral("Jazz")},
                                   QStringLiteral("1999"));
    const Track noGenre = makeDbTrack(dir, QStringLiteral("03.flac"), {}, QStringLiteral("2010-01-01"));
    QVERIFY2(db.upsertTrack(rockPop), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(jazz), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(noGenre), db.lastError().c_str());
    QVERIFY(db.setUserTrackRating(rockPop.path, 80));

    const std::vector<RadioCandidateRow> rockRows =
        db.radioCandidates({GenreTags::folded("Rock")});
    QCOMPARE(rockRows.size(), std::size_t(1));
    QCOMPARE(rockRows.front().path, rockPop.path);
    QCOMPARE(rockRows.front().title, rockPop.title);
    QCOMPARE(rockRows.front().mbRecordingId, std::string("recording-1"));
    QCOMPARE(rockRows.front().releaseGroupId, std::string("release-group-1"));
    QCOMPARE(rockRows.front().year, 2004);
    QVERIFY(rockRows.front().hasUserRating);
    QCOMPARE(rockRows.front().effectiveRating0To100, 80);
    // The row carries the track's FULL folded genre set, not just the match.
    QVERIFY(vecContains(rockRows.front().genresFolded, GenreTags::folded("Rock")));
    QVERIFY(vecContains(rockRows.front().genresFolded, GenreTags::folded("Pop")));

    // A genre nobody has returns nothing.
    QVERIFY(db.radioCandidates({GenreTags::folded("Techno")}).empty());

    // Fallback samples every scanned track regardless of genre.
    const std::vector<RadioCandidateRow> fallback = db.radioFallbackCandidates();
    QCOMPARE(fallback.size(), 3);
}

void RadioTest::unplayableTracksAreNeverRadioCandidates()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Database db((QStringLiteral("radio-unplayable-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))).toStdString());
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

    const Track good = makeDbTrack(dir, QStringLiteral("01.flac"), {QStringLiteral("Rock")},
                                   QStringLiteral("2004"));

    // TagLib could not open it: the row exists and is visible, but nothing
    // should offer it up to be played.
    Track broken = makeDbTrack(dir, QStringLiteral("02.flac"), {QStringLiteral("Rock")},
                               QStringLiteral("2004"));
    broken.scanError = "TagLib could not open file";

    // Audio whose length TagLib could not work out, which is what a valid FLAC
    // stream in an Ogg container looks like. It is playable and must be kept:
    // an unknown length is not evidence of anything.
    Track lengthless = makeDbTrack(dir, QStringLiteral("03.flac"), {QStringLiteral("Rock")},
                                   QStringLiteral("2004"));
    lengthless.durationMs = 0;

    QVERIFY2(db.upsertTrack(good), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(broken), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(lengthless), db.lastError().c_str());

    const auto paths = [](const std::vector<RadioCandidateRow> &rows) {
        QStringList out;
        for (const RadioCandidateRow &row : rows) {
            out.push_back(QString::fromStdString(row.path));
        }
        out.sort();
        return out;
    };
    QStringList kept{QString::fromStdString(good.path), QString::fromStdString(lengthless.path)};
    kept.sort();

    QCOMPARE(paths(db.radioCandidates({GenreTags::folded("Rock")})), kept);
    QCOMPARE(paths(db.radioFallbackCandidates()), kept);

    // Neighbour augmentation resolves specific paths and must apply the same
    // rule, or an unplayable copy re-enters through that door.
    QCOMPARE(paths(db.radioCandidatesForPaths({good.path, broken.path, lengthless.path})), kept);

    // Library shuffle is automatic selection too: the user did not ask for that
    // particular track, so handing them one that cannot play is the same defect
    // arriving by another door. Playing it deliberately from the library still
    // works; only the automatic pickers refuse it.
    QStringList shuffledPaths;
    for (const Track &track : db.randomTracks(10)) {
        shuffledPaths.push_back(QString::fromStdString(track.path));
    }
    shuffledPaths.sort();
    QCOMPARE(shuffledPaths, kept);
}

void RadioTest::neighborCandidateRowsAugmentTagPoorPoolAndRespectFlags()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Database db((QStringLiteral("radio-neighbor-pool-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))).toStdString());
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

    const Track seed = makeDbTrack(dir, QStringLiteral("seed.flac"), {QStringLiteral("Rock")},
                                   QStringLiteral("2004"));
    const Track sameGenre = makeDbTrack(dir, QStringLiteral("same.flac"), {QStringLiteral("Rock")},
                                        QStringLiteral("2005"));
    const Track tagPoorNeighbor = makeDbTrack(dir, QStringLiteral("neighbor.flac"), {},
                                              QStringLiteral("2006"));
    QVERIFY2(db.upsertTrack(seed), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(sameGenre), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(tagPoorNeighbor), db.lastError().c_str());

    QString featureError;
    const QString featuresPath = createRadioFeatureFixture(dir, {
                                                               {seed.path, 100},
                                                               {sameGenre.path, 101},
                                                               {tagPoorNeighbor.path, 200},
                                                           },
                                                           &featureError,
                                                           {{100, 200, 1, 0.95}});
    QVERIFY2(!featuresPath.isEmpty(), qPrintable(featureError));
    FeatureStore features(featuresPath.toStdString());
    QVERIFY(features.isOpen());

    const std::unordered_map<std::string, std::string> resolvedSongKeys = resolvedSongKeysFromFixture(db, features);
    std::vector<TrackScorer::Candidate> pool;
    for (const RadioCandidateRow &row : db.radioCandidates({GenreTags::folded("Rock")})) {
        pool.push_back(candidateFromFixtureRow(row, resolvedSongKeys));
    }
    QVERIFY(containsCandidatePath(pool, seed.path));
    QVERIFY(containsCandidatePath(pool, sameGenre.path));
    QVERIFY(!containsCandidatePath(pool, tagPoorNeighbor.path));

    std::vector<std::string> neighborPaths;
    const std::int64_t seedGroup = features.contentGroupForPath(seed.path);
    const std::vector<std::pair<std::int64_t, double>> neighbors = features.neighborsOfGroup(seedGroup, 200);
    QCOMPARE(neighbors.size(), std::size_t(1));
    const std::vector<std::string> groupPaths = features.pathsInGroup(neighbors.front().first);
    QCOMPARE(groupPaths.size(), std::size_t(1));
    neighborPaths.push_back(groupPaths.front());

    for (const RadioCandidateRow &row : db.radioCandidatesForPaths(neighborPaths)) {
        pool.push_back(candidateFromFixtureRow(row, resolvedSongKeys));
    }
    QVERIFY(containsCandidatePath(pool, tagPoorNeighbor.path));

    QVERIFY2(db.setTrackFlag(tagPoorNeighbor.path, Database::TrackFlag::NeverRadio, true),
             db.lastError().c_str());
    const std::vector<TrackScorer::Candidate> filtered = RadioFilters::excludeFlaggedCandidates(
        pool, db.flaggedPaths(Database::TrackFlag::NeverRadio));
    QVERIFY(!containsCandidatePath(filtered, tagPoorNeighbor.path));
}

void RadioTest::featureStoreV3ScalarsFeedTempoEnergyScoring()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Database db((QStringLiteral("radio-v3-scalars-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))).toStdString());
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

    const Track seed = makeDbTrack(dir, QStringLiteral("seed.flac"), {QStringLiteral("Rock")},
                                   QStringLiteral("2004"));
    const Track candidateTrack = makeDbTrack(dir, QStringLiteral("candidate.flac"), {QStringLiteral("Rock")},
                                             QStringLiteral("2004"));
    QVERIFY2(db.upsertTrack(seed), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(candidateTrack), db.lastError().c_str());

    QString featureError;
    const QString featuresPath = createRadioFeatureFixture(dir, {
                                                               {seed.path, 10},
                                                               {candidateTrack.path, 11},
                                                           },
                                                           &featureError,
                                                           {},
                                                           {
                                                               {10, {120.0, 0.6}},
                                                               {11, {120.0, 0.6}},
                                                           });
    QVERIFY2(!featuresPath.isEmpty(), qPrintable(featureError));
    FeatureStore features(featuresPath.toStdString());
    QVERIFY(features.isOpen());
    QCOMPARE(features.schemaVersion(), 3);

    const std::unordered_map<std::string, std::int64_t> groups = features.contentGroupsForPaths({seed.path, candidateTrack.path});
    const std::unordered_map<std::int64_t, FeatureStore::Scalars> scalars = features.scalarsForGroups({10, 11});

    TrackScorer::Candidate candidate = makeCandidate(candidateTrack.path,
                                                     QString::fromStdString(FoldKey::fold(candidateTrack.artistName)),
                                                     {QString::fromStdString(GenreTags::folded("Rock"))},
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
    QVERIFY(qFuzzyCompare(componentValue(scored, QStringLiteral("tempo")), 0.4));
    QVERIFY(qFuzzyCompare(componentValue(scored, QStringLiteral("energy")), 0.6));
}

void RadioTest::genreAliasesExpandCandidatesAndMergeCounts()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Database db((QStringLiteral("genre-alias-radio-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))).toStdString());
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

    const Track canonical = makeDbTrack(dir, QStringLiteral("01.flac"), {QStringLiteral("Classical")},
                                        QStringLiteral("2004-05-06"));
    const Track portuguese = makeDbTrack(dir, QStringLiteral("02.flac"), {QString::fromUtf8("Clássica")},
                                         QStringLiteral("1999"));
    QVERIFY2(db.upsertTrack(canonical), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(portuguese), db.lastError().c_str());

    const std::vector<RadioCandidateRow> rows = db.radioCandidates({"classical"});
    QCOMPARE(rows.size(), std::size_t(2));
    QVERIFY(containsCandidatePath(std::vector<TrackScorer::Candidate>{
                                      makeCandidate(rows.at(0).path, QStringLiteral("artist"), {}),
                                      makeCandidate(rows.at(1).path, QStringLiteral("artist"), {}),
                                  },
                                  portuguese.path));

    int taggedTrackTotal = 0;
    const std::unordered_map<std::string, int> rawCounts = db.genreTrackCounts(&taggedTrackTotal);
    const std::unordered_map<std::string, std::string> aliases = db.genreAliases();
    QHash<QString, int> canonicalCounts;
    for (const auto &[k, v] : rawCounts) {
        canonicalCounts[QString::fromStdString(GenreTags::canonical(k, aliases))] += v;
    }
    QCOMPARE(canonicalCounts.value(QStringLiteral("classical")), 2);
    QCOMPARE(taggedTrackTotal, 2);
}

void RadioTest::radioWeightProfilesRoundTrip()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Database db((QStringLiteral("radio-weight-profiles-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))).toStdString());
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

    TrackScorer::Weights weights = TrackScorer::defaultWeights();
    weights.genreWeight = 2.25;
    weights.ratingWeight = 0.75;
    const std::string balanced = TrackScorer::weightsToJson(weights);
    QVERIFY2(db.saveRadioWeightProfile("balanced", balanced), db.lastError().c_str());
    QCOMPARE(db.radioWeightProfile("balanced"), balanced);

    weights.genreWeight = 1.0;
    weights.noveltyWeight = 1.4;
    const std::string exploratory = TrackScorer::weightsToJson(weights);
    QVERIFY2(db.saveRadioWeightProfile("explore", exploratory), db.lastError().c_str());

    std::vector<Database::RadioWeightProfile> profiles = db.radioWeightProfiles();
    QCOMPARE(profiles.size(), std::size_t(2));
    QCOMPARE(profiles.at(0).name, std::string("balanced"));
    QCOMPARE(profiles.at(0).weightsJson, balanced);
    QVERIFY(!profiles.at(0).updatedAt.empty());
    QCOMPARE(profiles.at(1).name, std::string("explore"));

    weights.ratingWeight = 1.1;
    const std::string updated = TrackScorer::weightsToJson(weights);
    QVERIFY2(db.saveRadioWeightProfile("balanced", updated), db.lastError().c_str());
    QCOMPARE(db.radioWeightProfile("balanced"), updated);
    QCOMPARE(db.radioWeightProfiles().size(), std::size_t(2));

    QVERIFY2(db.removeRadioWeightProfile("explore"), db.lastError().c_str());
    QVERIFY(db.radioWeightProfile("explore").empty());
    profiles = db.radioWeightProfiles();
    QCOMPARE(profiles.size(), std::size_t(1));
    QCOMPARE(profiles.front().name, std::string("balanced"));
}

void RadioTest::ignoredRadioGenresRoundTripAndSuppressCandidateJoins()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Database db((QStringLiteral("radio-ignored-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))).toStdString());
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

    const Track rock = makeDbTrack(dir, QStringLiteral("01.flac"), {QStringLiteral("Rock")},
                                   QStringLiteral("2004-05-06"));
    const Track metal = makeDbTrack(dir, QStringLiteral("02.flac"), {QStringLiteral("Metal")},
                                    QStringLiteral("2005"));
    QVERIFY2(db.upsertTrack(rock), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(metal), db.lastError().c_str());

    const std::string rockFolded = GenreTags::folded("Rock");
    QCOMPARE(db.radioCandidates({rockFolded}).size(), std::size_t(1));

    QVERIFY2(db.setRadioGenreIgnored(rockFolded, true), db.lastError().c_str());
    QVERIFY(db.ignoredRadioGenres().contains(rockFolded));
    QVERIFY(db.radioCandidates({rockFolded}).empty());
    QCOMPARE(db.radioCandidates({GenreTags::folded("Metal")}).size(), std::size_t(1));

    QVERIFY2(db.setRadioGenreIgnored(rockFolded, false), db.lastError().c_str());
    QVERIFY(!db.ignoredRadioGenres().contains(rockFolded));
    QCOMPARE(db.radioCandidates({rockFolded}).size(), std::size_t(1));
}

void RadioTest::ignoredRadioGenresCanonicalizeAliasesAndPreserveVisibility()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Database db((QStringLiteral("radio-ignored-alias-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))).toStdString());
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

    const Track aliasOnly = makeDbTrack(dir, QStringLiteral("01.flac"), {QStringLiteral("Alt Rock")},
                                        QStringLiteral("2004-05-06"));
    const Track mixed = makeDbTrack(dir, QStringLiteral("02.flac"),
                                    {"Alt Rock", "Metal"},
                                    QStringLiteral("2005"));
    QVERIFY2(db.upsertTrack(aliasOnly), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(mixed), db.lastError().c_str());
    QVERIFY2(db.setGenreAlias("Alt Rock", "Rock"), db.lastError().c_str());

    const std::unordered_map<std::string, std::string> aliases = db.genreAliases();
    const std::string canonical = GenreTags::canonical(GenreTags::folded("Alt Rock"), aliases);
    QCOMPARE(canonical, std::string("rock"));
    QVERIFY2(db.setRadioGenreIgnored(canonical, true), db.lastError().c_str());

    QVERIFY(db.radioCandidates({GenreTags::folded("Alt Rock")}).empty());
    const std::vector<RadioCandidateRow> metalRows = db.radioCandidates({GenreTags::folded("Metal")});
    QCOMPARE(metalRows.size(), std::size_t(1));
    QCOMPARE(metalRows.front().path, mixed.path);
    QVERIFY(vecContains(metalRows.front().genresFolded, GenreTags::folded("Alt Rock")));
    QVERIFY(vecContains(metalRows.front().genresFolded, GenreTags::folded("Metal")));

    QCOMPARE(db.genresForTrack(aliasOnly.path), std::vector<std::string>{"Alt Rock"});
}

void RadioTest::genreTrackCountsAggregatesAcrossLibrary()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Database db((QStringLiteral("genre-counts-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))).toStdString());
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

    // rock+pop, jazz, and a genre-less track: df(rock)=1, df(pop)=1, df(jazz)=1,
    // taggedTrackTotal=2 (the genre-less track does not count).
    const Track rockPop = makeDbTrack(dir, QStringLiteral("01.flac"),
                                      {"Rock", "Pop"},
                                      QStringLiteral("2004-05-06"));
    const Track jazz = makeDbTrack(dir, QStringLiteral("02.flac"), {QStringLiteral("Jazz")},
                                   QStringLiteral("1999"));
    const Track noGenre = makeDbTrack(dir, QStringLiteral("03.flac"), {}, QStringLiteral("2010-01-01"));
    QVERIFY2(db.upsertTrack(rockPop), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(jazz), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(noGenre), db.lastError().c_str());

    int taggedTrackTotal = 0;
    const std::unordered_map<std::string, int> counts = db.genreTrackCounts(&taggedTrackTotal);
    QCOMPARE(mapVal(counts, GenreTags::folded("Rock")), 1);
    QCOMPARE(mapVal(counts, GenreTags::folded("Pop")), 1);
    QCOMPARE(mapVal(counts, GenreTags::folded("Jazz")), 1);
    QCOMPARE(taggedTrackTotal, 2);
}

void RadioTest::artistSeedGenresAggregateFrequencyAliasesIgnoresAndCap()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Database db((QStringLiteral("artist-seed-genres-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))).toStdString());
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

    std::vector<Track> tracks{
        makeDbTrack(dir, QStringLiteral("01.flac"), {"Alt Rock", "Metal"},
                    QStringLiteral("2000")),
        makeDbTrack(dir, QStringLiteral("02.flac"), {"Rock", "Metal"},
                    QStringLiteral("2001")),
        makeDbTrack(dir, QStringLiteral("03.flac"), {"Alt Rock", "Jazz"},
                    QStringLiteral("2002")),
        makeDbTrack(dir, QStringLiteral("04.flac"), {QStringLiteral("Pop")}, QStringLiteral("2003")),
        makeDbTrack(dir, QStringLiteral("05.flac"), {QStringLiteral("Classical")}, QStringLiteral("2004")),
        makeDbTrack(dir, QStringLiteral("06.flac"), {QStringLiteral("Electronic")}, QStringLiteral("2005")),
        makeDbTrack(dir, QStringLiteral("07.flac"), {QStringLiteral("Other")}, QStringLiteral("2006")),
    };
    for (Track &track : tracks) {
        track.albumArtistName = "Artist Radio";
        QVERIFY2(db.upsertTrack(track), db.lastError().c_str());
    }
    QVERIFY2(db.setGenreAlias("Alt Rock", "Rock"), db.lastError().c_str());
    QVERIFY2(db.setRadioGenreIgnored(GenreTags::folded("Pop"), true), db.lastError().c_str());

    const std::vector<std::string> seedGenres = ArtistRadio::aggregateSeedGenres(
        db.genreCountsForArtist("Artist Radio"), db.genreAliases(), db.ignoredRadioGenres());

    QCOMPARE(seedGenres, std::vector<std::string>({"rock", "metal", "classical", "electronic"}));
}

void RadioTest::artistMedianYearIgnoresUnknowns()
{
    std::vector<Track> odd(4);
    odd[0].originalDate = "2001-01-01";
    odd[1].date = "1999";
    odd[2].originalDate = "2010";
    odd[3].date = "unknown";
    QCOMPARE(ArtistRadio::medianTrackYear(odd), 2001);

    std::vector<Track> even(3);
    even[0].date = "1990";
    even[1].originalDate = "2000-05-06";
    even[2].date = "not-a-year";
    QCOMPARE(ArtistRadio::medianTrackYear(even), 1995);

    std::vector<Track> unknownOnly(1);
    unknownOnly[0].date = "xxxx";
    QCOMPARE(ArtistRadio::medianTrackYear(unknownOnly), 0);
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

    QCOMPARE(ArtistRadio::representativeTrack({lowerRated, lowerAffinity, higherAffinity}, affinities).path,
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

    const auto addTrack = [&](const QString &path, const QString &title, int rating, bool userRating,
                              TrackScorer::Affinity affinity, qint64 groupId, const std::vector<float> &vec) {
        Track track;
        track.path = path.toStdString();
        track.title = title.toStdString();
        track.artistName = track.albumArtistName = "Centroid Artist";
        track.effectiveRating0To100 = rating;
        track.hasUserRating = userRating;
        tracks.push_back(track);
        affinities.emplace(path.toStdString(), affinity);
        groupByPath.emplace(path.toStdString(), groupId);
        embeddings.emplace(groupId, vec);
    };

    // Unnormalized input vectors verify unit normalization happens before averaging.
    addTrack(QStringLiteral("/artist/t01.flac"), QStringLiteral("T1"), 100, true, {}, 101, {4.0F, 0.0F, 0.0F});
    addTrack(QStringLiteral("/artist/t02.flac"), QStringLiteral("T2"), 80, true, {}, 102, {3.0F, 0.0F, 0.0F});
    addTrack(QStringLiteral("/artist/t03.flac"), QStringLiteral("T3"), 80, false, makeAffinity(5, 5, 0, 0, 5, 0), 103,
             {2.0F, 0.0F, 0.0F});
    addTrack(QStringLiteral("/artist/t04.flac"), QStringLiteral("T4"), 60, false, {}, 104, {1.0F, 0.0F, 0.0F});
    addTrack(QStringLiteral("/artist/t05.flac"), QStringLiteral("T5"), -1, false, makeAffinity(0, 0, 0, 0, 1, std::numeric_limits<int>::max()), 105,
             {0.0F, 5.0F, 0.0F});
    addTrack(QStringLiteral("/artist/t06.flac"), QStringLiteral("T6"), -1, false, makeAffinity(4, 4, 0, 0, 4, 0), 106,
             {0.0F, 2.0F, 0.0F});
    addTrack(QStringLiteral("/artist/t07.flac"), QStringLiteral("T7"), -1, false, makeAffinity(2, 2, 0, 0, 2, 0), 107,
             {0.0F, 1.0F, 0.0F});
    addTrack(QStringLiteral("/artist/t08.flac"), QStringLiteral("T8"), -1, false, makeAffinity(2, 1, 1, 0, 2, 0), 108,
             {0.0F, 9.0F, 0.0F});
    // Tracks 9..10 point exclusively along axis 2; exclusion by cap leaves component 2 at 0.
    addTrack(QStringLiteral("/artist/t09.flac"), QStringLiteral("T9"), -1, false, makeAffinity(1, 0, 0, 0, 1, 0), 109,
             {0.0F, 0.0F, 1.0F});
    addTrack(QStringLiteral("/artist/t10.flac"), QStringLiteral("T10"), -1, false, {}, 110, {0.0F, 0.0F, 1.0F});

    const ArtistRadio::AudioCentroid forward = ArtistRadio::aggregateAudioCentroid(
        tracks, affinities, groupByPath, embeddings);

    std::vector<Track> reversed = tracks;
    std::reverse(reversed.begin(), reversed.end());
    const ArtistRadio::AudioCentroid reverseOrder = ArtistRadio::aggregateAudioCentroid(
        reversed, affinities, groupByPath, embeddings);

    QCOMPARE(forward.contentGroupIds, std::vector<std::int64_t>({101, 102, 103, 104, 105, 106, 107, 108}));
    QCOMPARE(forward.primaryPath, std::string("/artist/t01.flac"));
    QCOMPARE(reverseOrder.contentGroupIds, forward.contentGroupIds);
    QCOMPARE(reverseOrder.primaryPath, forward.primaryPath);
    QCOMPARE(forward.vector.size(), 3);
    QCOMPARE(reverseOrder.vector.size(), 3);

    // 4 unit vectors on +X and 4 unit vectors on +Y -> normalized mean is (1/sqrt(2), 1/sqrt(2), 0).
    const float expectedCoord = static_cast<float>(1.0 / std::sqrt(2.0));
    QVERIFY(std::abs(forward.vector.at(0) - expectedCoord) < 1e-5F);
    QVERIFY(std::abs(forward.vector.at(1) - expectedCoord) < 1e-5F);
    QVERIFY(std::abs(forward.vector.at(2)) < 1e-6F);
    for (int i = 0; i < 3; ++i) {
        QVERIFY(std::abs(forward.vector.at(i) - reverseOrder.vector.at(i)) < 1e-6F);
    }
    const double norm = std::sqrt(static_cast<double>(forward.vector.at(0)) * forward.vector.at(0)
                                  + static_cast<double>(forward.vector.at(1)) * forward.vector.at(1)
                                  + static_cast<double>(forward.vector.at(2)) * forward.vector.at(2));
    QVERIFY(std::abs(norm - 1.0) < 1e-5);
}

void RadioTest::artistAudioCentroidHandlesSparseInvalidIncompatibleDuplicatesAndFallbacks()
{
    const auto makeTrack = [](const QString &path, const QString &title, int rating,
                              const QString &mbid = {}) {
        Track t;
        t.path = path.toStdString();
        t.title = title.toStdString();
        t.artistName = t.albumArtistName = "Edge Artist";
        t.effectiveRating0To100 = rating;
        t.musicBrainz.recordingId = mbid.toStdString();
        return t;
    };

    // 1. Zero analyzed tracks -> empty fallback.
    const Track unanalyzed = makeTrack(QStringLiteral("/edge/u1.flac"), QStringLiteral("U1"), 100);
    const ArtistRadio::AudioCentroid none = ArtistRadio::aggregateAudioCentroid({unanalyzed}, {}, {}, {});
    QVERIFY(none.vector.empty());
    QVERIFY(none.contentGroupIds.empty());
    QVERIFY(none.primaryPath.empty());

    // 2. Single analyzed track with non-unit vector -> unit normalized single vector.
    const Track single = makeTrack(QStringLiteral("/edge/s1.flac"), QStringLiteral("S1"), 90);
    const ArtistRadio::AudioCentroid one = ArtistRadio::aggregateAudioCentroid(
        {single}, {}, {{single.path, 10}}, {{10, {3.0F, 4.0F}}});
    QCOMPARE(one.contentGroupIds, std::vector<std::int64_t>({10}));
    QCOMPARE(one.primaryPath, single.path);
    QCOMPARE(one.vector.size(), 2);
    QVERIFY(std::abs(one.vector.at(0) - 0.6F) < 1e-5F);
    QVERIFY(std::abs(one.vector.at(1) - 0.8F) < 1e-5F);

    // 3. Sparse, excluded (NeverRadio), invalid (NaN/Inf/zero/empty), incompatible dim,
    //    and duplicate copies (same contentGroupId and same resolvedSongKey across groups).
    const Track neverRadio = makeTrack(QStringLiteral("/edge/never.flac"), QStringLiteral("Never"), 100);
    const Track sparseTop = makeTrack(QStringLiteral("/edge/sparse.flac"), QStringLiteral("Sparse"), 99);
    const Track nanTrack = makeTrack(QStringLiteral("/edge/nan.flac"), QStringLiteral("NaN"), 98);
    const Track infTrack = makeTrack(QStringLiteral("/edge/inf.flac"), QStringLiteral("Inf"), 97);
    const Track zeroTrack = makeTrack(QStringLiteral("/edge/zero.flac"), QStringLiteral("Zero"), 96);
    const Track emptyVec = makeTrack(QStringLiteral("/edge/empty.flac"), QStringLiteral("Empty"), 95);
    const Track dupUnanalyzed = makeTrack(QStringLiteral("/edge/song1-mp3.mp3"), QStringLiteral("Song 1"), 94,
                                          QStringLiteral("mbid-song-1"));
    const Track song1Flac = makeTrack(QStringLiteral("/edge/song1-a.flac"), QStringLiteral("Song 1"), 90,
                                      QStringLiteral("mbid-song-1"));
    const Track song1SameGroup = makeTrack(QStringLiteral("/edge/song1-b.flac"), QStringLiteral("Song 1"), 89,
                                           QStringLiteral("mbid-song-1"));
    const Track song1AltGroup = makeTrack(QStringLiteral("/edge/song1-alt.flac"), QStringLiteral("Song 1"), 88,
                                          QStringLiteral("mbid-song-1"));
    const Track wrongDim = makeTrack(QStringLiteral("/edge/wrong-dim.flac"), QStringLiteral("WrongDim"), 87);
    const Track song2 = makeTrack(QStringLiteral("/edge/song2.flac"), QStringLiteral("Song 2"), 80);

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
    QCOMPARE(cleaned.contentGroupIds, std::vector<std::int64_t>({10, 20}));
    QCOMPARE(cleaned.primaryPath, song1Flac.path);
    const float halfDiag = static_cast<float>(1.0 / std::sqrt(2.0));
    QVERIFY(std::abs(cleaned.vector.at(0) - halfDiag) < 1e-5F);
    QVERIFY(std::abs(cleaned.vector.at(1) - halfDiag) < 1e-5F);
    QVERIFY(std::abs(cleaned.vector.at(2)) < 1e-6F);

    // 4. Explicit expectedDimension rejects a higher-rated wrong-dimension row and keeps matching rows.
    const ArtistRadio::AudioCentroid dimFiltered = ArtistRadio::aggregateAudioCentroid(
        {wrongDim, song2}, {}, {{wrongDim.path, 12}, {song2.path, 20}}, embs, {}, {}, /*expectedDimension=*/3);
    QCOMPARE(dimFiltered.contentGroupIds, std::vector<std::int64_t>({20}));
    QCOMPARE(dimFiltered.vector, std::vector<float>({0.0F, 1.0F, 0.0F}));

    // 5. All incompatible dimensions -> empty fallback.
    const ArtistRadio::AudioCentroid allWrongDim = ArtistRadio::aggregateAudioCentroid(
        {wrongDim}, {}, {{wrongDim.path, 12}}, embs, {}, {}, /*expectedDimension=*/3);
    QVERIFY(allWrongDim.vector.empty());
    QVERIFY(allWrongDim.contentGroupIds.empty());

    // 6. Exact canceling unit vectors ([1, 0] + [-1, 0] = [0, 0]) -> empty fallback.
    const Track pos = makeTrack(QStringLiteral("/edge/pos.flac"), QStringLiteral("Pos"), 90);
    const Track neg = makeTrack(QStringLiteral("/edge/neg.flac"), QStringLiteral("Neg"), 80);
    const ArtistRadio::AudioCentroid canceled = ArtistRadio::aggregateAudioCentroid(
        {pos, neg}, {}, {{pos.path, 30}, {neg.path, 31}}, {{30, {1.0F, 0.0F}}, {31, {-1.0F, 0.0F}}});
    QVERIFY(canceled.vector.empty());
    QVERIFY(canceled.contentGroupIds.empty());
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
        t.path = (QStringLiteral("/seed-artist/track-%1.flac").arg(i)).toStdString();
        t.title = (QStringLiteral("Artist Track %1").arg(i)).toStdString();
        t.artistName = t.albumArtistName = "Contrast Artist";
        t.effectiveRating0To100 = 100 - i * 5;
        artistTracks.push_back(t);
        artistGroups.emplace(t.path, 10 + i);
    }

    const ArtistRadio::AudioCentroid centroid = ArtistRadio::aggregateAudioCentroid(
        artistTracks, {}, artistGroups, embeddings);
    QCOMPARE(centroid.contentGroupIds, std::vector<std::int64_t>({10, 11, 12, 13}));
    QCOMPARE(centroid.vector.size(), 2);
    QVERIFY(centroid.vector.at(1) > centroid.vector.at(0));

    // Pool holds two competing non-artist candidates with identical metadata plus
    // one additional eligible song by Contrast Artist (to verify song eligibility).
    const std::vector<TrackScorer::Candidate> pool{
        makeCandidate(QStringLiteral("/pool/outlier-match.flac"), QStringLiteral("other-a"),
                      {QStringLiteral("rock")}, 2000, 70, false,
                      QStringLiteral("other-a\nalbum"), QStringLiteral("song:outlier"), -1.0, -1.0, 100),
        makeCandidate(QStringLiteral("/pool/core-match.flac"), QStringLiteral("other-b"),
                      {QStringLiteral("rock")}, 2000, 70, false,
                      QStringLiteral("other-b\nalbum"), QStringLiteral("song:core"), -1.0, -1.0, 200),
        makeCandidate(QStringLiteral("/pool/filler-c.flac"), QStringLiteral("other-c"),
                      {QStringLiteral("rock")}, 2000, 50, false,
                      QStringLiteral("other-c\nalbum"), QStringLiteral("song:filler-c"), -1.0, -1.0, 200),
        makeCandidate(QStringLiteral("/pool/filler-d.flac"), QStringLiteral("other-d"),
                      {QStringLiteral("rock")}, 2000, 50, false,
                      QStringLiteral("other-d\nalbum"), QStringLiteral("song:filler-d"), -1.0, -1.0, 200),
        makeCandidate(artistTracks.at(1).path, QStringLiteral("contrast artist"),
                      {QStringLiteral("rock")}, 2000, 95, false,
                      QStringLiteral("contrast artist\nalbum"), QStringLiteral("song:artist-1"), -1.0, -1.0, 11),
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
        QCOMPARE(picks.size(), 2);
        const double outlierAudio = componentValue(control.reasonComponentsFor("/pool/outlier-match.flac"),
                                                   QStringLiteral("audio"));
        const double coreAudio = componentValue(control.reasonComponentsFor("/pool/core-match.flac"),
                                                QStringLiteral("audio"));
        QVERIFY(outlierAudio > coreAudio);
    }

    // Multi-recording centroid seed keeps synthetic seed identity (empty path/songKey, contentGroupId == -1).
    const TrackScorer::Candidate multiSeed = ArtistRadio::syntheticSeedCandidate(
        "Contrast Artist", {"rock"}, 2000, -1, centroid.vector);
    QVERIFY(multiSeed.path.empty());
    QVERIFY(multiSeed.songKey.empty());
    QCOMPARE(multiSeed.contentGroupId, qint64(-1));

    // Pinned mode: core-match scores decisively higher than outlier-match, and
    // Contrast Artist's other track remains eligible once artist throttling clears.
    {
        std::mt19937_64 rng(12345u);
        RadioSession pinned(pool, {}, genreIdf, multiSeed, /*exploration=*/0, 1'700'000'000,
                            &rng, TrackScorer::defaultWeights(), embeddings);
        const std::vector<Track> picks = pinned.nextTracks(5, {}, resolvePathToTrack);
        QCOMPARE(picks.size(), 5);
        const double coreAudio = componentValue(pinned.reasonComponentsFor("/pool/core-match.flac"),
                                                QStringLiteral("audio"));
        const double outlierAudio = componentValue(pinned.reasonComponentsFor("/pool/outlier-match.flac"),
                                                   QStringLiteral("audio"));
        QVERIFY2(coreAudio > outlierAudio + 0.5,
                 qPrintable(QStringLiteral("expected core (%1) >> outlier (%2)").arg(coreAudio).arg(outlierAudio)));
        QVERIFY(trackPaths(picks).contains(QString::fromStdString(artistTracks.at(1).path)));
    }

    // Drift (MovingContext) mode: core-match likewise gets the multi-recording centroid audio score.
    {
        std::mt19937_64 rng(12345u);
        RadioSession drift(pool, {}, genreIdf, std::vector<TrackScorer::Candidate>{multiSeed},
                           RadioSession::ContextMode::MovingContext, /*exploration=*/0, 1'700'000'000,
                           &rng, TrackScorer::defaultWeights(), embeddings);
        const std::vector<Track> picks = drift.nextTracks(2, {}, resolvePathToTrack);
        QCOMPARE(picks.size(), 2);
        const double coreAudio = componentValue(drift.reasonComponentsFor("/pool/core-match.flac"),
                                                QStringLiteral("audio"));
        const double outlierAudio = componentValue(drift.reasonComponentsFor("/pool/outlier-match.flac"),
                                                   QStringLiteral("audio"));
        QVERIFY2(coreAudio > outlierAudio + 0.5,
                 qPrintable(QStringLiteral("expected drift core (%1) >> outlier (%2)").arg(coreAudio).arg(outlierAudio)));
    }
}

void RadioTest::sampleArtistsForGenreReturnsDeterministicNames()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Database db((QStringLiteral("genre-sample-artists-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))).toStdString());
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

    Track beta = makeDbTrack(dir, QStringLiteral("01.flac"), {QStringLiteral("Rock")},
                             QStringLiteral("2004-05-06"));
    beta.artistName = "Beta Artist";
    Track alpha = makeDbTrack(dir, QStringLiteral("02.flac"), {QStringLiteral("Rock")},
                              QStringLiteral("2004-05-06"));
    alpha.artistName = "Alpha Artist";
    Track jazz = makeDbTrack(dir, QStringLiteral("03.flac"), {QStringLiteral("Jazz")},
                             QStringLiteral("2004-05-06"));
    jazz.artistName = "Jazz Artist";

    QVERIFY2(db.upsertTrack(beta), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(alpha), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(jazz), db.lastError().c_str());

    QCOMPARE(db.sampleArtistsForGenre(GenreTags::folded("Rock"), 3),
             std::vector<std::string>({"Alpha Artist", "Beta Artist"}));
    QCOMPARE(db.sampleArtistsForGenre(GenreTags::folded("Rock"), 1),
             std::vector<std::string>({"Alpha Artist"}));
}

void RadioTest::genrePipeBackfillResplitsStoredMetadata()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString dbPath = dir.filePath(QStringLiteral("library.sqlite"));
    const QString connectionName = QStringLiteral("genre-pipe-backfill-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));

    const Track track = makeDbTrack(dir, QStringLiteral("01.flac"),
                                    {QStringLiteral("Alternative | Other")},
                                    QStringLiteral("2004-05-06"));
    {
        Database db(connectionName.toStdString());
        QVERIFY2(db.open(dbPath.toStdString()), db.lastError().c_str());
        QVERIFY2(db.upsertTrack(track), db.lastError().c_str());
        QCOMPARE(db.genresForTrack(track.path),
                 std::vector<std::string>({"Alternative", "Other"}));
    }

    {
        auto raw = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath));
        QVERIFY(raw.has_value());
        QVERIFY(raw->exec("DELETE FROM track_genres").has_value());
        QVERIFY(raw->exec(
            "INSERT INTO track_genres(track_id, genre, genre_folded) "
            "SELECT id, 'Alternative | Other', 'alternative | other' FROM tracks WHERE path LIKE '%01.flac'").has_value());
        QVERIFY(raw->exec("DELETE FROM schema_migrations WHERE version = 13").has_value());
    }

    {
        Database db(connectionName.toStdString());
        QVERIFY2(db.open(dbPath.toStdString()), db.lastError().c_str());
        QCOMPARE(db.genresForTrack(track.path),
                 std::vector<std::string>({"Alternative", "Other"}));
    }
}

void RadioTest::trackAffinitiesAggregateAllSources()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    ListenHistoryStore store(dir.filePath(QStringLiteral("history.sqlite")).toStdString());
    QVERIFY(store.isOpen());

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
        QVERIFY(store.recordPlayEvent(event) > 0);
    }

    // listens: 2 local listens (distinct timestamps).
    QVERIFY(store.recordListen(track, 5000, {}) > 0);
    QVERIFY(store.recordListen(track, 6000, {}) > 0);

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
    QCOMPARE(store.recordImportedListens(imported), 3);

    // baselines: max across services (never summed).
    ListenHistoryStore::PlaycountBaseline lastfm;
    lastfm.source = "lastfm";
    lastfm.artist = "Artist";
    lastfm.title = "Song";
    lastfm.matchedTrackPath = path;
    lastfm.count = 42;
    lastfm.syncedAtSecs = 8000;
    QVERIFY(store.upsertPlaycountBaseline(lastfm));
    ListenHistoryStore::PlaycountBaseline lb = lastfm;
    lb.source = "listenbrainz";
    lb.count = 30;
    QVERIFY(store.upsertPlaycountBaseline(lb));

    const std::unordered_map<std::string, ListenHistoryStore::TrackAffinityRow> affinities = store.trackAffinities();
    QVERIFY(affinities.contains(path));
    const ListenHistoryStore::TrackAffinityRow row = affinities.at(path);
    QCOMPARE(row.playEvents, 5);
    QCOMPARE(row.finished, 3);
    QCOMPARE(row.skipped, 1);          // the late skip is not a dislike
    QCOMPARE(row.lastPlayedAtSecs, qint64(7002)); // latest across play_events, local listens, and imported listens
    QCOMPARE(row.listenCount, 5);      // 2 local + 3 imported
    QCOMPARE(row.baselineMax, 42);     // max(42, 30), never 72
}

void RadioTest::contentGroupAffinityPoolsDisagreeingTags()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Database db((QStringLiteral("content-group-affinity-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))).toStdString());
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

    Track albumCopy = makeDbTrack(dir, QStringLiteral("album-copy.flac"), {QStringLiteral("Rock")},
                                  QStringLiteral("2001"), QStringLiteral("mbid-album"));
    Track compilationCopy = makeDbTrack(dir, QStringLiteral("compilation-copy.flac"), {QStringLiteral("Jazz")},
                                        QStringLiteral("2001"), QStringLiteral("mbid-compilation"));
    albumCopy.artistName = "Album Artist";
    albumCopy.title = "Album Title";
    compilationCopy.artistName = "Compilation Artist";
    compilationCopy.title = "Compilation Title";
    QVERIFY2(db.upsertTrack(albumCopy), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(compilationCopy), db.lastError().c_str());

    QString featureError;
    const QString featuresPath = createRadioFeatureFixture(dir, {
                                                               {albumCopy.path, 77},
                                                               {compilationCopy.path, 77},
                                                           },
                                                           &featureError);
    QVERIFY2(!featuresPath.isEmpty(), qPrintable(featureError));
    FeatureStore features(featuresPath.toStdString());
    QVERIFY(features.isOpen());

    ListenHistoryStore history(dir.filePath(QStringLiteral("history.sqlite")).toStdString());
    QVERIFY(history.isOpen());
    QVERIFY(history.recordListen(albumCopy, 1000, {}) > 0);
    QVERIFY(history.recordListen(compilationCopy, 2000, {}) > 0);

    std::unordered_map<std::string, TrackScorer::Affinity> affinities;
    const std::unordered_map<std::string, ListenHistoryStore::TrackAffinityRow> rows = history.trackAffinities();
    for (const auto &[k, v] : rows) {
        affinities.emplace(k, fixtureAffinityFromRow(v));
    }

    const std::unordered_map<std::string, std::string> resolvedSongKeys = resolvedSongKeysFromFixture(db, features);
    QCOMPARE(mapVal(resolvedSongKeys, albumCopy.path), mapVal(resolvedSongKeys, compilationCopy.path));

    const std::unordered_map<std::string, TrackScorer::Affinity> pooled =
        AffinityPool::poolBySongKey(affinities, resolvedSongKeys);
    QCOMPARE(mapVal(pooled, albumCopy.path).listenCount, 2);
    QCOMPARE(mapVal(pooled, compilationCopy.path).listenCount, 2);
}

void RadioTest::contentGroupSongKeyDedupsRadioSession()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Database db((QStringLiteral("content-group-radio-dedup-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))).toStdString());
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

    Track first = makeDbTrack(dir, QStringLiteral("copy-a.flac"), {QStringLiteral("Rock")},
                              QStringLiteral("2001"), QStringLiteral("mbid-a"));
    Track second = makeDbTrack(dir, QStringLiteral("copy-b.flac"), {QStringLiteral("Jazz")},
                               QStringLiteral("2001"), QStringLiteral("mbid-b"));
    first.artistName = "Artist A";
    first.title = "Title A";
    second.artistName = "Artist B";
    second.title = "Title B";
    QVERIFY2(db.upsertTrack(first), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(second), db.lastError().c_str());

    QString featureError;
    const QString featuresPath = createRadioFeatureFixture(dir, {
                                                               {first.path, 78},
                                                               {second.path, 78},
                                                           },
                                                           &featureError);
    QVERIFY2(!featuresPath.isEmpty(), qPrintable(featureError));
    FeatureStore features(featuresPath.toStdString());
    QVERIFY(features.isOpen());

    const std::unordered_map<std::string, std::string> resolvedSongKeys = resolvedSongKeysFromFixture(db, features);
    QCOMPARE(mapVal(resolvedSongKeys, first.path), mapVal(resolvedSongKeys, second.path));

    const std::vector<TrackScorer::Candidate> pool = fixtureCandidates(db, resolvedSongKeys);
    QCOMPARE(pool.size(), 2);
    RadioSession session(pool, {}, {}, 30, 1'000'000'000);

    const std::vector<Track> picks = session.nextTracks(10, {}, [&db](const std::string &path) {
        return db.trackForPath(path);
    });
    QCOMPARE(picks.size(), 1);
}

void RadioTest::contentGroupResolverQueuesBestOrPinnedCopy()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    Database db((QStringLiteral("content-group-best-copy-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces))).toStdString());
    QVERIFY2(db.open(dir.filePath(QStringLiteral("library.sqlite")).toStdString()), db.lastError().c_str());

    Track low = makeDbTrack(dir, QStringLiteral("portable.mp3"), {QStringLiteral("Rock")},
                            QStringLiteral("2001"), QStringLiteral("mbid-low"));
    low.codec = "mp3";
    low.bitrateKbps = 320;
    low.sampleRateHz = 44100;
    Track high = makeDbTrack(dir, QStringLiteral("archive.flac"), {QStringLiteral("Rock")},
                             QStringLiteral("2001"), QStringLiteral("mbid-high"));
    high.codec = "flac";
    high.bitDepth = 24;
    high.sampleRateHz = 96000;
    high.bitrateKbps = 3000;
    QVERIFY2(db.upsertTrack(low), db.lastError().c_str());
    QVERIFY2(db.upsertTrack(high), db.lastError().c_str());

    QString featureError;
    const QString featuresPath = createRadioFeatureFixture(dir, {
                                                               {low.path, 79},
                                                               {high.path, 79},
                                                           },
                                                           &featureError);
    QVERIFY2(!featuresPath.isEmpty(), qPrintable(featureError));
    FeatureStore features(featuresPath.toStdString());
    QVERIFY(features.isOpen());

    const std::unordered_map<std::string, std::string> resolvedSongKeys = resolvedSongKeysFromFixture(db, features);
    TrackScorer::Candidate lowCandidate;
    for (const RadioCandidateRow &row : db.radioFallbackCandidates(10)) {
        if (row.path == low.path) {
            lowCandidate = candidateFromFixtureRow(row, resolvedSongKeys);
            break;
        }
    }
    QVERIFY(!lowCandidate.path.empty());
    const std::vector<TrackScorer::Candidate> pool{lowCandidate};

    RadioSession qualitySession(pool, {}, {}, 30, 1'000'000'000);
    const std::vector<Track> qualityPicks = qualitySession.nextTracks(1, {}, [&db, &features](const std::string &path) {
        return resolveBestFixtureCopy(db, features, path);
    });
    QCOMPARE(qualityPicks.size(), 1);
    QCOMPARE(qualityPicks.front().path, high.path);

    RadioSession blockedSession(pool, {}, {}, 30, 1'000'000'000);
    const std::unordered_set<std::string> blockedBest{high.path};
    const std::vector<Track> blockedPicks = blockedSession.nextTracks(1, {}, [&db, &features, blockedBest](const std::string &path) {
        return resolveBestFixtureCopy(db, features, path, blockedBest);
    });
    QCOMPARE(blockedPicks.size(), 1);
    QCOMPARE(blockedPicks.front().path, low.path);

    QVERIFY2(db.setContentGroupPin(79, low.path), db.lastError().c_str());
    RadioSession pinnedSession(pool, {}, {}, 30, 1'000'000'000);
    const std::vector<Track> pinnedPicks = pinnedSession.nextTracks(1, {}, [&db, &features](const std::string &path) {
        return resolveBestFixtureCopy(db, features, path);
    });
    QCOMPARE(pinnedPicks.size(), 1);
    QCOMPARE(pinnedPicks.front().path, low.path);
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

    QCOMPARE(GenreTags::fromMetadata(metadata),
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

    QCOMPARE(GenreTags::canonical("rock", aliases), std::string("rock"));
    QCOMPARE(GenreTags::canonical("clássica", aliases), std::string("classical"));
}

void RadioTest::genreCanonicalStoplistAfterMapping()
{
    const std::unordered_map<std::string, std::string> aliases{
        {"miscellaneous", "misc"},
    };

    const std::string canonical = GenreTags::canonical("miscellaneous", aliases);
    QCOMPARE(canonical, std::string("misc"));
    QVERIFY(GenreTags::isNonGenre(canonical));
}

void RadioTest::nonGenrePlaceholdersAreStoplisted()
{
    const std::vector<std::string> placeholders = {
        "other",      "unknown", "misc",
        "none",       "undefined", "no genre",
        "unclassifiable", "various", "genre",
    };
    for (const std::string &placeholder : placeholders) {
        QVERIFY2(GenreTags::isNonGenre(placeholder), placeholder.c_str());
    }
    // Case/whitespace variation is handled by folding upstream (see folded());
    // isNonGenre itself compares already-folded input.
    QVERIFY(GenreTags::isNonGenre(GenreTags::folded("  Other  ")));

    QVERIFY(!GenreTags::isNonGenre("rock"));
    QVERIFY(!GenreTags::isNonGenre("dream pop"));
    QVERIFY(!GenreTags::isNonGenre(""));
}

void RadioTest::informativeFiltersStoplistedGenres()
{
    const std::vector<std::string> mixed = {"rock", "other", "shoegaze", "unknown"};
    QCOMPARE(GenreTags::informative(mixed), (std::vector<std::string>{"rock", "shoegaze"}));

    // Junk-only input filters down to nothing (the seed's whole genre list, in
    // the bug this fix addresses).
    QVERIFY(GenreTags::informative({"other"}).empty());

    QVERIFY(GenreTags::informative({}).empty());
}

void RadioTest::foldKeyArtistTokensHandlesMultiArtistFeaturedAndBands()
{
    QCOMPARE(FoldKey::artistTokens("Daft Punk; Pharrell Williams"),
             std::vector<std::string>({"daft punk", "pharrell williams"}));
    QCOMPARE(FoldKey::artistTokens("The Weeknd feat. Daft Punk"),
             std::vector<std::string>({"the weeknd", "daft punk"}));
    QCOMPARE(FoldKey::artistTokens("Miles Davis (ft. John Coltrane)"),
             std::vector<std::string>({"miles davis", "john coltrane"}));
    QCOMPARE(FoldKey::artistTokens("Simon & Garfunkel"),
             std::vector<std::string>({"simon & garfunkel"}));
    QCOMPARE(FoldKey::artistTokens("Crosby, Stills & Nash"),
             std::vector<std::string>({"crosby, stills & nash"}));

    const std::unordered_set<std::string> recent{"daft punk"};
    QVERIFY(FoldKey::artistsOverlap("Daft Punk; Pharrell Williams", recent));
    QVERIFY(FoldKey::artistsOverlap("The Weeknd feat. Daft Punk", recent));
    QVERIFY(!FoldKey::artistsOverlap("Pharrell Williams", recent));
}

void RadioTest::radioSessionThrottlesMultiArtistTokens()
{
    const auto makeCand = [](const QString &path, const QString &artist, const QString &album) {
        TrackScorer::Candidate c;
        c.path = path.toStdString();
        c.songKey = "song:" + path.toStdString();
        c.artistFolded = FoldKey::fold(artist.toStdString());
        c.albumKey = FoldKey::albumKey(artist.toStdString(), album.toStdString());
        c.genresFolded = {"electronic"};
        c.effectiveRating0To100 = 80;
        return c;
    };

    const TrackScorer::Candidate seed = makeCand(
        QStringLiteral("/seed.flac"), QStringLiteral("Artist A; Artist B"), QStringLiteral("Collab"));
    const std::vector<TrackScorer::Candidate> pool{
        makeCand(QStringLiteral("/solo-a.flac"), QStringLiteral("Artist A"), QStringLiteral("A1")),
        makeCand(QStringLiteral("/solo-b.flac"), QStringLiteral("Artist B"), QStringLiteral("B1")),
        makeCand(QStringLiteral("/feat-b.flac"), QStringLiteral("Artist C feat. Artist B"), QStringLiteral("C1")),
        makeCand(QStringLiteral("/other.flac"), QStringLiteral("Artist D"), QStringLiteral("D1")),
    };
    const std::unordered_map<std::string, double> idf{{"electronic", 2.0}};
    std::mt19937_64 rng(77);
    RadioSession session(pool, {}, idf, seed, /*exploration=*/0, 1'700'000'000, &rng);
    const std::vector<Track> picks = session.nextTracks(1, {}, [](const std::string &path) {
        Track t;
        t.path = path;
        return t;
    });
    QCOMPARE(picks.size(), 1);
    QCOMPARE(picks.front().path, std::string("/other.flac"));
}

void RadioTest::radioSessionUnifiesAlbumGroupCapWithReleaseGroupMbid()
{
    const QString rg = QStringLiteral("rg-shared-001");
    const auto makeCand = [&](const QString &path, const QString &artist, const QString &album) {
        TrackScorer::Candidate c;
        c.path = path.toStdString();
        c.songKey = "song:" + path.toStdString();
        c.artistFolded = FoldKey::fold(artist.toStdString());
        c.albumKey = FoldKey::albumGroupKey(rg.toStdString(), artist.toStdString(), album.toStdString());
        c.genresFolded = {"jazz"};
        c.effectiveRating0To100 = 90;
        return c;
    };

    const std::vector<TrackScorer::Candidate> pool{
        makeCand(QStringLiteral("/t1.flac"), QStringLiteral("Artist 1"), QStringLiteral("Album")),
        makeCand(QStringLiteral("/t2.flac"), QStringLiteral("Artist 2"), QStringLiteral("Album (Deluxe)")),
        makeCand(QStringLiteral("/t3.flac"), QStringLiteral("Artist 3"), QStringLiteral("Album (Remaster)")),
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
    seedTrack.musicBrainz.releaseGroupId = rg.toStdString();
    session.notePlayed(seedTrack);

    const std::vector<Track> picks = session.nextTracks(3, {}, [](const std::string &path) {
        Track t;
        t.path = path;
        return t;
    });
    QCOMPARE(picks.size(), 1);
}

void RadioTest::radioSessionBoltzmannExplorationScalesWindowAndSpread()
{
    std::vector<TrackScorer::Candidate> pool;
    pool.reserve(30);
    for (int i = 0; i < 30; ++i) {
        TrackScorer::Candidate c;
        c.path = (QStringLiteral("/cand-%1.flac").arg(i, 2, 10, QLatin1Char('0'))).toStdString();
        c.songKey = (QStringLiteral("song-%1").arg(i)).toStdString();
        c.artistFolded = (QStringLiteral("artist-%1").arg(i)).toStdString();
        c.albumKey = (QStringLiteral("album-%1").arg(i)).toStdString();
        c.genresFolded = {"ambient"};
        // Descending ratings so index 0..2 are top-ranked and 15..24 are lower-ranked.
        c.effectiveRating0To100 = 100 - i * 3;
        pool.push_back(c);
    }
    const std::unordered_map<std::string, double> idf{{"ambient", 2.0}};

    std::unordered_set<std::string> lowExpPicks;
    std::unordered_set<std::string> highExpPicks;
    for (quint32 seed = 1; seed <= 80; ++seed) {
        std::mt19937_64 rngLow(seed);
        RadioSession lowSession(pool, {}, idf, /*exploration=*/0, 1'700'000'000, &rngLow);
        const auto lowPick = lowSession.nextTracks(1, {}, [](const std::string &p) {
            Track t; t.path = p; return t;
        });
        QCOMPARE(lowPick.size(), 1);
        lowExpPicks.insert(lowPick.front().path);

        std::mt19937_64 rngHigh(seed);
        RadioSession highSession(pool, {}, idf, /*exploration=*/100, 1'700'000'000, &rngHigh);
        const auto highPick = highSession.nextTracks(1, {}, [](const std::string &p) {
            Track t; t.path = p; return t;
        });
        QCOMPARE(highPick.size(), 1);
        highExpPicks.insert(highPick.front().path);
    }
    // At exploration=0 (effectiveTopK=3, T=0.15), picks stay strictly within top 3.
    QVERIFY(lowExpPicks.size() <= 3);
    for (const std::string &p : lowExpPicks) {
        QVERIFY2(p == "/cand-00.flac" || p == "/cand-01.flac" || p == "/cand-02.flac", p.c_str());
    }
    // At exploration=100 (effectiveTopK=25, T=2.0), picks explore well beyond top 5.
    QVERIFY2(highExpPicks.size() >= 10, qPrintable(QString::number(highExpPicks.size())));
}

void RadioTest::radioSessionPermanentAnchorBatchScoringMatchesSinglePicksAcrossDecay()
{
    std::vector<TrackScorer::Candidate> pool;
    std::unordered_map<std::string, TrackScorer::Affinity> affinities;
    for (int i = 0; i < 20; ++i) {
        TrackScorer::Candidate c;
        c.path = (QStringLiteral("/decay-%1.flac").arg(i, 2, 10, QLatin1Char('0'))).toStdString();
        c.songKey = (QStringLiteral("song-%1").arg(i)).toStdString();
        c.artistFolded = (QStringLiteral("artist-%1").arg(i % 7)).toStdString();
        c.albumKey = (QStringLiteral("album-%1").arg(i)).toStdString();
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
    QCOMPARE(batchPicks.size(), 8);

    // Reference: step one pick at a time while syncing only the batch-local artist window,
    // verifying every pick's exact score components match fresh TrackScorer::score().
    std::vector<std::string> recentArtists{seed.artistFolded};
    for (std::size_t step = 0; step < batchPicks.size(); ++step) {
        const std::string &pickedPath = batchPicks.at(step).path;
        const auto candIt = std::find_if(pool.cbegin(), pool.cend(), [&](const auto &c) {
            return c.path == pickedPath;
        });
        QVERIFY(candIt != pool.cend());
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
        QCOMPARE(recorded.size(), fresh.components.size());
        for (std::size_t ci = 0; ci < recorded.size(); ++ci) {
            QCOMPARE(recorded.at(ci).name, fresh.components.at(ci).name);
            QVERIFY(qFuzzyCompare(recorded.at(ci).value + 1.0, fresh.components.at(ci).value + 1.0));
        }
        recentArtists.push_back(candIt->artistFolded);
        while (recentArtists.size() > 3) recentArtists.erase(recentArtists.begin());
    }
}

QTEST_GUILESS_MAIN(RadioTest)
#include "test_radio.moc"
