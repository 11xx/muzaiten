#include "player/PlayerCore.h"

#include "core/MediaRef.h"
#include "player/PlaybackSessionTracker.h"
#include "playback/PlaybackBackend.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QCoreApplication>
#include <QScopeGuard>
#include "NativeSignalSpy.h"
#include <QSignalSpy>
#include <QTest>

#include <algorithm>

static QString fileUrl(const QString &path)
{
    return QString::fromUtf8(QUrl::fromLocalFile(path).toEncoded());
}
static QString fileUrl(const std::string &path)
{
    return fileUrl(QString::fromStdString(path));
}
static QString fileUrl(const char *path)
{
    return fileUrl(QString::fromUtf8(path));
}

// Fake backend: records calls, lets tests drive gapless/finished transitions.
class FakeBackend final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void setTimingAttempt(std::uint64_t attempt) override { m_timingAttempt = attempt; }
    void play(const std::string &url) override
    {
        noteTransportRequest();
        m_source = QString::fromStdString(url);
        m_state = State::Playing;
        playedUrls.push_back(m_source);
        emit firstAudioRendered(std::exchange(m_timingAttempt, 0));
    }
    void loadPaused(const std::string &url) override
    {
        noteTransportRequest();
        m_source = QString::fromStdString(url);
        m_state = loadPausedLeavesStopped ? State::Stopped : State::Paused;
        positionMs = 0;
        loadedPausedUrls.push_back(m_source);
        loadedPausedPositions.push_back(positionMs);
    }
    void prepareNext(const std::string &url) override { preparedUrls.push_back(QString::fromStdString(url)); }
    void prepareServiceOpening(const std::string &url, const ServiceStreamInfo &info, bool) override
    {
        if (simulateOpenings) {
            preparedOpeningUrl = QString::fromStdString(url);
            preparedOpeningKey = QString::fromStdString(info.openingKey);
        }
        if (info.readFinished) info.readFinished();
    }
    bool preparedServiceOpeningUsable(const std::string &url, const std::string &openingKey = {}) const override
    {
        return simulateOpenings && QString::fromStdString(url) == preparedOpeningUrl
            && (openingKey.empty() || QString::fromStdString(openingKey) == preparedOpeningKey);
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
        purgedOpenings.push_back({QString::fromStdString(extensionId),
                                  QString::fromStdString(connectionId),
                                  QString::fromStdString(leaseId)});
    }
    void setGaplessStopPending(bool pending) override
    {
        gaplessStopPending = pending;
        gaplessStopPendingHistory.push_back(pending);
        if (pending && commitOnSuppression) {
            preparedUrlAtSuppression = preparedUrls.last();
            commitOnSuppression = false;
            emit preparedTrackStarted();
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
        outputDevices.push_back(QString::fromStdString(device));
    }
    void setSourceIdentity(const std::string &stableMediaUri, const std::string &streamUrl) override
    {
        sourceIdentities.push_back({QString::fromStdString(stableMediaUri), QString::fromStdString(streamUrl)});
    }
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.isEmpty(); }
    std::int64_t position() const override { return positionMs; }
    std::int64_t duration() const override { return durationMs; }
    void fail() { m_state = State::Error; }
    void waitForOutput() { m_state = State::Buffering; }
    void onGaplessTrackAdvanced() override
    {
        if (!preparedUrls.isEmpty()) {
            m_source = preparedUrls.last();
        }
    }
    QString currentSource() const { return m_source; }
    void stabilizeGaplessHandoff() override
    {
        ++stabilizeCalls;
        if (commitOnStabilize) {
            commitOnStabilize = false;
            emit preparedTrackStarted();
        }
    }

    QVector<QString> playedUrls;
    QVector<QString> loadedPausedUrls;
    QVector<qint64> loadedPausedPositions;
    QVector<QString> preparedUrls;
    QString preparedUrlAtSuppression;
    QVector<OutputMode> outputModes;
    QVector<QString> outputDevices;
    QVector<QPair<QString, QString>> sourceIdentities;
    qint64 lastSeekMs = -1;
    double lastVolume = -1.0;
    qint64 positionMs = 0;
    qint64 durationMs = 0;
    int stopCalls = 0;
    int pauseCalls = 0;
    int stabilizeCalls = 0;
    bool gaplessStopPending = false;
    QVector<bool> gaplessStopPendingHistory;
    bool commitOnStabilize = false;
    bool commitOnSuppression = false;
    bool loadPausedLeavesStopped = false;
    bool simulateOpenings = false;
    QString preparedOpeningKey;
    QString preparedOpeningUrl;
    struct PurgeCall { QString extension, connection, lease; };
    QVector<PurgeCall> purgedOpenings;

private:
    quint64 m_timingAttempt = 0;
    QString m_source;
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
    QVector<Request> requests;
    QSet<Async::RequestId> cancelled;

    Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
    {
        requests.push_back({track, purpose, std::move(done)});
        return requests.size();
    }

    void cancel(Async::RequestId id) override { cancelled.insert(id); }

    void complete(int row, qint64 expiry = 0)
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

Track makeTrack(const QString &path)
{
    return makeTrack(path.toStdString());
}

std::vector<Track> makeTracks(const std::vector<std::string> &paths)
{
    std::vector<Track> tracks;
    for (const std::string &path : paths) {
        tracks.push_back(makeTrack(path));
    }
    return tracks;
}

std::vector<Track> makeTracks(std::initializer_list<const char *> paths)
{
    std::vector<Track> tracks;
    for (const char *path : paths) {
        tracks.push_back(makeTrack(std::string(path)));
    }
    return tracks;
}

std::vector<Track> makeTracks(const QStringList &paths)
{
    std::vector<Track> tracks;
    for (const QString &path : paths) {
        tracks.push_back(makeTrack(path.toStdString()));
    }
    return tracks;
}

} // namespace

class PlayerCoreTest final : public QObject {
    Q_OBJECT

private slots:
    void init();
    void playAtStartsTrackAndPreparesNext();
    void appendAndPlayJumpsToExistingEntry();
    void playTracksNextInsertsAfterCurrent();
    void queueMutationStabilizesAudibleSuccessorBeforeReordering();
    void removingCurrentAdvancesPlayback();
    void removingCurrentWhilePausedStaysPausedOnNext();
    void removingLastTrackClearsPlayback();
    void removalFiltersInvalidRowsAndMarksSuccessorAutomatic();
    void removingOtherRowDoesNotRepresentCurrentTrack();
    void clearKeepingCurrentDoesNotRepresentCurrentTrack();
    void unresolvableTrackSkipsWithoutLeavingOldAudio();
    void allUnresolvableRepeatQueueStops();
    void nextAtEndDoesNotRestartCurrent();
    void playControlsRestartCurrentAfterBackendError();
    void toggleWhileWaitingForOutputPauses();
    void gaplessAdvanceMovesIndexWithoutReveal();
    void finishedAtEndOfQueueStops();
    void trackFinishedEmittedOnBackendFinish();
    void trackFinishedEmittedOnGaplessAdvance();
    void backendFinishMarksNonGaplessAdvanceAutomatic();
    void explicitJumpCollapsesPlayNext();
    void clearKeepingCurrentKeepsOnlyCurrent();
    void metadataPatchUpdatesRowsWithoutQueueReset();
    void missingPatchUpdatesRowsWithoutQueueReset();
    void repeatAllWrapsAtEndOfQueue();
    void repeatAllGaplesslyPreparesFirstTrack();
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
    void preparedPullYieldsToShuffleModeChange();
    void preparedPullYieldsToMissingTrack();
    void providerInstalledAfterPreparingIsConsulted();
    void dsdTakeoverDefersThenStartsNatively();
    void deferredDsdTakeoverRestoresSavedPosition();
    void deferredDsdTakeoverWithoutAutoSeekLeavesTransportToCaller();
    void declinedDsdSkipsContiguousBlockUntilPlaybackStarts();
    void stopAfterStartsUnarmed();
    void stopAfterDeadlineExpiresAfterShortDuration();
    void stopAfterDeadlineArmsWhilePlaying();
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
    void installCountingLibraryProvider(QStringList &proposed);

    FakeBackend *m_backend = nullptr;   // owned by m_core
    std::unique_ptr<PlayerCore> m_core;
};

void PlayerCoreTest::init()
{
    qRegisterMetaType<QVector<int>>("QVector<int>");
    m_backend = new FakeBackend;
    m_core = std::make_unique<PlayerCore>(m_backend);
}

void PlayerCoreTest::playAtStartsTrackAndPreparesNext()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    muzaiten::test::NativeSignalSpy started(m_core.get()->currentTrackChanged);

    m_core->playAt(0);

    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_core->currentTrack().path, std::string("/a"));
    QCOMPARE(started.count(), 1);
    QCOMPARE(m_backend->playedUrls.size(), 1);
    QCOMPARE(m_backend->playedUrls.last(), fileUrl("/a"));
    // The gapless "next" buffer must point at the following queue row.
    QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/b"));
}

void PlayerCoreTest::appendAndPlayJumpsToExistingEntry()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);

    m_core->appendAndPlay(makeTrack("/b"));
    QCOMPARE(m_core->queue().size(), std::size_t(2));  // no duplicate appended
    QCOMPARE(m_core->queueIndex(), 1);

    muzaiten::test::NativeSignalSpy aboutToAdd(m_core.get()->aboutToAddTracks);
    m_core->appendAndPlay(makeTrack("/c"));
    QCOMPARE(aboutToAdd.count(), 1);
    QCOMPARE(m_core->queue().size(), std::size_t(3));
    QCOMPARE(m_core->queueIndex(), 2);
    QCOMPARE(m_core->currentTrack().path, std::string("/c"));

    auto selected = makeTrack("/original");
    selected.localFile = LocalFileIdentity{"file", 2, {}};
    auto restored = selected;
    restored.queueOccurrenceBody = {'r','e','s','t','o','r','e','d'};
    m_core->resetQueue({restored});
    m_core->setPathResolver([](const Track &entry) -> std::string {
        return entry.queueOccurrenceBody.empty() ? entry.path : std::string("/alternate");
    });
    m_core->appendAndPlay(selected);
    QCOMPARE(m_core->queue().size(), std::size_t(2));
    QCOMPARE(m_backend->playedUrls.last(), fileUrl(selected.path));
}

void PlayerCoreTest::playTracksNextInsertsAfterCurrent()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);

    m_core->playTracksNext(makeTracks({"/x", "/y"}));
    QCOMPARE(m_core->queue().size(), std::size_t(4));
    QCOMPARE(m_core->queue().at(1).path, std::string("/x"));
    QCOMPARE(m_core->queue().at(2).path, std::string("/y"));
    QCOMPARE(m_core->playNextInsertIndex(), 3);
    // A second batch lands after the first (batch ordering is preserved).
    m_core->playTracksNext(makeTracks({"/z"}));
    QCOMPARE(m_core->queue().at(3).path, std::string("/z"));
    QCOMPARE(m_core->playNextInsertIndex(), 4);
    // The prepared next must follow the new order.
    QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/x"));
}

void PlayerCoreTest::queueMutationStabilizesAudibleSuccessorBeforeReordering()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(0);
    m_backend->commitOnStabilize = true;

    m_core->playTracksNext(makeTracks({"/x"}));

    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->queue().at(2).path, std::string("/x"));
    QVERIFY(m_backend->stabilizeCalls > 0);
}

void PlayerCoreTest::removingCurrentAdvancesPlayback()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);  // playing /b
    QCOMPARE(m_backend->playedUrls.last(), fileUrl("/b"));

    muzaiten::test::NativeSignalSpy changed(m_core.get()->currentTrackChanged);
    m_core->removeRows({1});  // remove the track that's playing

    QCOMPARE(m_core->queue().size(), std::size_t(2));
    QCOMPARE(m_core->queueIndex(), 1);
    // It advances onto and plays the successor (/c) rather than leaving the
    // removed /b audio playing.
    QCOMPARE(m_core->currentTrack().path, std::string("/c"));
    QCOMPARE(m_backend->playedUrls.last(), fileUrl("/c"));
    QCOMPARE(changed.last().at(0).value<Track>().path, std::string("/c"));
    QCOMPARE(changed.last().at(1).toBool(), true);  // new track playing → scrobbler notified
}

void PlayerCoreTest::removingCurrentWhilePausedStaysPausedOnNext()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);
    m_core->togglePlayPause();  // pause on /b
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Paused);

    m_core->removeRows({1});
    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->currentTrack().path, std::string("/c"));
    // Stay paused, but on the new current so the backend source matches the queue.
    QCOMPARE(m_backend->loadedPausedUrls.last(), fileUrl("/c"));
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Paused);
}

void PlayerCoreTest::removingLastTrackClearsPlayback()
{
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);

    muzaiten::test::NativeSignalSpy cleared(m_core.get()->playbackCleared);
    m_core->removeRows({0});
    QVERIFY(m_core->queue().empty());
    QCOMPARE(m_core->queueIndex(), -1);
    QVERIFY(m_core->currentTrack().path.empty());
    QCOMPARE(cleared.count(), 1);
    QVERIFY(m_backend->stopCalls > 0);
}

void PlayerCoreTest::removalFiltersInvalidRowsAndMarksSuccessorAutomatic()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);
    muzaiten::test::NativeSignalSpy indexChanged(m_core.get()->currentIndexChanged);

    m_core->removeRows({-1, 1, 99});

    QCOMPARE(m_core->queue().size(), std::size_t(2));
    QCOMPARE(m_core->currentTrack().path, std::string("/c"));
    QCOMPARE(indexChanged.count(), 1);
    QCOMPARE(indexChanged.first().at(0).toInt(), 1);
    QCOMPARE(indexChanged.first().at(1).toBool(), false);
}

void PlayerCoreTest::removingOtherRowDoesNotRepresentCurrentTrack()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);
    muzaiten::test::NativeSignalSpy represented(m_core.get()->currentTrackChanged);

    m_core->removeRows({0});

    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
    QCOMPARE(represented.count(), 0);
}

void PlayerCoreTest::clearKeepingCurrentDoesNotRepresentCurrentTrack()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);
    muzaiten::test::NativeSignalSpy represented(m_core.get()->currentTrackChanged);

    m_core->clearKeepingCurrent();

    QCOMPARE(m_core->queue().size(), std::size_t(1));
    QCOMPARE(m_core->queue().front().path, std::string("/b"));
    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(represented.count(), 0);
}

void PlayerCoreTest::unresolvableTrackSkipsWithoutLeavingOldAudio()
{
    m_core->resetQueue(makeTracks({"/a", "/missing", "/c"}));
    m_core->setPathResolver([](const Track &track) -> std::string {
        return track.path == "/missing" ? std::string() : track.path;
    });
    m_core->playAt(0);

    muzaiten::test::NativeSignalSpy unresolvable(m_core.get()->trackUnresolvable);
    m_core->playAt(1);

    QCOMPARE(unresolvable.count(), 1);
    QCOMPARE(unresolvable.first().at(0).value<Track>().path, std::string("/missing"));
    QCOMPARE(m_core->queueIndex(), 2);
    QCOMPARE(m_core->currentTrack().path, std::string("/c"));
    QCOMPARE(m_backend->playedUrls.last(), fileUrl("/c"));
}

void PlayerCoreTest::allUnresolvableRepeatQueueStops()
{
    m_core->resetQueue(makeTracks({"/missing-a", "/missing-b"}));
    m_core->setPathResolver([](const Track &) -> std::string { return {}; });
    m_core->setRepeatMode(RepeatMode::All);

    m_core->playAt(0);

    QVERIFY(m_backend->playedUrls.isEmpty());
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
    QCOMPARE(m_backend->stopCalls, 1);
}

void PlayerCoreTest::nextAtEndDoesNotRestartCurrent()
{
    m_core->resetQueue(makeTracks({"/only"}));
    m_core->playAt(0);
    const qsizetype playsBefore = m_backend->playedUrls.size();

    m_core->next();

    QCOMPARE(m_backend->playedUrls.size(), playsBefore);
    QCOMPARE(m_core->queueIndex(), 0);
}

void PlayerCoreTest::playControlsRestartCurrentAfterBackendError()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    QCOMPARE(m_backend->playedUrls.size(), 1);

    m_backend->fail();
    m_core->play();
    QCOMPARE(m_backend->playedUrls.size(), 2);
    QCOMPARE(m_backend->playedUrls.last(), fileUrl("/a"));

    m_backend->fail();
    m_core->togglePlayPause();
    QCOMPARE(m_backend->playedUrls.size(), 3);
    QCOMPARE(m_backend->playedUrls.last(), fileUrl("/a"));
}

void PlayerCoreTest::toggleWhileWaitingForOutputPauses()
{
    // Buffering carries an intent to play; toggling must withdraw it rather
    // than ask the backend to resume again.
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);
    m_backend->waitForOutput();
    m_core->togglePlayPause();
    QCOMPARE(m_backend->pauseCalls, 1);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    QCOMPARE(m_backend->playedUrls.size(), 1);
}

void PlayerCoreTest::gaplessAdvanceMovesIndexWithoutReveal()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);

    muzaiten::test::NativeSignalSpy indexChanged(m_core.get()->currentIndexChanged);
    muzaiten::test::NativeSignalSpy started(m_core.get()->currentTrackChanged);
    emit m_backend->preparedTrackStarted();

    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
    QCOMPARE(indexChanged.count(), 1);
    QCOMPARE(indexChanged.last().at(1).toBool(), false);  // not user-initiated
    QCOMPARE(started.count(), 1);
    QCOMPARE(started.last().at(1).toBool(), true);  // scrobbler notified
    // End of queue: prepared next cleared.
    QCOMPARE(m_backend->preparedUrls.last(), QString());
}

void PlayerCoreTest::finishedAtEndOfQueueStops()
{
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);

    const int stopsBefore = m_backend->stopCalls;
    emit m_backend->finished();
    QCOMPARE(m_backend->stopCalls, stopsBefore + 1);
    QCOMPARE(m_core->queueIndex(), 0);  // queue position survives end-of-queue

    // With more rows, finished advances instead.
    m_core->resetQueue(makeTracks({"/a", "/b"}), 0, 1);
    emit m_backend->finished();
    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_backend->playedUrls.last(), fileUrl("/b"));
}

void PlayerCoreTest::trackFinishedEmittedOnBackendFinish()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}), 0, 1);
    m_core->playAt(0);

    muzaiten::test::NativeSignalSpy finished(m_core.get()->trackFinished);
    emit m_backend->finished();   // /a played out; auto-advance to /b

    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.last().at(0).value<Track>().path, std::string("/a"));
    QCOMPARE(m_core->currentTrack().path, std::string("/b"));

    // End-of-queue finish (no successor) still reports the outgoing track ended.
    finished.clear();
    emit m_backend->finished();
    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.last().at(0).value<Track>().path, std::string("/b"));
}

void PlayerCoreTest::trackFinishedEmittedOnGaplessAdvance()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);

    muzaiten::test::NativeSignalSpy finished(m_core.get()->trackFinished);
    emit m_backend->preparedTrackStarted();   // gapless takeover; finished() never fires

    QCOMPARE(finished.count(), 1);
    QCOMPARE(finished.last().at(0).value<Track>().path, std::string("/a"));
    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
}

void PlayerCoreTest::backendFinishMarksNonGaplessAdvanceAutomatic()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    muzaiten::test::NativeSignalSpy indexChanged(m_core.get()->currentIndexChanged);

    emit m_backend->finished();

    QCOMPARE(indexChanged.count(), 1);
    QCOMPARE(indexChanged.first().at(0).toInt(), 1);
    QCOMPARE(indexChanged.first().at(1).toBool(), false);

    indexChanged.clear();
    m_core->next();
    QCOMPARE(indexChanged.count(), 0); // final-row Next is a no-op

    m_core->playAt(0);
    indexChanged.clear();
    m_core->next();
    QCOMPARE(indexChanged.count(), 1);
    QCOMPARE(indexChanged.first().at(0).toInt(), 1);
    QCOMPARE(indexChanged.first().at(1).toBool(), true);
}

void PlayerCoreTest::explicitJumpCollapsesPlayNext()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d"}));
    m_core->playAt(0);
    m_core->playTracksNext(makeTracks({"/x"}));
    QCOMPARE(m_core->playNextInsertIndex(), 2);

    m_core->playAt(3, true, false, /*explicitJump=*/true);
    QCOMPARE(m_core->playNextInsertIndex(), 4);
}

void PlayerCoreTest::clearKeepingCurrentKeepsOnlyCurrent()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);

    m_core->clearKeepingCurrent();
    QCOMPARE(m_core->queue().size(), std::size_t(1));
    QCOMPARE(m_core->queue().front().path, std::string("/b"));
    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
}

void PlayerCoreTest::metadataPatchUpdatesRowsWithoutQueueReset()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);

    muzaiten::test::NativeSignalSpy queueReset(m_core.get()->queueChanged);
    muzaiten::test::NativeSignalSpy rowsChanged(m_core.get()->queueTracksChanged);
    muzaiten::test::NativeSignalSpy currentUpdated(m_core.get()->currentTrackUpdated);

    Track patched = makeTrack(QStringLiteral("/b"));
    patched.title = "patched b";
    m_core->patchTracksFromMetadata({patched});

    QCOMPARE(queueReset.count(), 0);
    QCOMPARE(rowsChanged.count(), 1);
    QCOMPARE(rowsChanged.first().at(0).value<QVector<int>>(), QVector<int>{1});
    QCOMPARE(currentUpdated.count(), 0);
    QCOMPARE(m_core->queue().at(1).title, std::string("patched b"));

    patched = makeTrack(QStringLiteral("/a"));
    patched.title = "patched a";
    m_core->patchTracksFromMetadata({patched});

    QCOMPARE(queueReset.count(), 0);
    QCOMPARE(rowsChanged.count(), 2);
    QCOMPARE(rowsChanged.last().at(0).value<QVector<int>>(), QVector<int>{0});
    QCOMPARE(currentUpdated.count(), 1);
    QCOMPARE(currentUpdated.last().at(0).value<Track>().title, std::string("patched a"));
}

void PlayerCoreTest::missingPatchUpdatesRowsWithoutQueueReset()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);

    muzaiten::test::NativeSignalSpy queueReset(m_core.get()->queueChanged);
    muzaiten::test::NativeSignalSpy rowsChanged(m_core.get()->queueTracksChanged);
    muzaiten::test::NativeSignalSpy currentUpdated(m_core.get()->currentTrackUpdated);

    m_core->markTracksMissing({"/a", "/b"});

    QCOMPARE(queueReset.count(), 0);
    QCOMPARE(rowsChanged.count(), 1);
    QCOMPARE(rowsChanged.first().at(0).value<QVector<int>>(), QVector<int>({0, 1}));
    QVERIFY(m_core->queue().at(0).missing);
    QVERIFY(m_core->queue().at(1).missing);
    QVERIFY(m_core->currentTrack().missing);
    QCOMPARE(currentUpdated.count(), 1);
}

void PlayerCoreTest::repeatAllWrapsAtEndOfQueue()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setRepeatMode(RepeatMode::All);
    m_core->playAt(1);

    // Auto-advance past the last track wraps to the first.
    emit m_backend->finished();
    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_core->currentTrack().path, std::string("/a"));

    // A manual Next on the last track wraps too.
    m_core->playAt(1);
    m_core->next();
    QCOMPARE(m_core->queueIndex(), 0);
}

void PlayerCoreTest::repeatAllGaplesslyPreparesFirstTrack()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setRepeatMode(RepeatMode::All);
    m_core->playAt(1);
    // On the last track the gapless buffer points at the wrap target.
    QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/a"));

    emit m_backend->preparedTrackStarted();
    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_core->currentTrack().path, std::string("/a"));
}

void PlayerCoreTest::repeatOneReplaysCurrentTrack()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setRepeatMode(RepeatMode::One);
    m_core->playAt(0);
    // Repeat-one does not gaplessly preload anything.
    QCOMPARE(m_backend->preparedUrls.last(), QString());

    const int playsBefore = m_backend->playedUrls.size();
    emit m_backend->finished();
    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_backend->playedUrls.size(), playsBefore + 1);
    QCOMPARE(m_backend->playedUrls.last(), fileUrl("/a"));

    // A manual Next still moves on rather than re-looping.
    m_core->next();
    QCOMPARE(m_core->queueIndex(), 1);
}

void PlayerCoreTest::shuffleVisitsEveryTrackOnceThenStops()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->playAt(0);

    // Only one unvisited track remains, so the pick is deterministic.
    m_core->next();
    QCOMPARE(m_core->queueIndex(), 1);

    // Both tracks have played and repeat is off: Next is a no-op.
    m_core->next();
    QCOMPARE(m_core->queueIndex(), 1);
}

void PlayerCoreTest::shufflePreviousRetracesHistory()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->playAt(0);

    m_core->next();
    const int second = m_core->queueIndex();
    QVERIFY(second != 0);

    // Previous walks the shuffle history back to the starting track.
    m_core->previous();
    QCOMPARE(m_core->queueIndex(), 0);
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
    QVERIFY(first != 0);
    QVERIFY(second != first);

    // Retrace all the way back to the starting track.
    m_core->previous();
    QCOMPARE(m_core->queueIndex(), first);
    m_core->previous();
    QCOMPARE(m_core->queueIndex(), 0);

    // Next now replays the exact same forward order it just retraced, rather than
    // re-rolling a fresh shuffle pick: shuffle navigation is linear in memory.
    m_core->next();
    QCOMPARE(m_core->queueIndex(), first);
    m_core->next();
    QCOMPARE(m_core->queueIndex(), second);
}

void PlayerCoreTest::shuffleManualPickRefreshesBucketAndPreservesPrevious()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->playAt(0);
    m_core->next();
    QCOMPARE(m_core->queueIndex(), 1);

    // Exhausted before the manual pick: without a bucket refresh, this would
    // leave no eligible next track.
    m_core->playAt(0, true, false, /*explicitJump=*/true);
    QCOMPARE(m_core->queueIndex(), 0);
    m_core->next();
    QCOMPARE(m_core->queueIndex(), 1);

    // The manual pick also becomes a normal navigation step for Previous.
    m_core->playAt(0, true, false, /*explicitJump=*/true);
    m_core->previous();
    QCOMPARE(m_core->queueIndex(), 1);
}

void PlayerCoreTest::shuffleAppendAndPlayRefreshesBucket()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->playAt(0);
    m_core->next();
    QCOMPARE(m_core->queueIndex(), 1);

    m_core->appendAndPlay(makeTrack("/a"));
    QCOMPARE(m_core->queue().size(), std::size_t(2));
    QCOMPARE(m_core->queueIndex(), 0);
    m_core->next();
    QCOMPARE(m_core->queueIndex(), 1);

    m_core->appendAndPlay(makeTrack("/c"));
    QCOMPARE(m_core->queue().size(), std::size_t(3));
    QCOMPARE(m_core->queueIndex(), 2);
    m_core->next();
    QVERIFY(m_core->queueIndex() != 2);
}

void PlayerCoreTest::shuffleBackwardJumpDoesNotBadgePlayNext()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d"}));
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->playAt(0);
    // Under shuffle the next track is a random/remembered pick, not the row after
    // current, so the play-next region is meaningless and must stay collapsed:
    // every move keeps it at current+1 so no skipped-over rows are badged.
    QCOMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 1);

    m_core->next();
    QCOMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 1);
    m_core->next();
    QCOMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 1);

    // Retracing backward must not leave a stale region spanning the skipped rows.
    m_core->previous();
    QCOMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 1);
    m_core->previous();
    QCOMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 1);
}

void PlayerCoreTest::linearPreviousDoesNotBadgeDepartedRowAsPlayNext()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);  // playing /b, empty play-next region ends at row 2
    QCOMPARE(m_core->playNextInsertIndex(), 2);

    // Stepping back to /a used to keep the old boundary (2), turning the just
    // departed /b — region [1, 2) — into a spurious "play next" badge.
    m_core->previous();
    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 1);

    // Same with a real pending play-next batch: Previous is a manual move, so
    // like an explicit jump it clears the batch instead of mis-spanning it.
    m_core->playAt(1);
    m_core->playTracksNext(makeTracks({"/x"}));
    QCOMPARE(m_core->playNextInsertIndex(), 3);
    m_core->previous();
    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_core->playNextInsertIndex(), m_core->queueIndex() + 1);
}

void PlayerCoreTest::previousAndDirectJumpEmitNavigationSignal()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(1);

    // The signal fires before the outgoing track's play event is finalized so
    // telemetry can classify Back as navigation rather than rejection.
    muzaiten::test::NativeSignalSpy navigation(m_core.get()->aboutToNavigateWithoutRejecting);
    m_core->previous();
    QCOMPARE(navigation.count(), 1);
    m_core->next();
    QCOMPARE(navigation.count(), 1);
    m_core->playAt(1, true, false, /*explicitJump=*/true);
    QCOMPARE(navigation.count(), 2);
}

void PlayerCoreTest::libraryShuffleInjectsLibraryTrack()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setRandomTrackProvider([](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack(QStringLiteral("/lib"))};
    });
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);  // always inject
    m_core->playAt(0);

    // A library injection is the player's own pick, not a user edit: it must
    // announce itself via aboutToInjectLibraryTrack so a playlist-backed queue
    // can keep it queue-only, and must NOT fire the user-add aboutToAddTracks.
    muzaiten::test::NativeSignalSpy injected(m_core.get()->aboutToInjectLibraryTrack);
    muzaiten::test::NativeSignalSpy userAdd(m_core.get()->aboutToAddTracks);

    m_core->next();
    QCOMPARE(m_core->queue().size(), std::size_t(3));
    QCOMPARE(m_core->queue().back().path, std::string("/lib"));
    QCOMPARE(m_core->currentTrack().path, std::string("/lib"));
    QCOMPARE(m_backend->playedUrls.last(), fileUrl("/lib"));
    QCOMPARE(injected.count(), 1);
    QCOMPARE(injected.first().first().value<Track>().path, std::string("/lib"));
    QCOMPARE(userAdd.count(), 0);
}

void PlayerCoreTest::radioShuffleAtPercent100InjectsRadioProviderTrack()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    int radioCalls = 0;
    m_core->setRadioProvider([&radioCalls](int, const std::unordered_set<std::string> &) {
        ++radioCalls;
        return std::vector<Track>{makeTrack(QStringLiteral("/radio"))};
    });
    m_core->setShuffleMode(ShuffleMode::Radio);
    m_core->setRadioShufflePercent(100);
    m_core->playAt(0);

    muzaiten::test::NativeSignalSpy injected(m_core.get()->aboutToInjectLibraryTrack);
    muzaiten::test::NativeSignalSpy userAdd(m_core.get()->aboutToAddTracks);

    m_core->next();
    QVERIFY(radioCalls > 0);
    QCOMPARE(m_core->queue().size(), std::size_t(3));
    QCOMPARE(m_core->queue().back().path, std::string("/radio"));
    QCOMPARE(m_core->currentTrack().path, std::string("/radio"));
    QCOMPARE(injected.count(), 1);
    QCOMPARE(userAdd.count(), 0);
    QVERIFY(!m_core->radioActive());
}

void PlayerCoreTest::radioShuffleAtPercent0UsesQueueShuffle()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    int radioCalls = 0;
    m_core->setRadioProvider([&radioCalls](int, const std::unordered_set<std::string> &) {
        ++radioCalls;
        return std::vector<Track>{makeTrack(QStringLiteral("/radio"))};
    });
    m_core->setShuffleMode(ShuffleMode::Radio);
    m_core->setRadioShufflePercent(0);
    m_core->playAt(0);

    m_core->next();
    QCOMPARE(radioCalls, 0);
    QCOMPARE(m_core->queue().size(), std::size_t(3));
    QVERIFY(m_core->currentTrack().path == QStringLiteral("/b")
            || m_core->currentTrack().path == QStringLiteral("/c"));
}

void PlayerCoreTest::explicitRadioActiveTakesPrecedenceOverRadioShuffleRoll()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    int radioCalls = 0;
    m_core->setRadioProvider([&radioCalls](int, const std::unordered_set<std::string> &) {
        ++radioCalls;
        return std::vector<Track>{makeTrack(QStringLiteral("/radio"))};
    });
    m_core->setShuffleMode(ShuffleMode::Radio);
    m_core->setRadioShufflePercent(100);
    m_core->setRadioActive(true);
    m_core->playAt(0);

    m_core->next();
    QCOMPARE(m_core->queue().size(), std::size_t(2));
    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
    QVERIFY(m_core->radioActive());
}

void PlayerCoreTest::dsdTakeoverDefersThenStartsNatively()
{
    Track dsd = makeTrack(QStringLiteral("/music/test.dsf"));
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
    muzaiten::test::NativeSignalSpy requested(m_core.get()->dsdTakeoverRequested);
    muzaiten::test::NativeSignalSpy started(m_core.get()->currentTrackChanged);

    m_core->playAt(0);

    QCOMPARE(requested.count(), 1);
    QCOMPARE(started.count(), 0);
    QVERIFY(m_backend->playedUrls.isEmpty());
    QCOMPARE(m_backend->stopCalls, 1);

    m_core->resolveDsdTakeover(true);

    QCOMPARE(started.count(), 1);
    QCOMPARE(m_backend->playedUrls.last(), fileUrl(dsd.path));
    QCOMPARE(m_backend->outputModes.last(), PlaybackBackend::OutputMode::NativeDsd);
    QCOMPARE(m_backend->outputDevices.last(), QStringLiteral("hw:3"));
}

void PlayerCoreTest::deferredDsdTakeoverRestoresSavedPosition()
{
    Track dsd = makeTrack(QStringLiteral("/music/restore.dsf"));
    dsd.codec = "dsf";
    m_core->resetQueue({dsd});
    m_core->setPlaybackStartPlanner([](const Track &) {
        PlayerCore::PlaybackStartPlan plan;
        plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
        plan.device = "hw:999";
        return plan;
    });

    m_core->playAt(0, false, true, false);
    QVERIFY(m_core->setPendingDsdResumePosition(42000));
    const auto pending = m_core->pendingDsdTakeoverRequest();
    QVERIFY(pending.has_value());
    QCOMPARE(pending->track.path, dsd.path);
    QCOMPARE(pending->resumePositionMs, qint64{42000});
    QCOMPARE(m_backend->lastSeekMs, qint64{-1});

    m_core->resolveDsdTakeover(true);
    QCOMPARE(m_backend->loadedPausedUrls.size(), 1);
    QCOMPARE(m_backend->lastSeekMs, qint64{-1});
    QTRY_COMPARE_WITH_TIMEOUT(m_backend->lastSeekMs, qint64{42000}, 1000);
    QVERIFY(!m_core->pendingDsdTakeoverRequest().has_value());
}

void PlayerCoreTest::deferredDsdTakeoverWithoutAutoSeekLeavesTransportToCaller()
{
    Track dsd = makeTrack(QStringLiteral("/music/restore-external.dsf"));
    dsd.codec = "dsf";
    m_core->resetQueue({dsd});
    m_core->setPlaybackStartPlanner([](const Track &) {
        PlayerCore::PlaybackStartPlan plan;
        plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
        plan.device = "hw:999";
        return plan;
    });

    m_core->playAt(0, false, true, false);
    QVERIFY(m_core->setPendingDsdResumePosition(42000, /*seekOnResolve=*/false));
    const auto pending = m_core->pendingDsdTakeoverRequest();
    QVERIFY(pending.has_value());
    QCOMPARE(pending->resumePositionMs, qint64{42000});

    m_core->resolveDsdTakeover(true);
    QCOMPARE(m_backend->loadedPausedUrls.size(), 1);
    const quint64 requestsAfterStart = m_backend->transportRequests();
    QTest::qWait(350);
    QCOMPARE(m_backend->lastSeekMs, qint64{-1});
    QCOMPARE(m_backend->transportRequests(), requestsAfterStart);
}

void PlayerCoreTest::declinedDsdSkipsContiguousBlockUntilPlaybackStarts()
{
    Track first = makeTrack(QStringLiteral("/music/one.dsf"));
    first.codec = "dsf";
    Track second = makeTrack(QStringLiteral("/music/two.dff"));
    second.codec = "dff";
    Track pcm = makeTrack(QStringLiteral("/music/three.flac"));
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
    muzaiten::test::NativeSignalSpy requested(m_core.get()->dsdTakeoverRequested);
    muzaiten::test::NativeSignalSpy skipped(m_core.get()->trackStartSkipped);

    m_core->playAt(0);
    m_core->resolveDsdTakeover(false);

    QCOMPARE(requested.count(), 1);
    QCOMPARE(skipped.count(), 2);
    QCOMPARE(m_core->queueIndex(), 2);
    QCOMPARE(m_backend->playedUrls.last(), fileUrl(pcm.path));
    QCOMPARE(m_backend->outputModes.last(), PlaybackBackend::OutputMode::Normal);

    // The suppression ends only after an actual successful playback transition.
    emit m_backend->stateChanged(PlaybackBackend::State::Playing);
    m_core->playAt(1);
    QCOMPARE(requested.count(), 2);
}

void PlayerCoreTest::declinedDsdUnderRepeatAllStopsInsteadOfLooping()
{
    // Every row is DSD and the takeover is declined, so the block-skip suppresses
    // them all. Repeat All would otherwise hand decideAutoNext() an endless supply
    // of rows; the skip cascade must terminate (and not recurse a frame per row).
    Track a = makeTrack(QStringLiteral("/music/a.dsf"));
    a.codec = "dsf";
    Track b = makeTrack(QStringLiteral("/music/b.dsf"));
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

    QVERIFY(m_backend->playedUrls.isEmpty());
    QVERIFY(m_backend->stopCalls > 0);
}

void PlayerCoreTest::stopAfterStartsUnarmed()
{
    const PlayerCore::StopAfterStatus status = m_core->stopAfterStatus();
    QCOMPARE(status.mode, PlayerCore::StopAfterMode::None);
    QCOMPARE(status.remainingMs, 0);
    QCOMPARE(status.remainingCompletions, 0);
}

void PlayerCoreTest::stopAfterDeadlineExpiresAfterShortDuration()
{
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);
    m_backend->positionMs = 321;
    muzaiten::test::NativeSignalSpy triggered(m_core.get()->stopAfterTriggered);

    m_core->armStopAfterDuration(std::chrono::milliseconds{1100});
    QTest::qWait(100);
    QCOMPARE(triggered.count(), 0);

    QTRY_COMPARE_WITH_TIMEOUT(triggered.count(), 1, 3000);
    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    QCOMPARE(m_backend->pauseCalls, 1);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    QVERIFY(m_backend->hasSource());
    QCOMPARE(m_backend->position(), 321);
}

void PlayerCoreTest::stopAfterDeadlineArmsWhilePlaying()
{
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);

    m_core->armStopAfterMinutes(0);

    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::Deadline);
    QVERIFY(m_core->stopAfterStatus().remainingMs >= 59000);
    QVERIFY(m_backend->gaplessStopPending == false);
}

void PlayerCoreTest::stopAfterDeadlineArmsWhilePaused()
{
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);
    m_core->togglePlayPause();

    m_core->armStopAfterMinutes(1441);

    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::Deadline);
    QVERIFY(m_core->stopAfterStatus().remainingMs <= 1440 * 60 * 1000);
    QVERIFY(m_core->stopAfterStatus().remainingMs >= 1439 * 60 * 1000);
}

void PlayerCoreTest::stopAfterDeadlineDisarmsAtQueueExhaustion()
{
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);
    m_core->armStopAfterMinutes(1);
    const int stopsBefore = m_backend->stopCalls;

    emit m_backend->finished();

    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    QCOMPARE(m_backend->stopCalls, stopsBefore + 1);
}

void PlayerCoreTest::stopAfterPauseDoesNotDisarm()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(2);

    m_core->togglePlayPause();

    const PlayerCore::StopAfterStatus status = m_core->stopAfterStatus();
    QCOMPARE(status.mode, PlayerCore::StopAfterMode::NaturalCompletions);
    QCOMPARE(status.remainingCompletions, 2);
}

void PlayerCoreTest::stopAfterReplacementAfterFinalConditionDoesNotTrigger()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(1);
    m_backend->commitOnStabilize = true;
    muzaiten::test::NativeSignalSpy triggered(m_core.get()->stopAfterTriggered);

    m_core->armStopAfterCompletions(3);

    QCOMPARE(triggered.count(), 0);
    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::NaturalCompletions);
    QCOMPARE(m_core->stopAfterStatus().remainingCompletions, 3);
    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);
}

void PlayerCoreTest::stopAfterReplacementAndCancellationRestorePreparation()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(1);
    QVERIFY(m_backend->gaplessStopPending);
    QCOMPARE(m_backend->preparedUrls.last(), QString());

    m_core->armStopAfterMinutes(1);
    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::Deadline);
    QVERIFY(!m_backend->gaplessStopPending);
    QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/b"));

    m_core->cancelStopAfter();
    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    QVERIFY(!m_backend->gaplessStopPending);
    QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/b"));
}

void PlayerCoreTest::stopAfterManualStopDisarms()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(2);
    const int stopsBefore = m_backend->stopCalls;

    m_core->stop();

    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    QCOMPARE(m_backend->stopCalls, stopsBefore + 1);
    QVERIFY(!m_backend->hasSource());
    QVERIFY(!m_backend->gaplessStopPending);
}

void PlayerCoreTest::stopAfterManualNavigationDoesNotDecrement()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(3);

    m_core->next();
    QCOMPARE(m_core->stopAfterStatus().remainingCompletions, 3);
    m_core->previous();
    QCOMPARE(m_core->stopAfterStatus().remainingCompletions, 3);
    m_core->playAt(2, true, false, /*explicitJump=*/true);
    QCOMPARE(m_core->stopAfterStatus().remainingCompletions, 3);

    m_core->removeRows({1});
    QCOMPARE(m_core->stopAfterStatus().remainingCompletions, 3);
}

void PlayerCoreTest::stopAfterBackendFinishConsumesOnce()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(2);

    emit m_backend->finished();

    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::NaturalCompletions);
    QCOMPARE(m_core->stopAfterStatus().remainingCompletions, 1);
    QCOMPARE(m_core->queueIndex(), 1);
}

void PlayerCoreTest::stopAfterGaplessAdvanceConsumesOnce()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(2);

    emit m_backend->preparedTrackStarted();

    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::NaturalCompletions);
    QCOMPARE(m_core->stopAfterStatus().remainingCompletions, 1);
    QCOMPARE(m_core->queueIndex(), 1);
    QVERIFY(m_backend->gaplessStopPending);
}

void PlayerCoreTest::stopAfterFinalGaplessAdvancePausesActualRow()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(0);
    muzaiten::test::NativeSignalSpy currentChanged(m_core.get()->currentTrackChanged);
    muzaiten::test::NativeSignalSpy triggered(m_core.get()->stopAfterTriggered);

    m_core->armStopAfterCompletions(1);
    emit m_backend->preparedTrackStarted();

    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    QCOMPARE(m_backend->pauseCalls, 1);
    QCOMPARE(triggered.count(), 1);
    QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/c"));
    QCOMPARE(currentChanged.last().at(0).value<Track>().path, std::string("/b"));
    QCOMPARE(currentChanged.last().at(1).toBool(), false);

    currentChanged.clear();
    m_core->play();

    QCOMPARE(currentChanged.count(), 1);
    QCOMPARE(currentChanged.last().at(0).value<Track>().path, std::string("/b"));
    QCOMPARE(currentChanged.last().at(1).toBool(), true);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);
}

void PlayerCoreTest::stagedStartResumesStoppedSourceViaToggle()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_backend->loadPausedLeavesStopped = true;
    muzaiten::test::NativeSignalSpy currentChanged(m_core.get()->currentTrackChanged);

    m_core->armStopAfterCompletions(1);
    emit m_backend->finished();

    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
    QCOMPARE(currentChanged.last().at(1).toBool(), false);

    currentChanged.clear();
    m_core->togglePlayPause();

    QCOMPARE(currentChanged.count(), 1);
    QCOMPARE(currentChanged.last().at(0).value<Track>().path, std::string("/b"));
    QCOMPARE(currentChanged.last().at(1).toBool(), true);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);
}

void PlayerCoreTest::pausedSilentStartDoesNotNotifyOnPlay()
{
    m_core->resetQueue(makeTracks({"/a"}));
    muzaiten::test::NativeSignalSpy currentChanged(m_core.get()->currentTrackChanged);

    m_core->playAt(0, /*notifyScrobbler=*/false, /*startPaused=*/true);
    QCOMPARE(currentChanged.count(), 1);
    QVERIFY(!currentChanged.last().at(1).toBool());
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    currentChanged.clear();

    m_core->play();

    QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);
    QCOMPARE(currentChanged.count(), 0);
}

void PlayerCoreTest::stagedStartSurvivesQueuePreservingMutations()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    muzaiten::test::NativeSignalSpy currentChanged(m_core.get()->currentTrackChanged);

    m_core->armStopAfterCompletions(1);
    emit m_backend->finished();
    currentChanged.clear();

    m_core->clearKeepingCurrent();
    m_core->play();

    QCOMPARE(currentChanged.count(), 1);
    QCOMPARE(currentChanged.last().at(0).value<Track>().path, std::string("/b"));
    QCOMPARE(currentChanged.last().at(1).toBool(), true);

    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(1);
    emit m_backend->finished();
    currentChanged.clear();

    m_core->resetQueue(makeTracks({"/a", "/b"}), 1, 2);
    m_core->play();

    QCOMPARE(currentChanged.count(), 1);
    QCOMPARE(currentChanged.last().at(0).value<Track>().path, std::string("/b"));
    QCOMPARE(currentChanged.last().at(1).toBool(), true);
}

void PlayerCoreTest::resetQueueChangedCurrentClearsStagedStart()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    muzaiten::test::NativeSignalSpy currentChanged(m_core.get()->currentTrackChanged);

    m_core->armStopAfterCompletions(1);
    emit m_backend->finished();
    currentChanged.clear();

    m_core->resetQueue(makeTracks({"/a", "/c"}), 1, 2);
    m_core->play();

    QCOMPARE(currentChanged.count(), 0);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);
}

void PlayerCoreTest::queueResetEmitsOnceOnlyForReset()
{
    muzaiten::test::NativeSignalSpy resetSpy(m_core.get()->queueReset);
    muzaiten::test::NativeSignalSpy changedSpy(m_core.get()->queueChanged);

    m_core->resetQueue(makeTracks({QStringLiteral("/a")}));
    QCOMPARE(resetSpy.count(), 1);
    QCOMPARE(changedSpy.count(), 0);

    m_core->appendTracks(makeTracks({QStringLiteral("/b")}));
    QCOMPARE(resetSpy.count(), 1);
    QCOMPARE(changedSpy.count(), 1);

    m_core->clearAll();
    QCOMPARE(resetSpy.count(), 1);
    QCOMPARE(changedSpy.count(), 2);

    m_core->resetQueue(makeTracks({QStringLiteral("/c")}));
    QCOMPARE(resetSpy.count(), 2);
}

void PlayerCoreTest::stopAfterOrdinaryPauseResumeDoesNotDuplicateNotification()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->playAt(0);
    muzaiten::test::NativeSignalSpy currentChanged(m_core.get()->currentTrackChanged);

    m_core->togglePlayPause();
    m_core->togglePlayPause();

    QCOMPARE(currentChanged.count(), 0);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);
}

void PlayerCoreTest::stopAfterManualNavigationClearsStagedNotification()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(0);
    muzaiten::test::NativeSignalSpy currentChanged(m_core.get()->currentTrackChanged);

    m_core->armStopAfterCompletions(1);
    emit m_backend->finished();

    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
    QCOMPARE(currentChanged.last().at(1).toBool(), false);

    currentChanged.clear();
    m_core->playAt(2, true, false, /*explicitJump=*/true);
    QCOMPARE(currentChanged.count(), 1);
    QCOMPARE(currentChanged.last().at(0).value<Track>().path, std::string("/c"));
    QCOMPARE(currentChanged.last().at(1).toBool(), true);

    m_core->play();
    QCOMPARE(currentChanged.count(), 1);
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
            return std::vector<Track>{makeTrack(QStringLiteral("/stale"))};
        }
        return std::vector<Track>{};
    });
    m_core->resetQueue(makeTracks({"/a"}), 0, 1);
    m_core->playAt(0);

    QVERIFY(reentered);
    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_core->currentTrack().path, std::string("/a"));
    QCOMPARE(m_backend->currentSource(), fileUrl("/a"));
    QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/b"));

    emit m_backend->preparedTrackStarted();

    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
    QCOMPARE(m_backend->currentSource(), fileUrl("/b"));
}

void PlayerCoreTest::stopAfterLateSuppressionCommitsPreparedShuffleRow()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->playAt(2);
    m_backend->commitOnSuppression = true;
    muzaiten::test::NativeSignalSpy triggered(m_core.get()->stopAfterTriggered);

    m_core->armStopAfterCompletions(1);

    QCOMPARE(triggered.count(), 1);
    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    QVERIFY(!m_backend->preparedUrlAtSuppression.isEmpty());
    QCOMPARE(m_core->currentTrack().path, QUrl(m_backend->preparedUrlAtSuppression).toLocalFile());
    const QString restoredPath = QUrl(m_backend->preparedUrlAtSuppression).toLocalFile() == QStringLiteral("/a")
        ? QStringLiteral("/b") : QStringLiteral("/a");
    QCOMPARE(m_backend->preparedUrls.last(), fileUrl(restoredPath));
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Paused);
}

void PlayerCoreTest::stopAfterRepeatOneCountsCompletions()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setRepeatMode(RepeatMode::One);
    m_core->playAt(0);
    m_core->armStopAfterCompletions(2);
    const int playsBefore = m_backend->playedUrls.size();

    emit m_backend->finished();
    QCOMPARE(m_core->stopAfterStatus().remainingCompletions, 1);
    QCOMPARE(m_backend->playedUrls.size(), playsBefore + 1);

    emit m_backend->finished();
    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    QCOMPARE(m_backend->playedUrls.size(), playsBefore + 1);
}

void PlayerCoreTest::stopAfterFinalRepeatOneStagesCurrentRow()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setRepeatMode(RepeatMode::One);
    m_core->playAt(0);
    muzaiten::test::NativeSignalSpy triggered(m_core.get()->stopAfterTriggered);
    const int stopsBefore = m_backend->stopCalls;

    m_core->armStopAfterCompletions(1);
    emit m_backend->finished();

    QCOMPARE(triggered.count(), 1);
    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_core->currentTrack().path, std::string("/a"));
    QCOMPARE(m_backend->loadedPausedUrls.last(), fileUrl("/a"));
    QCOMPARE(m_backend->loadedPausedPositions.last(), 0);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    QCOMPARE(m_backend->stopCalls, stopsBefore);
}

void PlayerCoreTest::stopAfterFinalCompletionStagesExistingRow()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->setRadioActive(true);
    m_core->playAt(0);
    QStringList queueBefore;
    for (const Track &track : m_core->queue()) {
        queueBefore.push_back(QString::fromStdString(track.path));
    }
    muzaiten::test::NativeSignalSpy currentChanged(m_core.get()->currentTrackChanged);
    const int outputModesBefore = m_backend->outputModes.size();

    m_core->armStopAfterCompletions(1);
    emit m_backend->finished();

    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    QStringList queueAfter;
    for (const Track &track : m_core->queue()) {
        queueAfter.push_back(QString::fromStdString(track.path));
    }
    QCOMPARE(queueAfter, queueBefore);
    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
    QCOMPARE(m_backend->loadedPausedUrls.last(), fileUrl("/b"));
    QCOMPARE(m_backend->loadedPausedPositions.last(), 0);
    QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/c"));
    QCOMPARE(m_backend->outputModes.size(), outputModesBefore + 1);
    QCOMPARE(m_backend->outputModes.last(), PlaybackBackend::OutputMode::Normal);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    QCOMPARE(currentChanged.last().at(0).value<Track>().path, std::string("/b"));
    QVERIFY(!currentChanged.last().at(1).toBool());

    currentChanged.clear();
    m_core->play();

    QCOMPARE(currentChanged.count(), 1);
    QCOMPARE(currentChanged.last().at(0).value<Track>().path, std::string("/b"));
    QVERIFY(currentChanged.last().at(1).toBool());
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);
    QVERIFY(m_core->radioActive());
}

void PlayerCoreTest::resetQueuePreservesDistinctOccurrences()
{
    auto rows = makeTracks({"/repeated", "/repeated", "/repeated", "/last"});
    rows[0].queueOccurrenceId = rows[1].queueOccurrenceId = "first";
    rows[1].queueOccurrenceBody = {'d','u','p','l','i','c','a','t','e'};
    rows[3].queueOccurrenceId = "last";
    m_core->resetQueue(rows, 1, 3);
    const auto &restored = m_core->queue();
    QCOMPARE(restored.size(), rows.size());
    QCOMPARE(restored[0].queueOccurrenceId, rows[0].queueOccurrenceId);
    QCOMPARE(restored[3].queueOccurrenceId, rows[3].queueOccurrenceId);
    QCOMPARE(restored[1].queueOccurrenceBody, rows[1].queueOccurrenceBody);
    QSet<QString> ids;
    for (qsizetype i = 0; i < restored.size(); ++i) {
        QCOMPARE(restored[i].path, rows[i].path);
        QVERIFY(!restored[i].queueOccurrenceId.empty());
        ids.insert(QString::fromStdString(restored[i].queueOccurrenceId));
    }
    QCOMPARE(ids.size(), rows.size());
    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->playNextInsertIndex(), 3);
}

void PlayerCoreTest::pendingPlayFollowsOccurrence()
{
    // A pending Play must start the same occurrence after its row shifts.
    // Rejects fencing the callback with the queue revision or original row.
    DeferredMediaResolver resolver;
    m_core->setMediaResolver(&resolver);
    const QScopeGuard detach([this] { m_core->setMediaResolver(nullptr); });
    const auto uri = MediaRef{"example.provider", "repeat"}.toUri();
    m_core->resetQueue(makeTracks({"/before", uri, uri, "/after"}));
    const auto id = m_core->queue().at(1).queueOccurrenceId;
    QVERIFY(id.starts_with("occurrence_"));
    QVERIFY(id != m_core->queue().at(2).queueOccurrenceId);
    m_core->appendTracks({m_core->queue().at(1)});
    QVERIFY(id != m_core->queue().back().queueOccurrenceId);
    m_core->playAt(1);
    QCOMPARE(resolver.requests.at(0).purpose, ResolvePurpose::Play);
    QCOMPARE(resolver.requests.at(0).track.queueOccurrenceId, id);
    m_core->appendTracks(makeTracks({"/another"}));
    m_core->removeRows({0});
    m_core->moveRows({3}, 0);
    QCOMPARE(m_core->queueIndex(), 1);
    QVERIFY(!resolver.cancelled.contains(1));
    resolver.complete(0);
    QCOMPARE(m_backend->playedUrls.size(), 1);
    QCOMPARE(m_core->currentTrack().queueOccurrenceId, id);
    QCOMPARE(m_core->currentOccurrenceId(), id);
    QVERIFY(m_core->playbackSessionGeneration() > 0);
}

void PlayerCoreTest::supersededPlayRejectsLateResolve()
{
    // Both removing the target and selecting another row revoke a pending Play.
    // A resolver that delivers after cancellation must leave the backend alone.
    DeferredMediaResolver resolver;
    m_core->setMediaResolver(&resolver);
    const QScopeGuard detach([this] { m_core->setMediaResolver(nullptr); });
    const auto uri = MediaRef{"example.provider", "late"}.toUri();
    m_core->resetQueue(makeTracks({uri, "/local", uri}));
    m_core->playAt(0);
    m_core->removeRows({0});
    QVERIFY(resolver.cancelled.contains(1));
    resolver.complete(0);
    QVERIFY(m_backend->playedUrls.isEmpty());

    m_core->playAt(1);
    const int pending = resolver.requests.size() - 1;
    m_core->playAt(0);
    QVERIFY(resolver.cancelled.contains(pending + 1));
    resolver.complete(pending);
    QCOMPARE(m_backend->playedUrls, QVector<QString>{fileUrl(QStringLiteral("/local"))});
}

void PlayerCoreTest::expiredPreparedLeaseResolvesAgain()
{
    // A service handle enters the safety window before the outgoing track
    // ends. The backend must receive only the explicitly resolved successor.
    DeferredMediaResolver resolver;
    qint64 now = QDateTime::currentMSecsSinceEpoch();
    m_core->setMediaResolver(&resolver);
    m_core->setClock([&] { return now; });
    const QScopeGuard detach([this] {
        m_core->setClock({});
        m_core->setMediaResolver(nullptr);
    });
    const auto uri = MediaRef{"example.provider", "next"}.toUri();
    m_core->resetQueue(makeTracks({"/local", uri}));
    m_core->playAt(0);
    QCOMPARE(resolver.requests.at(0).purpose, ResolvePurpose::PrepareNext);
    resolver.complete(0, now + 30250);
    QVERIFY(m_backend->preparedUrls.last().isEmpty());
    now += 260;
    emit m_backend->finished();
    QCOMPARE(resolver.requests.size(), 2);
    QCOMPARE(resolver.requests.at(1).purpose, ResolvePurpose::Revalidate);
    QCOMPARE(m_core->currentTrack().path, std::string("/local"));
    QCOMPARE(m_backend->playedUrls.size(), 1);
    resolver.complete(1);
    QCOMPARE(m_core->currentTrack().path, uri);
    QCOMPARE(m_backend->playedUrls.size(), 2);
}

void PlayerCoreTest::preparedQueueEditAndDeeperPushback()
{
    struct Resolver final : MediaResolver {
        QVector<ResolvePurpose> purposes;
        QVector<int> depths;
        QStringList issued, released;
        int maxDepth = 3;
        int nextId = 0;
        int reads = 0;
        Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
        {
            purposes.append(purpose);
            const int id = ++nextId;
            PlayableSource source;
            source.url = "http://127.0.0.1:9/" + std::to_string(id);
            source.local = false;
            source.extensionId = "example.provider";
            source.mediaPath = track.path;
            source.queueOccurrenceId = track.queueOccurrenceId;
            source.expiresAtMs = QDateTime::currentMSecsSinceEpoch() + 60000;
            source.representation.mode = StreamRepresentation::Mode::Ranged;
            source.representation.contentLength = 100000;
            source.representation.etag = "\"v1\"";
            source.lease = {source.extensionId, "lease-" + std::to_string(id),
                            track.queueOccurrenceId, "acct", 1, 1, source.expiresAtMs};
            source.connectionId = "acct";
            issued.append(QString::fromStdString(source.lease.leaseId));
            done({static_cast<Async::RequestId>(id), 0, Async::Status::Ok, source, {}});
            return static_cast<Async::RequestId>(id);
        }
        Async::RequestId prefetch(const Track &, int depth, const QualityPolicy &, Done done) override
        {
            depths.append(depth);
            done({0, 0, Async::Status::Failed, {}, {"capacity_exhausted", "Capacity full"}});
            return 0;
        }
        PrefetchLimits prefetchLimits(const Track &) const override { return {maxDepth, 0}; }
        std::optional<std::uint64_t> beginRead(const PlayableSource &, bool) override { return ++reads; }
        void endRead(const std::string &, std::uint64_t) override {}
        void releaseLease(const MediaLease &lease) override { released.append(QString::fromStdString(lease.leaseId)); }
        void cancel(Async::RequestId) override {}
    } resolver;
    const QScopeGuard detach([this] { m_core->setMediaResolver(nullptr); });
    m_backend->simulateOpenings = true;
    m_core->setMediaResolver(&resolver);
    const auto ext = [](const QString &item) {
        return makeTrack(MediaRef{"example.provider", item.toStdString()}.toUri());
    };
    m_core->resetQueue({makeTrack(QStringLiteral("/local")), ext(QStringLiteral("one")),
                        ext(QStringLiteral("two")), ext(QStringLiteral("three"))});
    m_core->playAt(0);
    QCOMPARE(resolver.purposes, QVector<ResolvePurpose>{ResolvePurpose::PrepareNext});
    const QString oldLease = resolver.issued.first();
    const QString openingKey = m_backend->preparedOpeningKey;
    QVERIFY(!openingKey.isEmpty());
    emit m_backend->serviceOpeningReady(openingKey.toStdString());
    QTRY_COMPARE_WITH_TIMEOUT(resolver.depths.size(), 1, 1000);
    QCOMPARE(resolver.depths.first(), 2);
    emit m_backend->serviceOpeningReady(openingKey.toStdString());
    QCoreApplication::processEvents();
    QCOMPARE(resolver.depths.size(), 1);

    resolver.maxDepth = 1;
    m_core->insertTracksAt(1, {ext(QStringLiteral("replacement"))});
    QVERIFY(resolver.released.contains(oldLease));
    QVERIFY(m_backend->preparedOpeningKey != openingKey);
    emit m_backend->serviceOpeningReady(m_backend->preparedOpeningKey.toStdString());
    QCoreApplication::processEvents();
    QCOMPARE(resolver.depths.size(), 1);

    QElapsedTimer elapsed;
    elapsed.start();
    m_core->next();
    QVERIFY(elapsed.elapsed() < 100);
    m_core->stop();
    for (const QString &lease : resolver.issued) QVERIFY(resolver.released.contains(lease));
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
    const QScopeGuard detach([this] { m_core->setMediaResolver(nullptr); });
    for (const QString &reason : {QStringLiteral("connection_replaced"), QStringLiteral("signed_out"),
                                   QStringLiteral("extension_disabled"), QStringLiteral("connection_removed"),
                                   QStringLiteral("lease_invalidated")}) {
        resolver.invalidated("example.provider", "acct",
                             reason == QLatin1String("lease_invalidated") ? std::string("lease-1") : std::string{},
                             reason.toStdString());
        const auto &call = m_backend->purgedOpenings.last();
        QCOMPARE(call.extension, QStringLiteral("example.provider"));
        QCOMPARE(call.connection, QStringLiteral("acct"));
        QCOMPARE(call.lease, reason == QLatin1String("lease_invalidated")
            ? QStringLiteral("lease-1") : QString{});
    }
    QCOMPARE(m_backend->purgedOpenings.size(), 5);
    QualityPolicy strict;
    strict.mode = QualityPolicy::Mode::Strict;
    m_core->setQualityPolicy(strict);
    QCOMPARE(m_backend->purgedOpenings.size(), 6);
    QVERIFY(m_backend->purgedOpenings.last().extension.isEmpty());
}

void PlayerCoreTest::stopAfterFinalCompletionStagesExtensionRow()
{
    FakeMediaResolver resolver;
    m_core->setMediaResolver(&resolver);
    const std::string extension = MediaRef{"example.provider", "next"}.toUri();
    m_core->resetQueue({makeTrack("/a"), makeTrack(extension)});
    m_core->playAt(0);
    muzaiten::test::NativeSignalSpy currentChanged(m_core.get()->currentTrackChanged);

    m_core->armStopAfterCompletions(1);
    emit m_backend->finished();

    QCOMPARE(m_core->currentTrack().path, extension);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    QCOMPARE(m_backend->loadedPausedUrls.last(), QString(QStringLiteral("https://example.invalid/stream")));
    QVERIFY(!currentChanged.isEmpty());
    QVERIFY(!currentChanged.last().at(1).toBool());

    currentChanged.clear();
    m_core->play();

    QCOMPARE(currentChanged.count(), 1);
    QCOMPARE(currentChanged.last().at(0).value<Track>().path, extension);
    QVERIFY(currentChanged.last().at(1).toBool());
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);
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
    emit m_backend->finished();

    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_core->currentTrack().path, std::string("/a"));
    QCOMPARE(m_core->queue().size(), std::size_t(2));
    QCOMPARE(m_backend->stopCalls, stopsBefore + 1);
    QVERIFY(m_backend->loadedPausedUrls.isEmpty());
}

void PlayerCoreTest::stopAfterFinalCompletionRejectsDsdPredecessor()
{
    Track predecessor = makeTrack(QStringLiteral("/a.dsf"));
    predecessor.codec = "dsf";
    m_core->resetQueue({predecessor, makeTrack(QStringLiteral("/b"))});
    m_core->playAt(0);
    const int stopsBefore = m_backend->stopCalls;

    m_core->armStopAfterCompletions(1);
    emit m_backend->finished();

    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_core->currentTrack().path, std::string("/a.dsf"));
    QCOMPARE(m_backend->stopCalls, stopsBefore + 1);
    QVERIFY(m_backend->loadedPausedUrls.isEmpty());
}

void PlayerCoreTest::stopAfterFinalCompletionRejectsDsdCandidate()
{
    Track candidate = makeTrack(QStringLiteral("/b.dsf"));
    candidate.codec = "dsf";
    m_core->resetQueue({makeTrack(QStringLiteral("/a")), candidate});
    m_core->playAt(0);
    const int stopsBefore = m_backend->stopCalls;

    m_core->armStopAfterCompletions(1);
    emit m_backend->finished();

    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_core->currentTrack().path, std::string("/a"));
    QCOMPARE(m_backend->stopCalls, stopsBefore + 1);
    QVERIFY(m_backend->loadedPausedUrls.isEmpty());
}

void PlayerCoreTest::stopAfterFinalCompletionRejectsSkipPlan()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setPlaybackStartPlanner([](const Track &track) {
        PlayerCore::PlaybackStartPlan plan;
        if (track.path == QStringLiteral("/b")) {
            plan.action = PlayerCore::PlaybackStartPlan::Action::Skip;
        }
        return plan;
    });
    m_core->playAt(0);
    const int stopsBefore = m_backend->stopCalls;

    m_core->armStopAfterCompletions(1);
    emit m_backend->finished();

    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_core->currentTrack().path, std::string("/a"));
    QCOMPARE(m_backend->stopCalls, stopsBefore + 1);
    QVERIFY(m_backend->loadedPausedUrls.isEmpty());
}

void PlayerCoreTest::stopAfterFinalCompletionRejectsDsdTakeoverPlan()
{
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setPlaybackStartPlanner([](const Track &track) {
        PlayerCore::PlaybackStartPlan plan;
        if (track.path == QStringLiteral("/b")) {
            plan.action = PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover;
            plan.device = "hw:3";
        }
        return plan;
    });
    m_core->playAt(0);
    muzaiten::test::NativeSignalSpy requested(m_core.get()->dsdTakeoverRequested);
    const int stopsBefore = m_backend->stopCalls;

    m_core->armStopAfterCompletions(1);
    emit m_backend->finished();

    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_core->currentTrack().path, std::string("/a"));
    QCOMPARE(m_backend->stopCalls, stopsBefore + 1);
    QVERIFY(m_backend->loadedPausedUrls.isEmpty());
    QCOMPARE(requested.count(), 0);
}

void PlayerCoreTest::stopAfterJitRadioLeavesQueueStopped()
{
    m_core->resetQueue(makeTracks({"/a"}));
    int commits = 0;
    m_core->setRadioProvider(
        [](int, const std::unordered_set<std::string> &) { return std::vector<Track>{makeTrack(QStringLiteral("/radio"))}; },
        [&commits](const Track &) {
            ++commits;
            return true;
        });
    m_core->setRadioActive(true);
    m_core->playAt(0);
    m_core->armStopAfterCompletions(1);
    const int stopsBefore = m_backend->stopCalls;
    const int queueSizeBefore = m_core->queue().size();

    emit m_backend->finished();

    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    QCOMPARE(m_core->queue().size(), queueSizeBefore);
    QCOMPARE(m_core->queueIndex(), 0);
    QVERIFY(m_core->radioActive());
    QCOMPARE(m_backend->stopCalls, stopsBefore + 1);
    QVERIFY(!m_backend->hasSource());
    QCOMPARE(commits, 0);
}

void PlayerCoreTest::stopAfterExhaustionDisarms()
{
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->playAt(0);
    m_core->armStopAfterCompletions(1);
    const int stopsBefore = m_backend->stopCalls;

    emit m_backend->finished();

    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_backend->stopCalls, stopsBefore + 1);
}

void PlayerCoreTest::radioMidQueueAdvancesLinearly()
{
    // Radio active but not at the queue end: queued rows keep priority, so a
    // gapless advance plays the plain next row — no provider pull, no injection.
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    int radioCalls = 0;
    m_core->setRadioProvider([&radioCalls](int, const std::unordered_set<std::string> &) {
        ++radioCalls;
        return std::vector<Track>{makeTrack(QStringLiteral("/radio"))};
    });
    m_core->setRadioActive(true);
    m_core->playAt(0);

    muzaiten::test::NativeSignalSpy injected(m_core.get()->aboutToInjectLibraryTrack);
    emit m_backend->preparedTrackStarted();

    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
    QCOMPARE(m_core->queue().size(), std::size_t(3));
    QCOMPARE(injected.count(), 0);
    QCOMPARE(radioCalls, 0);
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
        return std::vector<Track>{makeTrack(QStringLiteral("/radio"))};
    });
    m_core->setRadioActive(true);
    m_core->playAt(0);
    m_core->appendTracks(makeTracks({"/manual"}));
    radioCalls = 0;

    muzaiten::test::NativeSignalSpy injected(m_core.get()->aboutToInjectLibraryTrack);
    emit m_backend->finished();

    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->currentTrack().path, std::string("/manual"));
    QCOMPARE(m_core->queue().size(), std::size_t(2));
    QCOMPARE(injected.count(), 0);

    const int callsBeforeQueueEnd = radioCalls;
    emit m_backend->finished();

    QCOMPARE(m_core->queue().size(), std::size_t(3));
    QCOMPARE(m_core->currentTrack().path, std::string("/radio"));
    QCOMPARE(injected.count(), 1);
    QVERIFY(radioCalls > callsBeforeQueueEnd);
}

void PlayerCoreTest::radioAtEndInjectsProviderPickOnAutoAdvance()
{
    // At the queue end, a natural finish pulls a radio pick and injects it via
    // aboutToInjectLibraryTrack (queue-only semantics), exactly like shuffle.
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack(QStringLiteral("/radio"))};
    });
    m_core->setRadioActive(true);
    m_core->playAt(0);

    muzaiten::test::NativeSignalSpy injected(m_core.get()->aboutToInjectLibraryTrack);
    muzaiten::test::NativeSignalSpy userAdd(m_core.get()->aboutToAddTracks);
    emit m_backend->finished();

    QCOMPARE(m_core->queue().size(), std::size_t(2));
    QCOMPARE(m_core->currentTrack().path, std::string("/radio"));
    QCOMPARE(m_backend->playedUrls.last(), fileUrl("/radio"));
    QCOMPARE(injected.count(), 1);
    QCOMPARE(injected.first().first().value<Track>().path, std::string("/radio"));
    QCOMPARE(userAdd.count(), 0);  // radio picks are never user edits
}

void PlayerCoreTest::radioAtEndInjectsProviderPickOnManualNext()
{
    // Manual Next at the queue end must also route through the radio provider,
    // even with shuffle off (the branch next() would otherwise clamp on).
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack(QStringLiteral("/radio"))};
    });
    m_core->setRadioActive(true);
    m_core->playAt(0);

    muzaiten::test::NativeSignalSpy injected(m_core.get()->aboutToInjectLibraryTrack);
    m_core->next();

    QCOMPARE(m_core->queue().size(), std::size_t(2));
    QCOMPARE(m_core->currentTrack().path, std::string("/radio"));
    QCOMPARE(injected.count(), 1);
}

void PlayerCoreTest::radioJitPlaysPreparedPickWithOneProviderCallPerStep()
{
    // Caller-visible claim: each just-in-time radio step asks the provider
    // once, and the pick prepared ahead of the boundary is the one played, at
    // a natural end and on an explicit Next alike. Rejects asking again at
    // the boundary, which discards the prepared pick and plays a second one.
    m_core->resetQueue(makeTracks({"/a"}));
    QStringList proposed;
    m_core->setRadioProvider([&proposed](int, const std::unordered_set<std::string> &) {
        proposed.push_back(QStringLiteral("/radio-%1").arg(proposed.size() + 1));
        return std::vector<Track>{makeTrack(proposed.last())};
    });
    m_core->setRadioActive(true);
    m_core->playAt(0);
    QCOMPARE(proposed.size(), 1);

    emit m_backend->finished();
    m_core->next();
    emit m_backend->finished();
    m_core->next();

    QStringList played;
    for (int row = 1; row < m_core->queue().size(); ++row) {
        played.push_back(QString::fromStdString(m_core->queue().at(row).path));
    }
    QCOMPARE(played, proposed.mid(0, 4));
    // Four played picks, plus the one prepared after the last of them.
    QCOMPARE(proposed.size(), 5);
}

void PlayerCoreTest::radioJitCommitsOnlyPlayedPicks()
{
    // Caller-visible claim: the owner is asked to commit exactly the radio
    // picks that enter the queue. A pick prepared for a boundary the queue
    // no longer has is dropped uncommitted. Rejects committing a pick that
    // never plays.
    m_core->resetQueue(makeTracks({"/a"}));
    QStringList proposed;
    QStringList committed;
    m_core->setRadioProvider(
        [&proposed](int, const std::unordered_set<std::string> &) {
            proposed.push_back(QStringLiteral("/radio-%1").arg(proposed.size() + 1));
            return std::vector<Track>{makeTrack(proposed.last())};
        },
        [&committed](const Track &pick) {
            committed.push_back(QString::fromStdString(pick.path));
            return true;
        });
    m_core->setRadioActive(true);
    m_core->playAt(0);
    m_core->appendTracks(makeTracks({"/manual"}));

    emit m_backend->finished();
    QCOMPARE(m_core->currentTrack().path, std::string("/manual"));
    emit m_backend->finished();

    QCOMPARE(m_core->currentTrack().path, std::string("/radio-2"));
    QCOMPARE(proposed, (QStringList{"/radio-1", "/radio-2", "/radio-3"}));
    QCOMPARE(committed, QStringList{"/radio-2"});
}

void PlayerCoreTest::radioJitDeclinedPickIsReplacedByFreshPick()
{
    // Caller-visible claim: when the owner declines the prepared pick (its
    // session changed since), the boundary plays a fresh pick instead.
    // Rejects playing a declined pick, and rejects stopping when a fresh pick
    // is available.
    m_core->resetQueue(makeTracks({"/a"}));
    QStringList proposed;
    QStringList committed;
    m_core->setRadioProvider(
        [&proposed](int, const std::unordered_set<std::string> &) {
            proposed.push_back(QStringLiteral("/radio-%1").arg(proposed.size() + 1));
            return std::vector<Track>{makeTrack(proposed.last())};
        },
        [&committed](const Track &pick) {
            committed.push_back(QString::fromStdString(pick.path));
            return pick.path != "/radio-1";
        });
    m_core->setRadioActive(true);
    m_core->playAt(0);

    m_core->next();

    QCOMPARE(m_core->queue().size(), std::size_t(2));
    QCOMPARE(m_core->currentTrack().path, std::string("/radio-2"));
    QCOMPARE(committed, (QStringList{"/radio-1", "/radio-2"}));
}

void PlayerCoreTest::radioProviderReplacementDropsPreparedPick()
{
    // Caller-visible claim: a pick belongs to the provider that proposed it.
    // After the provider is replaced, the boundary asks the new one. Rejects
    // playing a pick from a session that has been replaced.
    m_core->resetQueue(makeTracks({"/a"}));
    m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack(QStringLiteral("/old-session"))};
    });
    m_core->setRadioActive(true);
    m_core->playAt(0);
    m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack(QStringLiteral("/new-session"))};
    });

    emit m_backend->finished();

    QCOMPARE(m_core->currentTrack().path, std::string("/new-session"));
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
    emit m_backend->finished();

    QCOMPARE(m_backend->stopCalls, stopsBefore + 1);
    QCOMPARE(m_core->queue().size(), std::size_t(1));
    QCOMPARE(m_core->queueIndex(), 0);
}

void PlayerCoreTest::radioInactiveLeavesShuffleUntouched()
{
    // With radio inactive, a radio provider installed but idle must not interfere
    // with the existing library-shuffle injection path.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    int radioCalls = 0;
    m_core->setRadioProvider([&radioCalls](int, const std::unordered_set<std::string> &) {
        ++radioCalls;
        return std::vector<Track>{makeTrack(QStringLiteral("/radio"))};
    });
    m_core->setRandomTrackProvider([](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack(QStringLiteral("/lib"))};
    });
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);
    m_core->playAt(0);

    m_core->next();
    QCOMPARE(m_core->currentTrack().path, std::string("/lib"));
    QCOMPARE(radioCalls, 0);
}

void PlayerCoreTest::endTrackNaturally()
{
    if (!m_backend->preparedUrls.isEmpty() && !m_backend->preparedUrls.last().isEmpty()) {
        emit m_backend->preparedTrackStarted();
    } else {
        emit m_backend->finished();
    }
}

void PlayerCoreTest::installCountingLibraryProvider(QStringList &proposed)
{
    m_core->setRandomTrackProvider([&proposed](int, const std::unordered_set<std::string> &) {
        proposed.push_back(QStringLiteral("/lib-%1").arg(proposed.size() + 1));
        return std::vector<Track>{makeTrack(proposed.last())};
    });
}

void PlayerCoreTest::libraryShuffleDrawsOncePerStep()
{
    // Caller-visible claim: each library-shuffle step asks the library for one
    // track, the one prepared ahead of the boundary, and plays it, on an
    // explicit Next and at a natural end alike. Rejects drawing again at the
    // boundary, which discards the prepared track and queries twice per step.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    QStringList proposed;
    installCountingLibraryProvider(proposed);
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);
    m_core->playAt(0);
    QCOMPARE(proposed.size(), 1);

    for (int step = 0; step < 6; ++step) {
        const QString prepared = proposed.last();
        if (step % 2 == 0) {
            m_core->next();
        } else {
            endTrackNaturally();
        }
        QCOMPARE(m_core->currentTrack().path, prepared);
        // The played track, plus the one prepared after it.
        QCOMPARE(proposed.size(), step + 2);
    }
}

void PlayerCoreTest::radioShuffleDrawsOncePerStep()
{
    // Caller-visible claim: ambient Radio shuffle asks the radio provider once
    // per step and commits the pick it prepared. Rejects a second proposal at
    // the boundary that replaces the prepared one.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    QStringList proposed;
    QStringList committed;
    m_core->setRadioProvider(
        [&proposed](int, const std::unordered_set<std::string> &) {
            proposed.push_back(QStringLiteral("/radio-%1").arg(proposed.size() + 1));
            return std::vector<Track>{makeTrack(proposed.last())};
        },
        [&committed](const Track &pick) {
            committed.push_back(QString::fromStdString(pick.path));
            return true;
        });
    m_core->setShuffleMode(ShuffleMode::Radio);
    m_core->setRadioShufflePercent(100);
    m_core->playAt(0);
    QCOMPARE(proposed.size(), 1);

    for (int step = 0; step < 6; ++step) {
        if (step % 2 == 0) {
            m_core->next();
        } else {
            endTrackNaturally();
        }
        QCOMPARE(proposed.size(), step + 2);
    }
    QCOMPARE(committed, proposed.mid(0, 6));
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
    std::vector<Track> queue;
    for (int row = 0; row < 8; ++row) {
        queue.push_back(makeTrack(QStringLiteral("/q%1").arg(row)));
    }
    m_core->resetQueue(queue);
    QStringList proposed;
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
        const qsizetype sizeBefore = m_core->queue().size();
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
    QVERIFY2(nextRate > 0.23 && nextRate < 0.37, qPrintable(QString::number(nextRate)));
    QVERIFY2(naturalRate > 0.23 && naturalRate < 0.37, qPrintable(QString::number(naturalRate)));
}

void PlayerCoreTest::queueShuffleNextRepicksPreparedRow()
{
    // Caller-visible claim: an explicit Next under queue shuffle rolls a fresh
    // row rather than playing the row preloaded for a natural end. Rejects
    // reusing the prepared row on Next.
    std::vector<Track> queue;
    for (int row = 0; row < 10; ++row) {
        queue.push_back(makeTrack(QStringLiteral("/q%1").arg(row)));
    }
    m_core->resetQueue(queue);
    m_core->seedRandom(7);
    m_core->setRepeatMode(RepeatMode::All);
    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->playAt(0);

    int repicked = 0;
    for (int step = 0; step < 40; ++step) {
        const QString prepared = m_backend->preparedUrls.last();
        m_core->next();
        if (fileUrl(m_core->currentTrack().path) != prepared) {
            ++repicked;
        }
    }
    QVERIFY(repicked > 0);
}

void PlayerCoreTest::preparedPullYieldsToReplacedQueue()
{
    // Caller-visible claim: a library track prepared for a queue that has
    // since been replaced is not played; the boundary draws for the queue it
    // advances. Rejects playing the stale pull.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    QStringList proposed;
    installCountingLibraryProvider(proposed);
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);
    m_core->playAt(0);
    QCOMPARE(proposed, QStringList{"/lib-1"});

    m_core->resetQueue(makeTracks({"/a", "/c"}), 0);
    m_core->next();

    QCOMPARE(m_core->currentTrack().path, std::string("/lib-2"));
}

void PlayerCoreTest::preparedPullYieldsToLoweredPercent()
{
    // Caller-visible claim: lowering the pull chance applies to the very next
    // step. Rejects playing a pull rolled under the previous chance.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    QStringList proposed;
    installCountingLibraryProvider(proposed);
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);
    m_core->playAt(0);
    QCOMPARE(proposed, QStringList{"/lib-1"});

    m_core->setLibraryShufflePercent(0);
    m_core->next();

    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
    QCOMPARE(m_core->queue().size(), std::size_t(2));
}

void PlayerCoreTest::raisedShufflePercentReplacesGaplessPreload()
{
    // Library shuffle: raising 0% -> 100% must clear the preloaded queue track
    // so both natural gapless boundaries and manual Next apply the new chance
    // with a single provider draw.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    QStringList proposed;
    installCountingLibraryProvider(proposed);
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(0);
    m_core->playAt(0);
    QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/b"));
    QVERIFY(proposed.isEmpty());

    m_core->setLibraryShufflePercent(100);
    QVERIFY(m_backend->preparedUrls.last().isEmpty());
    QCOMPARE(proposed, QStringList{"/lib-1"});

    endTrackNaturally();
    QCOMPARE(m_core->currentTrack().path, std::string("/lib-1"));
    QCOMPARE(m_core->queue().size(), std::size_t(3));
    QCOMPARE(proposed, (QStringList{"/lib-1", "/lib-2"}));

    // Lowering 100% -> 0% re-preloads an in-queue row for a natural transition
    // without drawing again.
    m_core->setLibraryShufflePercent(0);
    QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/b"));
    endTrackNaturally();
    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
    QCOMPARE(m_core->queue().size(), std::size_t(3));
    QCOMPARE(proposed, (QStringList{"/lib-1", "/lib-2"}));

    // Manual Next parity on 0% -> 100%.
    proposed.clear();
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(0);
    m_core->playAt(0);
    QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/b"));
    m_core->setLibraryShufflePercent(100);
    m_core->next();
    QCOMPARE(m_core->currentTrack().path, std::string("/lib-1"));
    QCOMPARE(proposed, (QStringList{"/lib-1", "/lib-2"}));

    // Radio shuffle: raising 0% -> 100% must clear the preloaded queue track
    // and commit the radio pick at the natural boundary.
    QStringList radioProposed;
    QStringList radioCommitted;
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setRadioProvider(
        [&radioProposed](int, const std::unordered_set<std::string> &) {
            radioProposed.push_back(QStringLiteral("/radio-%1").arg(radioProposed.size() + 1));
            return std::vector<Track>{makeTrack(radioProposed.last())};
        },
        [&radioCommitted](const Track &pick) {
            radioCommitted.push_back(QString::fromStdString(pick.path));
            return true;
        });
    m_core->setShuffleMode(ShuffleMode::Radio);
    m_core->setRadioShufflePercent(0);
    m_core->playAt(0);
    QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/b"));
    QVERIFY(radioProposed.isEmpty());

    m_core->setRadioShufflePercent(100);
    QVERIFY(m_backend->preparedUrls.last().isEmpty());
    QCOMPARE(radioProposed, QStringList{"/radio-1"});
    QVERIFY(radioCommitted.isEmpty());

    endTrackNaturally();
    QCOMPARE(m_core->currentTrack().path, std::string("/radio-1"));
    QCOMPARE(m_core->queue().size(), std::size_t(3));
    QCOMPARE(radioProposed, (QStringList{"/radio-1", "/radio-2"}));
    QCOMPARE(radioCommitted, QStringList{"/radio-1"});
}

void PlayerCoreTest::preparedPullYieldsToShuffleModeChange()
{
    // Caller-visible claim: leaving Library shuffle stops library pulls at
    // once. Rejects playing a pull prepared under Library shuffle.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    QStringList proposed;
    installCountingLibraryProvider(proposed);
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);
    m_core->playAt(0);
    QCOMPARE(proposed, QStringList{"/lib-1"});

    m_core->setShuffleMode(ShuffleMode::Queue);
    m_core->next();

    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
    QCOMPARE(m_core->queue().size(), std::size_t(2));
}

void PlayerCoreTest::preparedPullYieldsToMissingTrack()
{
    // Caller-visible claim: a prepared library track that went missing, or no
    // longer resolves to a file, is replaced by a fresh draw at the boundary.
    // Rejects playing (and then skipping) the vanished track.
    m_core->resetQueue(makeTracks({"/a", "/b"}));
    QStringList proposed;
    installCountingLibraryProvider(proposed);
    QSet<QString> vanished;
    m_core->setPathResolver([&vanished](const Track &track) -> std::string {
        return vanished.contains(QString::fromStdString(track.path)) ? std::string() : track.path;
    });
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);
    m_core->playAt(0);
    QCOMPARE(proposed, QStringList{"/lib-1"});

    m_core->markTracksMissing({"/lib-1"});
    m_core->next();
    QCOMPARE(m_core->currentTrack().path, std::string("/lib-2"));
    QCOMPARE(proposed, (QStringList{"/lib-1", "/lib-2", "/lib-3"}));

    vanished.insert(QStringLiteral("/lib-3"));
    muzaiten::test::NativeSignalSpy unresolvable(m_core.get()->trackUnresolvable);
    endTrackNaturally();
    QCOMPARE(m_core->currentTrack().path, std::string("/lib-4"));
    QCOMPARE(unresolvable.count(), 0);
    QVERIFY(std::ranges::none_of(m_core->queue(), [](const Track &track) {
        return track.path == QStringLiteral("/lib-3");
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
        return std::vector<Track>{makeTrack(QStringLiteral("/radio"))};
    });
    m_core->next();
    QCOMPARE(m_core->currentTrack().path, std::string("/radio"));

    m_core->resetQueue(makeTracks({"/a", "/b"}));
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(100);
    m_core->playAt(0);
    m_core->setRandomTrackProvider([](int, const std::unordered_set<std::string> &) {
        return std::vector<Track>{makeTrack(QStringLiteral("/lib"))};
    });
    m_core->next();
    QCOMPARE(m_core->currentTrack().path, std::string("/lib"));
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
                return std::vector<Track>{makeTrack(QStringLiteral("/radio-unused"))};
            });
            m_core->setRadioActive(true);
        }
        m_core->playAt(0);
        QCOMPARE(m_backend->playedUrls.size(), 1);
        QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/b"));
        QCOMPARE(m_backend->stopCalls, 0);

        mutateInactive();
        emit m_backend->preparedTrackStarted();

        QCOMPARE(m_core->currentTrack().path, std::string("/b"));
        QCOMPARE(m_core->queueIndex(), 1);
        QCOMPARE(m_backend->stopCalls, 0);
        QCOMPARE(m_backend->playedUrls.size(), 1);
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
            return std::vector<Track>{makeTrack(QStringLiteral("/radio-replacement"))};
        });
        QCOMPARE(replacementProviderCalls, 0);
    });
    // After /b starts at queue end, prepareNext() consults the new provider once.
    QCOMPARE(replacementProviderCalls, 1);
    verifyPreserved(ShuffleMode::Off, false, [&] {
        m_core->appendTracks(makeTracks({"/c"}));
    });

    // Control: stopping Radio when Library shuffle at 100% takes over must pull
    // once from the library rather than silently committing the preloaded queue row.
    {
        QStringList stopProposed;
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
            return std::vector<Track>{makeTrack(QStringLiteral("/radio-unused"))};
        });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/b"));
        QVERIFY(stopProposed.isEmpty());

        m_core->setRadioActive(false);
        m_core->setRadioProvider({});
        emit m_backend->preparedTrackStarted();
        QCOMPARE(m_core->currentTrack().path, std::string("/lib-1"));
        QCOMPARE(stopProposed, (QStringList{"/lib-1", "/lib-2"}));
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
            return std::vector<Track>{makeTrack(QStringLiteral("/radio-stale"))};
        });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
            return std::vector<Track>{makeTrack(QStringLiteral("/radio-fresh"))};
        });
        endTrackNaturally();
        QCOMPARE(m_core->currentTrack().path, std::string("/radio-fresh"));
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
            return std::vector<Track>{makeTrack(QStringLiteral("/radio-unused"))};
        });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/b"));

        m_core->setRadioActive(false);
        m_core->setRadioProvider({});
        int finishedSignals = 0;
        auto conn = m_core->trackFinished.connectScoped([this, &finishedSignals](const Track &) {
                ++finishedSignals;
                m_core->removeRows({1});
            });
        emit m_backend->preparedTrackStarted();
        conn.disconnect();

        QCOMPARE(finishedSignals, 1);
        QCOMPARE(m_core->queue().size(), std::size_t(1));
        QCOMPARE(m_core->queueIndex(), 0);
        QCOMPARE(m_core->currentTrack().path, std::string("/a"));
        QVERIFY(!m_backend->hasSource());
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
            return std::vector<Track>{makeTrack(QStringLiteral("/radio-unused"))};
        });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/b"));

        m_core->setRadioActive(false);
        m_core->setRadioProvider({});
        auto conn = m_core->trackFinished.connectScoped([this](const Track &) {
                m_core->resetQueue(makeTracks({"/x"}));
            });
        emit m_backend->preparedTrackStarted();
        conn.disconnect();

        QCOMPARE(m_core->queue().size(), std::size_t(1));
        QCOMPARE(m_core->queue().front().path, std::string("/x"));
        QCOMPARE(m_core->queueIndex(), -1);
        QVERIFY(m_backend->stopCalls >= 1);
        QVERIFY(!m_backend->hasSource());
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
            return std::vector<Track>{makeTrack(QStringLiteral("/radio-unused"))};
        });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/b"));

        m_core->setRadioActive(false);
        m_core->setRadioProvider({});
        auto conn = m_core->trackFinished.connectScoped([this](const Track &) {
                m_core->resetQueue(makeTracks({"/x"}));
                m_core->playAt(0);
            });
        emit m_backend->preparedTrackStarted();
        conn.disconnect();

        QCOMPARE(m_core->queue().size(), std::size_t(1));
        QCOMPARE(m_core->queueIndex(), 0);
        QCOMPARE(m_core->currentTrack().path, std::string("/x"));
        QCOMPARE(m_backend->stopCalls, 0);
        QCOMPARE(m_backend->playedUrls.last(), fileUrl("/x"));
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
        QCOMPARE(m_backend->playedUrls, QVector<QString>{fileUrl("/a")});
        QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/b"));

        int finishedSignals = 0;
        auto conn = m_core->trackFinished.connectScoped([this, &finishedSignals](const Track &) {
                ++finishedSignals;
                m_core->resetQueue(makeTracks({"/x", "/y"}), 0);
            });
        if (gaplessPath) {
            m_backend->onGaplessTrackAdvanced();
            QCOMPARE(m_backend->currentSource(), fileUrl("/b"));
            emit m_backend->preparedTrackStarted();
        } else {
            emit m_backend->finished();
        }
        conn.disconnect();

        QCOMPARE(finishedSignals, 1);
        QCOMPARE(m_core->queue().size(), std::size_t(2));
        QCOMPARE(m_core->queue().at(0).path, std::string("/x"));
        QCOMPARE(m_core->queue().at(1).path, std::string("/y"));
        QCOMPARE(m_core->queueIndex(), 0);
        QCOMPARE(m_backend->playedUrls, QVector<QString>{fileUrl("/a")});
        QCOMPARE(m_backend->stopCalls, 1);
        QVERIFY(!m_backend->hasSource());
    }

    // Ordinary completion with an acquired PrepareNext extension lease must
    // release that prepared lease when a direct trackFinished handler resets
    // the queue with an explicit cursor, without advancing or leaking leases.
    {
        struct LeasingMediaResolver final : MediaResolver {
            int nextLeaseNumber = 0;
            QVector<MediaLease> releasedLeases;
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
        const QScopeGuard detach([this] { m_core->setMediaResolver(nullptr); });

        const std::string extUri = MediaRef{"example.provider", "next"}.toUri();
        m_backend->playedUrls.clear();
        m_backend->preparedUrls.clear();
        m_backend->stopCalls = 0;
        m_core->setRadioActive(false);
        m_core->setRepeatMode(RepeatMode::Off);
        m_core->setShuffleMode(ShuffleMode::Off);
        m_core->resetQueue(makeTracks({"/a", extUri}));
        m_core->playAt(0);
        QCOMPARE(resolver.nextLeaseNumber, 1);
        QVERIFY(resolver.releasedLeases.isEmpty());

        int finishedSignals = 0;
        auto conn = m_core->trackFinished.connectScoped([this, &finishedSignals](const Track &) {
                ++finishedSignals;
                m_core->resetQueue(makeTracks({"/x", "/y"}), 0);
            });
        emit m_backend->finished();
        conn.disconnect();

        QCOMPARE(finishedSignals, 1);
        QCOMPARE(m_core->queueIndex(), 0);
        QCOMPARE(m_backend->playedUrls, QVector<QString>{fileUrl("/a")});
        QCOMPARE(m_backend->stopCalls, 1);
        QVERIFY(!m_backend->hasSource());
        // Lease must be released at completion before detaching the resolver.
        QCOMPARE(resolver.releasedLeases.size(), 1);
        QCOMPARE(resolver.releasedLeases.first().leaseId, QStringLiteral("lease-1"));

        // Control: resetQueue + playAt with a new extension successor releases
        // the old prepared lease and preserves the newly acquired one.
        m_backend->playedUrls.clear();
        m_backend->stopCalls = 0;
        resolver.releasedLeases.clear();
        m_core->resetQueue(makeTracks({"/a", extUri}));
        m_core->playAt(0);
        QCOMPARE(resolver.nextLeaseNumber, 2);
        QVERIFY(resolver.releasedLeases.isEmpty());

        const std::string extUri2 = MediaRef{"example.provider", "next2"}.toUri();
        auto connPlay = m_core->trackFinished.connectScoped([this, extUri2](const Track &) {
                m_core->resetQueue(makeTracks(std::vector<std::string>{"/x", extUri2}), 0);
                m_core->playAt(0);
            });
        emit m_backend->finished();
        connPlay.disconnect();

        QCOMPARE(m_core->queueIndex(), 0);
        QCOMPARE(m_core->currentTrack().path, std::string("/x"));
        QCOMPARE(m_backend->stopCalls, 0);
        QCOMPARE(resolver.nextLeaseNumber, 3);
        QCOMPARE(resolver.releasedLeases.size(), 1);
        QCOMPARE(resolver.releasedLeases.first().leaseId, QStringLiteral("lease-2"));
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
                return std::vector<Track>{makeTrack(QStringLiteral("/lib"))};
            }
            return std::vector<Track>{makeTrack(QStringLiteral("/fresh"))};
        });
        m_core->resetQueue(makeTracks({"/a", "/b"}));
        m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) {
            return std::vector<Track>{makeTrack(QStringLiteral("/radio-unused"))};
        });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        QCOMPARE(m_backend->preparedUrls.last(), fileUrl("/b"));

        m_core->setRadioActive(false);
        m_core->setRadioProvider({});
        auto conn = m_core->trackFinished.connectScoped([this](const Track &) {
                m_core->appendTracks(makeTracks({"/lib"}));
            });
        emit m_backend->preparedTrackStarted();
        conn.disconnect();

        QStringList queuePaths;
        for (const Track &t : m_core->queue()) queuePaths.push_back(QString::fromStdString(t.path));
        QCOMPARE(queuePaths, (QStringList{"/a", "/b", "/lib", "/fresh"}));
        QCOMPARE(m_core->currentTrack().path, std::string("/fresh"));
        m_core->setRandomTrackProvider({});
        m_core->setLibraryShufflePercent(0);
    }

    // When active Radio yields no pick at queue end and falls through to
    // Library shuffle, raising Library percentage from 0% to 100% must
    // re-evaluate and pull from the library instead of stopping.
    QStringList proposed;
    m_core->setRadioActive(false);
    m_core->setRepeatMode(RepeatMode::Off);
    m_core->setShuffleMode(ShuffleMode::Library);
    m_core->setLibraryShufflePercent(0);
    m_core->resetQueue(makeTracks({"/a"}));
    installCountingLibraryProvider(proposed);
    m_core->setRadioProvider([](int, const std::unordered_set<std::string> &) { return std::vector<Track>{}; });
    m_core->setRadioActive(true);
    m_core->playAt(0);
    QVERIFY(proposed.isEmpty());

    m_core->setLibraryShufflePercent(100);
    QCOMPARE(proposed, QStringList{"/lib-1"});
    endTrackNaturally();
    QCOMPARE(m_core->currentTrack().path, std::string("/lib-1"));
    QCOMPARE(m_core->queue().size(), std::size_t(2));
}

void PlayerCoreTest::radioJitCommitsOnlyAfterPlaybackAdmission()
{
    m_core->resetQueue(makeTracks({"/seed"}));
    QStringList committed;
    const QVector<Track> candidates = {
        makeTrack(QStringLiteral("/skip.flac")),
        makeTrack(QStringLiteral("/dsd-decline.dsf")),
        makeTrack(QStringLiteral("/ok.flac")),
        makeTrack(QStringLiteral("/dsd-accept.dsf")),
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
            committed.push_back(QString::fromStdString(pick.path));
            return true;
        });
    m_core->setPlaybackStartPlanner([](const Track &track) {
        PlayerCore::PlaybackStartPlan plan;
        if (track.path == QLatin1String("/skip.flac")) {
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
    emit m_backend->finished();
    QVERIFY(m_core->pendingDsdTakeoverRequest().has_value());
    QCOMPARE(m_core->pendingDsdTakeoverRequest()->track.path, std::string("/dsd-decline.dsf"));
    QVERIFY(committed.isEmpty());
    QCOMPARE(m_core->queue().size(), std::size_t(1));

    // Declining /dsd-decline.dsf skips it without committing and commits /ok.flac once.
    m_core->resolveDsdTakeover(false);
    QCOMPARE(m_core->currentTrack().path, std::string("/ok.flac"));
    QCOMPARE(committed, QStringList{"/ok.flac"});
    QCOMPARE(m_core->queue().size(), std::size_t(2));
    emit m_backend->stateChanged(PlaybackBackend::State::Playing);

    // Next boundary: because rejected picks were not committed or queued,
    // /skip.flac skips again and /dsd-decline.dsf is still eligible; accepting
    // it now commits cleanly once and switches to native DSD.
    m_core->next();
    QVERIFY(m_core->pendingDsdTakeoverRequest().has_value());
    QCOMPARE(m_core->pendingDsdTakeoverRequest()->track.path, std::string("/dsd-decline.dsf"));
    QCOMPARE(committed, QStringList{"/ok.flac"});
    m_core->resolveDsdTakeover(true);
    QCOMPARE(m_core->currentTrack().path, std::string("/dsd-decline.dsf"));
    QCOMPARE(m_backend->outputModes.last(), PlaybackBackend::OutputMode::NativeDsd);
    QCOMPARE(m_backend->outputDevices.last(), QStringLiteral("hw:0,0"));
    QCOMPARE(committed, (QStringList{"/ok.flac", "/dsd-decline.dsf"}));
    QCOMPARE(m_core->queue().size(), std::size_t(3));
    emit m_backend->stateChanged(PlaybackBackend::State::Playing);

    // Superseding a deferred DSD takeover via stop() leaves it uncommitted.
    m_core->next();
    QVERIFY(m_core->pendingDsdTakeoverRequest().has_value());
    QCOMPARE(m_core->pendingDsdTakeoverRequest()->track.path, std::string("/dsd-accept.dsf"));
    m_core->stop();
    QVERIFY(!m_core->pendingDsdTakeoverRequest().has_value());
    m_core->resolveDsdTakeover(true);
    QCOMPARE(committed, (QStringList{"/ok.flac", "/dsd-decline.dsf"}));
    QCOMPARE(m_core->queue().size(), std::size_t(3));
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
        QVector<ResolveReq> resolveRequests;
        QVector<AdmitReq> admitRequests;
        QSet<Async::RequestId> cancelledRequests;
        QStringList releasedLeaseIds;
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
                releasedLeaseIds.push_back(QString::fromStdString(lease.leaseId));
            }
        }

        void completeResolveOk(int idx, const QString &leaseId, const QString &url = QStringLiteral("https://example.invalid/ext"))
        {
            auto req = std::move(resolveRequests[idx]);
            Async::Result<PlayableSource> res;
            res.status = Async::Status::Ok;
            PlayableSource src;
            src.url = url.toStdString();
            src.local = false;
            src.extensionId = "ext.demo";
            src.mediaPath = req.track.path;
            src.queueOccurrenceId = req.track.queueOccurrenceId;
            src.lease.extensionId = "ext.demo";
            src.lease.leaseId = leaseId.toStdString();
            src.lease.occurrenceId = req.track.queueOccurrenceId;
            res.value = std::move(src);
            req.done(std::move(res));
        }

        void completeResolveFail(int idx, const QString &code = QStringLiteral("resolve_failed"),
                                 const QString &message = QStringLiteral("upstream unavailable"))
        {
            auto req = std::move(resolveRequests[idx]);
            Async::Result<PlayableSource> res;
            res.status = Async::Status::Failed;
            res.error.code = code.toStdString();
            res.error.message = message.toStdString();
            req.done(std::move(res));
        }

        void completeAdmit(int idx, bool ok, const QString &problem = {})
        {
            auto req = std::move(admitRequests[idx]);
            req.done(ok, problem.toStdString());
        }

    private:
        Async::RequestId m_nextId = 0;
    };

    AdmissionMediaResolver resolver;
    m_core->setMediaResolver(&resolver);
    const QScopeGuard clearResolver([this] { m_core->setMediaResolver(nullptr); });

    const auto extTrack = [](const QString &id) {
        Track t = makeTrack(MediaRef{"ext.demo", id.toStdString()}.toUri());
        return t;
    };

    // (a) Resolver failure with no fallback: track never enters queue, 0 commits.
    {
        QStringList committed;
        const QVector<Track> candidates = {extTrack(QStringLiteral("fail-only"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back(QString::fromStdString(pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        emit m_backend->finished();
        QCOMPARE(resolver.resolveRequests.size(), 1);
        QCOMPARE(m_core->queue().size(), std::size_t(1));
        QVERIFY(committed.isEmpty());

        resolver.completeResolveFail(0);
        QCOMPARE(m_core->queue().size(), std::size_t(1));
        QVERIFY(committed.isEmpty());
        QVERIFY(m_backend->playedUrls.isEmpty());
        QCOMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
    }

    // (a2) Resolver failure with local fallback: rejected extension track stays
    // out of the queue and fallback plays and commits cleanly.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        QStringList committed;
        const QVector<Track> candidates = {
            extTrack(QStringLiteral("fail-fallback")),
            makeTrack(QStringLiteral("/local-fallback.flac")),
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
                committed.push_back(QString::fromStdString(pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        emit m_backend->finished();
        QCOMPARE(resolver.resolveRequests.size(), 1);
        QCOMPARE(m_core->queue().size(), std::size_t(1));
        QVERIFY(committed.isEmpty());

        resolver.completeResolveFail(0);
        QCOMPARE(m_core->queue().size(), std::size_t(2));
        QCOMPARE(m_core->queue().at(1).path, std::string("/local-fallback.flac"));
        QCOMPARE(committed, QStringList{"/local-fallback.flac"});
        QCOMPARE(m_backend->playedUrls, QVector<QString>{fileUrl(QStringLiteral("/local-fallback.flac"))});
    }

    // (b) Durable admission failure: row stays out of queue, 0 commits, lease released.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        resolver.releasedLeaseIds.clear();
        QStringList committed;
        const QVector<Track> candidates = {extTrack(QStringLiteral("admit-fail"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back(QString::fromStdString(pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        emit m_backend->finished();
        QCOMPARE(resolver.resolveRequests.size(), 1);
        QCOMPARE(m_core->queue().size(), std::size_t(1));
        resolver.completeResolveOk(0, QStringLiteral("lease-admit-fail"));
        QCOMPARE(resolver.admitRequests.size(), 1);
        QCOMPARE(m_core->queue().size(), std::size_t(1));
        QVERIFY(committed.isEmpty());
        QVERIFY(resolver.releasedLeaseIds.isEmpty());

        resolver.completeAdmit(0, false, QStringLiteral("report storage unavailable"));
        QCOMPARE(m_core->queue().size(), std::size_t(1));
        QVERIFY(committed.isEmpty());
        QCOMPARE(resolver.releasedLeaseIds, QStringList{"lease-admit-fail"});
        QVERIFY(m_backend->playedUrls.isEmpty());
        QCOMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
    }

    // (c1) Radio stopped while async resolve is in-flight: request cancelled,
    // late resolve success releases lease and never inserts or plays.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        resolver.cancelledRequests.clear();
        resolver.releasedLeaseIds.clear();
        QStringList committed;
        const QVector<Track> candidates = {extTrack(QStringLiteral("stop-mid-resolve"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back(QString::fromStdString(pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        emit m_backend->finished();
        QCOMPARE(resolver.resolveRequests.size(), 1);
        const Async::RequestId reqId = resolver.resolveRequests.first().id;
        QCOMPARE(m_core->queue().size(), std::size_t(1));

        m_core->setRadioActive(false);
        QVERIFY(resolver.cancelledRequests.contains(reqId));

        // Simulate late callback delivery after radio stopped.
        resolver.completeResolveOk(0, QStringLiteral("lease-late-stop"));
        QCOMPARE(m_core->queue().size(), std::size_t(1));
        QVERIFY(committed.isEmpty());
        QCOMPARE(resolver.releasedLeaseIds, QStringList{"lease-late-stop"});
        QVERIFY(m_backend->playedUrls.isEmpty());
    }

    // (c2) Radio provider replaced while async durable admission is in-flight:
    // late admission success releases lease, commits zero picks, and emits one
    // matching Ended report for the durably-started session.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        resolver.releasedLeaseIds.clear();
        QStringList committed;
        QVector<PlaybackSessionEvent> sessionEvents;
        auto eventConn = m_core->playbackSessionEvent.connectScoped(
            [&sessionEvents](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });
        const auto disconnectEvents = qScopeGuard([&] { eventConn.disconnect(); });

        const QVector<Track> candidates = {extTrack(QStringLiteral("replace-mid-admit"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back(QString::fromStdString(pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        emit m_backend->finished();
        QCOMPARE(resolver.resolveRequests.size(), 1);
        resolver.completeResolveOk(0, QStringLiteral("lease-late-replace"));
        QCOMPARE(resolver.admitRequests.size(), 1);
        const QString startedSessionId = QString::fromStdString(resolver.admitRequests.first().event.sessionId);
        QVERIFY(!startedSessionId.isEmpty());
        QCOMPARE(m_core->queue().size(), std::size_t(1));

        sessionEvents.clear();
        m_core->setRadioProvider({});
        resolver.completeAdmit(0, true);
        QCOMPARE(m_core->queue().size(), std::size_t(1));
        QVERIFY(committed.isEmpty());
        QCOMPARE(resolver.releasedLeaseIds, QStringList{"lease-late-replace"});
        QVERIFY(m_backend->playedUrls.isEmpty());

        QVector<PlaybackSessionEvent> matchingEnded;
        for (const PlaybackSessionEvent &ev : std::as_const(sessionEvents)) {
            if (ev.sessionId == startedSessionId && ev.kind == PlaybackSessionEvent::Kind::Ended) {
                matchingEnded.push_back(ev);
            }
        }
        QCOMPARE(matchingEnded.size(), 1);
        QCOMPARE(matchingEnded.first().endReason, PlaybackSessionEvent::EndReason::Replaced);
        QCOMPARE(matchingEnded.first().eventSeq, 2u);
    }

    // (c3) Manual queue row appended while async durable admission is in-flight:
    // clears pending admission/tracker immediately and settles late admission
    // success with one matching Ended report without touching the manual row.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        resolver.releasedLeaseIds.clear();
        QStringList committed;
        QVector<PlaybackSessionEvent> sessionEvents;
        auto eventConn = m_core->playbackSessionEvent.connectScoped(
            [&sessionEvents](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });
        const auto disconnectEvents = qScopeGuard([&] { eventConn.disconnect(); });

        const QVector<Track> candidates = {extTrack(QStringLiteral("queue-edit-mid-admit"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back(QString::fromStdString(pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        emit m_backend->finished();
        QCOMPARE(resolver.resolveRequests.size(), 1);
        resolver.completeResolveOk(0, QStringLiteral("lease-queue-edit"));
        QCOMPARE(resolver.admitRequests.size(), 1);
        const QString startedSessionId = QString::fromStdString(resolver.admitRequests.first().event.sessionId);
        QVERIFY(!startedSessionId.isEmpty());

        sessionEvents.clear();
        m_core->appendTracks(makeTracks({"/manual-added"}));
        QCOMPARE(m_core->queue().size(), std::size_t(2));
        QCOMPARE(m_core->queue().at(1).path, std::string("/manual-added"));

        resolver.completeAdmit(0, true);
        QCOMPARE(m_core->queue().size(), std::size_t(2));
        QCOMPARE(m_core->queue().at(1).path, std::string("/manual-added"));
        QVERIFY(committed.isEmpty());
        QCOMPARE(resolver.releasedLeaseIds, QStringList{"lease-queue-edit"});
        QVERIFY(m_backend->playedUrls.isEmpty());

        QVector<PlaybackSessionEvent> matchingEnded;
        for (const PlaybackSessionEvent &ev : std::as_const(sessionEvents)) {
            if (ev.sessionId == startedSessionId && ev.kind == PlaybackSessionEvent::Kind::Ended) {
                matchingEnded.push_back(ev);
            }
        }
        QCOMPARE(matchingEnded.size(), 1);
        QCOMPARE(matchingEnded.first().endReason, PlaybackSessionEvent::EndReason::Replaced);
        QCOMPARE(matchingEnded.first().eventSeq, 2u);
    }

    // (c4) Radio pick commit callback refuses after durable admission succeeds:
    // releases lease, keeps row out of queue, and emits one matching Ended report.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        resolver.releasedLeaseIds.clear();
        QVector<PlaybackSessionEvent> sessionEvents;
        auto eventConn = m_core->playbackSessionEvent.connectScoped(
            [&sessionEvents](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });
        const auto disconnectEvents = qScopeGuard([&] { eventConn.disconnect(); });

        const QVector<Track> candidates = {extTrack(QStringLiteral("commit-refused"))};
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

        emit m_backend->finished();
        QCOMPARE(resolver.resolveRequests.size(), 1);
        resolver.completeResolveOk(0, QStringLiteral("lease-commit-refused"));
        QCOMPARE(resolver.admitRequests.size(), 1);
        const QString startedSessionId = QString::fromStdString(resolver.admitRequests.first().event.sessionId);
        QVERIFY(!startedSessionId.isEmpty());

        sessionEvents.clear();
        resolver.completeAdmit(0, true);
        QCOMPARE(m_core->queue().size(), std::size_t(1));
        QCOMPARE(resolver.releasedLeaseIds, QStringList{"lease-commit-refused"});
        QVERIFY(m_backend->playedUrls.isEmpty());

        QVector<PlaybackSessionEvent> matchingEnded;
        for (const PlaybackSessionEvent &ev : std::as_const(sessionEvents)) {
            if (ev.sessionId == startedSessionId && ev.kind == PlaybackSessionEvent::Kind::Ended) {
                matchingEnded.push_back(ev);
            }
        }
        QCOMPARE(matchingEnded.size(), 1);
        QCOMPARE(matchingEnded.first().endReason, PlaybackSessionEvent::EndReason::Skipped);
        QCOMPARE(matchingEnded.first().eventSeq, 2u);
    }

    // (c5) Superseded admission that fails (ok=false) emits no Ended report
    // and never disturbs a newer playing session.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        resolver.releasedLeaseIds.clear();
        QVector<PlaybackSessionEvent> sessionEvents;
        auto eventConn = m_core->playbackSessionEvent.connectScoped(
            [&sessionEvents](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });
        const auto disconnectEvents = qScopeGuard([&] { eventConn.disconnect(); });

        const QVector<Track> candidates = {extTrack(QStringLiteral("superseded-admit-fail"))};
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

        emit m_backend->finished();
        QCOMPARE(resolver.resolveRequests.size(), 1);
        resolver.completeResolveOk(0, QStringLiteral("lease-superseded-fail"));
        QCOMPARE(resolver.admitRequests.size(), 1);
        const QString supersededSessionId = QString::fromStdString(resolver.admitRequests.first().event.sessionId);

        m_core->appendTracks(makeTracks({"/new-active"}));
        m_core->playAt(1);
        sessionEvents.clear();

        resolver.completeAdmit(0, false, QStringLiteral("storage unavailable"));
        QCOMPARE(resolver.releasedLeaseIds, QStringList{"lease-superseded-fail"});
        QCOMPARE(m_core->currentTrack().path, std::string("/new-active"));
        QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);
        for (const PlaybackSessionEvent &ev : std::as_const(sessionEvents)) {
            QVERIFY2(ev.sessionId != supersededSessionId,
                     "Failed durable admission must not emit Ended");
            QVERIFY2(ev.kind != PlaybackSessionEvent::Kind::Ended,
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
        QVector<PlaybackSessionEvent> sessionEvents;
        auto eventConn = m_core->playbackSessionEvent.connectScoped(
            [&sessionEvents](const PlaybackSessionEvent &ev) { sessionEvents.push_back(ev); });
        const auto disconnectEvents = qScopeGuard([&] { eventConn.disconnect(); });

        const QVector<Track> candidates = {extTrack(QStringLiteral("resolver-removed-on-index"))};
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

        emit m_backend->finished();
        QCOMPARE(resolver.resolveRequests.size(), 1);
        resolver.completeResolveOk(0, QStringLiteral("lease-resolver-removed"),
                                   QStringLiteral("https://example.invalid/withdrawn"));
        QCOMPARE(resolver.admitRequests.size(), 1);
        const QString startedSessionId = QString::fromStdString(resolver.admitRequests.first().event.sessionId);
        QVERIFY(!startedSessionId.isEmpty());

        bool detachedInIndexSignal = false;
        auto indexConn = m_core->currentIndexChanged.connectScoped([this, &detachedInIndexSignal](int index, bool) {
                if (index == 1 && !detachedInIndexSignal) {
                    detachedInIndexSignal = true;
                    m_core->setMediaResolver(nullptr);
                }
            });
        const auto restoreResolver = qScopeGuard([&] {
            indexConn.disconnect();
            m_core->setMediaResolver(&resolver);
        });

        sessionEvents.clear();
        resolver.completeAdmit(0, true);
        QVERIFY(detachedInIndexSignal);
        QVERIFY(m_backend->playedUrls.isEmpty());

        QVector<PlaybackSessionEvent> matchingEnded;
        for (const PlaybackSessionEvent &ev : std::as_const(sessionEvents)) {
            if (ev.sessionId == startedSessionId && ev.kind == PlaybackSessionEvent::Kind::Ended) {
                matchingEnded.push_back(ev);
            }
        }
        QCOMPARE(matchingEnded.size(), 1);
        QCOMPARE(matchingEnded.first().endReason, PlaybackSessionEvent::EndReason::Replaced);
        QCOMPARE(matchingEnded.first().eventSeq, 2u);
    }

    // (c7) Direct PlaybackSessionTracker::eventReady listener starts, admits,
    // and publishes a second session when the first settles: the second session
    // survives settlement intact and emits Ended when stopped.
    {
        PlaybackSessionTracker tracker;
        const Track firstTrack = extTrack(QStringLiteral("reentrant-first"));
        const Track secondTrack = extTrack(QStringLiteral("reentrant-second"));
        PlayableSource firstSource;
        firstSource.connectionId = "conn-1";
        PlayableSource secondSource;
        secondSource.connectionId = "conn-2";

        tracker.stage(firstTrack, firstSource, true, 1);
        const PlaybackSessionEvent firstStart = tracker.prepareDurableStart();
        QVERIFY(tracker.isAdmitting());

        QString secondSessionId;
        QVector<PlaybackSessionEvent> events;
        auto conn = tracker.eventReady.connectScoped([&](const PlaybackSessionEvent &ev) {
                events.push_back(ev);
                if (ev.sessionId == firstStart.sessionId
                    && ev.kind == PlaybackSessionEvent::Kind::Ended
                    && secondSessionId.isEmpty()) {
                    tracker.stage(secondTrack, secondSource, true, 2);
                    const PlaybackSessionEvent secondStart = tracker.prepareDurableStart();
                    secondSessionId = QString::fromStdString(secondStart.sessionId);
                    tracker.publishDurableStart(secondStart);
                }
            });
        const auto disconnectTracker = qScopeGuard([&] { conn.disconnect(); });

        tracker.settleAdmittedStart(firstStart, PlaybackSessionEvent::EndReason::Replaced);
        QVERIFY(!secondSessionId.isEmpty());
        QCOMPARE(tracker.currentSessionId(), secondSessionId);
        QVERIFY(tracker.hasSession());
        QVERIFY(!tracker.isAdmitting());

        tracker.end(PlaybackSessionEvent::EndReason::Stopped);
        QVERIFY(tracker.currentSessionId().empty());
        int firstEnded = 0;
        int secondEnded = 0;
        for (const PlaybackSessionEvent &ev : std::as_const(events)) {
            if (ev.kind != PlaybackSessionEvent::Kind::Ended) continue;
            if (ev.sessionId == firstStart.sessionId) ++firstEnded;
            if (ev.sessionId == secondSessionId) ++secondEnded;
        }
        QCOMPARE(firstEnded, 1);
        QCOMPARE(secondEnded, 1);
    }

    // (d) Control: async resolve + async admission succeed -> row enters queue,
    // commits once, plays, and keeps its active lease.
    {
        resolver.resolveRequests.clear();
        resolver.admitRequests.clear();
        resolver.releasedLeaseIds.clear();
        QStringList committed;
        const QVector<Track> candidates = {extTrack(QStringLiteral("admit-ok"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back(QString::fromStdString(pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        emit m_backend->finished();
        QCOMPARE(resolver.resolveRequests.size(), 1);
        QCOMPARE(m_core->queue().size(), std::size_t(1));
        resolver.completeResolveOk(0, QStringLiteral("lease-admit-ok"),
                                   QStringLiteral("https://example.invalid/admit-ok"));
        QCOMPARE(resolver.admitRequests.size(), 1);
        QCOMPARE(m_core->queue().size(), std::size_t(1));
        QVERIFY(committed.isEmpty());

        resolver.completeAdmit(0, true);
        QCOMPARE(m_core->queue().size(), std::size_t(2));
        QCOMPARE(m_core->queue().at(1).path, candidates.first().path);
        QCOMPARE(committed, QStringList{QString::fromStdString(candidates.first().path)});
        QVERIFY(resolver.releasedLeaseIds.isEmpty());
        QCOMPARE(m_backend->playedUrls, QVector<QString>{QString(QStringLiteral("https://example.invalid/admit-ok"))});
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
        QStringList committed;
        const QVector<Track> candidates = {makeTrack(QStringLiteral("/withdrawn-only.dsf"))};
        m_core->resetQueue(makeTracks({"/seed"}));
        m_core->setRadioProvider(
            [&candidates](int, const std::unordered_set<std::string> &exclude) {
                for (const Track &c : candidates) {
                    if (!exclude.contains(c.path)) return std::vector<Track>{c};
                }
                return std::vector<Track>{};
            },
            [&committed](const Track &pick) {
                committed.push_back(QString::fromStdString(pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        emit m_backend->finished();
        QVERIFY(m_core->pendingDsdTakeoverRequest().has_value());
        QCOMPARE(m_core->pendingDsdTakeoverRequest()->track.path, std::string("/withdrawn-only.dsf"));
        QCOMPARE(m_core->queue().size(), std::size_t(1));
        QVERIFY(committed.isEmpty());

        muzaiten::test::NativeSignalSpy unresolvableSpy(m_core.get()->trackUnresolvable);
        dsdResolvable = false;
        m_core->resolveDsdTakeover(true);

        QCOMPARE(unresolvableSpy.count(), 1);
        QCOMPARE(unresolvableSpy.first().first().value<Track>().path, std::string("/withdrawn-only.dsf"));
        QCOMPARE(m_core->queue().size(), std::size_t(1));
        QVERIFY(committed.isEmpty());
        QVERIFY(m_backend->playedUrls.isEmpty());
        QCOMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
    }

    // (b) Withdrawn path with playable fallback: skips the stale DSD pick
    // without committing or sending its URL, and plays/commits the fallback.
    {
        dsdResolvable = true;
        QStringList committed;
        const QVector<Track> candidates = {
            makeTrack(QStringLiteral("/withdrawn-dsd.dsf")),
            makeTrack(QStringLiteral("/live-fallback.flac")),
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
                committed.push_back(QString::fromStdString(pick.path));
                return true;
            });
        m_core->setRadioActive(true);
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        emit m_backend->finished();
        QVERIFY(m_core->pendingDsdTakeoverRequest().has_value());
        QCOMPARE(m_core->queue().size(), std::size_t(1));

        dsdResolvable = false;
        m_core->resolveDsdTakeover(true);

        QCOMPARE(m_core->queue().size(), std::size_t(2));
        QCOMPARE(m_core->queue().at(1).path, std::string("/live-fallback.flac"));
        QCOMPARE(committed, QStringList{"/live-fallback.flac"});
        QCOMPARE(m_backend->playedUrls, QVector<QString>{fileUrl(QStringLiteral("/live-fallback.flac"))});
    }
}

void PlayerCoreTest::insertTracksAtAdjustsCurrentIndexAndIsUndoable()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}));
    m_core->playAt(1);
    QVERIFY(!m_core->canUndoQueueEdit());

    m_core->insertTracksAt(1, makeTracks({"/x", "/y"}));
    QCOMPARE(m_core->queue().size(), std::size_t(5));
    QCOMPARE(m_core->queue().at(0).path, std::string("/a"));
    QCOMPARE(m_core->queue().at(1).path, std::string("/x"));
    QCOMPARE(m_core->queue().at(2).path, std::string("/y"));
    QCOMPARE(m_core->queue().at(3).path, std::string("/b"));
    QCOMPARE(m_core->queueIndex(), 3);
    QVERIFY(m_core->canUndoQueueEdit());

    QVERIFY(m_core->undoQueueEdit());
    QCOMPARE(m_core->queue().size(), std::size_t(3));
    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->currentTrack().path, std::string("/b"));
    QVERIFY(m_core->canRedoQueueEdit());

    QVERIFY(m_core->redoQueueEdit());
    QCOMPARE(m_core->queue().size(), std::size_t(5));
    QCOMPARE(m_core->queueIndex(), 3);
    QCOMPARE(m_core->queue().at(1).path, std::string("/x"));
}

void PlayerCoreTest::deduplicateQueueKeepsPlayingOccurrenceAndSupportsUndoRedo()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/a", "/c", "/b"}));
    m_core->playAt(2); // currently playing the SECOND "/a"

    const int removed = m_core->deduplicateQueue();
    QCOMPARE(removed, 2);
    QCOMPARE(m_core->queue().size(), std::size_t(3));
    QCOMPARE(m_core->queue().at(0).path, std::string("/b"));
    QCOMPARE(m_core->queue().at(1).path, std::string("/a"));
    QCOMPARE(m_core->queue().at(2).path, std::string("/c"));
    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->currentTrack().path, std::string("/a"));

    QCOMPARE(m_core->deduplicateQueue(), 0);

    QVERIFY(m_core->undoQueueEdit());
    QCOMPARE(m_core->queue().size(), std::size_t(5));
    QCOMPARE(m_core->queueIndex(), 2);

    QVERIFY(m_core->redoQueueEdit());
    QCOMPARE(m_core->queue().size(), std::size_t(3));
    QCOMPARE(m_core->queueIndex(), 1);
}

void PlayerCoreTest::multiStepQueueUndoRedoPreservesPlayback()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d"}));
    m_core->playAt(1); // playing /b
    const qsizetype playsBefore = m_backend->playedUrls.size();

    m_core->moveRows({0, 2}, 4); // [/b, /d, /a, /c], current /b at 0
    QCOMPARE(m_core->queue().at(0).path, std::string("/b"));
    QCOMPARE(m_core->queueIndex(), 0);

    m_core->removeRows({1}); // [/b, /a, /c]
    QCOMPARE(m_core->queue().size(), std::size_t(3));

    QVERIFY(m_core->undoQueueEdit()); // back to [/b, /d, /a, /c]
    QCOMPARE(m_core->queue().size(), std::size_t(4));
    QCOMPARE(m_core->queue().at(1).path, std::string("/d"));
    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_backend->playedUrls.size(), playsBefore);

    QVERIFY(m_core->undoQueueEdit()); // back to [/a, /b, /c, /d], current /b at 1
    QCOMPARE(m_core->queue().at(0).path, std::string("/a"));
    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_backend->playedUrls.size(), playsBefore);

    QVERIFY(!m_core->undoQueueEdit());
    QVERIFY(m_core->redoQueueEdit());
    QCOMPARE(m_core->queue().at(0).path, std::string("/b"));
    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_backend->playedUrls.size(), playsBefore);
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
    QVERIFY(m_core->currentServiceArtworkSource() != nullptr);
    QCOMPARE(m_core->currentServiceArtworkSource()->artwork.ref, QStringLiteral("art-ref-1"));

    // Simulate rating an un-admitted playing extension track, which assigns
    // localCatalogue + extensionListingId onto the queue row mid-playback.
    LocalCatalogueIdentity identity;
    identity.recording = "recording_01testrec";
    identity.observedRecording = identity.recording;
    identity.canonicalRecording = identity.recording;
    m_core->patchExtensionIdentity(ext.path, identity, "listing_01testlist",
                                   PlayerCore::ExtensionIdentityScope{.publicScope = false, .connectionId = "conn-1"});

    QVERIFY(m_core->currentServiceArtworkSource() != nullptr);
    QCOMPARE(m_core->currentServiceArtworkSource()->artwork.ref, QStringLiteral("art-ref-1"));
    QCOMPARE(m_core->currentServiceArtworkSource()->listingId, QStringLiteral("listing_01testlist"));
    QCOMPARE(m_core->currentTrack().extensionListingId, std::string("listing_01testlist"));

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
    QVERIFY(m_core->queue().at(0).localCatalogue.has_value());
    QCOMPARE(m_core->queue().at(0).localCatalogue->recording, std::string("recording_01accounta"));
    QCOMPARE(m_core->queue().at(0).extensionListingId, std::string("listing_01accounta"));
    QVERIFY(!m_core->queue().at(1).localCatalogue.has_value());
    QVERIFY(m_core->queue().at(1).extensionListingId.empty());
    QVERIFY(!m_core->queue().at(2).localCatalogue.has_value());
    QVERIFY(m_core->queue().at(2).extensionListingId.empty());

    // Restore original single-row queue for the duration backfill check below.
    m_core->resetQueue({ext});
    m_core->playAt(0);
    m_core->patchExtensionIdentity(ext.path, identity, "listing_01testlist",
                                   PlayerCore::ExtensionIdentityScope{.publicScope = false, .connectionId = "conn-1"});

    // Duration resolved by the backend backfills the playing row without resetting playback.
    const qsizetype playsBefore = m_backend->playedUrls.size();
    m_core->backfillCurrentTrackDuration(215000);
    QCOMPARE(m_core->currentTrack().durationMs, 215000LL);
    QCOMPARE(m_core->queue().at(0).durationMs, 215000LL);
    QCOMPARE(m_backend->playedUrls.size(), playsBefore);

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
    muzaiten::test::NativeSignalSpy backfillSpy(m_core.get()->extensionTrackMetadataBackfilled);

    Track ext;
    ext.path = MediaRef{"org.muzaiten.ytm", "vid-bf-1"}.toUri();
    ext.title = "Sparse Track";
    ext.artistName = "Initial Artist";
    ext.extensionConnectionId = "conn-1";

    m_core->resetQueue({ext, ext});
    m_core->playAt(0);

    QCOMPARE(m_core->currentTrack().albumTitle, std::string("Backfilled Album"));
    QCOMPARE(m_core->currentTrack().date, std::string("2024"));
    QCOMPARE(m_core->currentTrack().durationMs, 204000LL);
    QCOMPARE(m_core->currentTrack().trackNumber, 3);
    QCOMPARE(m_core->currentTrack().extensionLikeStatus, std::string("like"));
    // Existing artistName should be preserved (only missing fields are backfilled).
    QCOMPARE(m_core->currentTrack().artistName, std::string("Initial Artist"));
    // Both matching queue rows received the backfilled facts.
    QCOMPARE(m_core->queue().at(0).albumTitle, std::string("Backfilled Album"));
    QCOMPARE(m_core->queue().at(1).date, std::string("2024"));
    QCOMPARE(backfillSpy.count(), 1);

    // Rating edits must NOT emit extensionTrackMetadataBackfilled.
    m_core->updateTrackRating(ext.path, 80, true, false);
    m_core->applyRatingSync(ext.path, 100);
    QCOMPARE(backfillSpy.count(), 1);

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
    muzaiten::test::NativeSignalSpy changedSpy(m_core.get()->queueTracksChanged);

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

    QVERIFY(m_core->mergeExtensionTrackMetadata(updates));
    QCOMPARE(changedSpy.count(), 1);
    QCOMPARE(m_core->queue().at(0).date, std::string("2024-03-15"));
    QCOMPARE(m_core->queue().at(0).extensionAlbumKey, std::string("MPREb_123"));
    QCOMPARE(m_core->queue().at(0).extensionArtworkRef, std::string("art-123"));
    QCOMPARE(m_core->queue().at(0).extensionArtworkSha256, std::string(64, 'a'));
    QCOMPARE(m_core->queue().at(0).effectiveRating0To100, 80);
    QVERIFY(m_core->queue().at(0).hasUserRating);
    QCOMPARE(m_core->queue().at(1).albumTitle, std::string("Album X"));
    QCOMPARE(m_core->queue().at(1).date, std::string("2024-03-15"));

    // Merging the exact same metadata again is a no-op and does not emit redundant signals.
    QVERIFY(!m_core->mergeExtensionTrackMetadata(updates));
    QCOMPARE(changedSpy.count(), 1);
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
    const QScopeGuard detach([this] { m_core->setMediaResolver(nullptr); });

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
    // synchronously inside the signal handlers so the old QList buffer is freed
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

    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->currentTrack().path, t2.path);
    QCOMPARE(m_core->currentTrack().albumTitle, std::string("Recovered Album"));
    QCOMPARE(m_core->currentTrack().date, std::string("2025"));
    QCOMPARE(m_core->queue().at(1).albumTitle, std::string("Recovered Album"));
    QVERIFY(!m_backend->sourceIdentities.isEmpty());
    QCOMPARE(m_backend->sourceIdentities.last().first, t2.path);
    QCOMPARE(m_backend->sourceIdentities.last().second, QString(QStringLiteral("http://127.0.0.1:42421/stream/Track2")));
    QCOMPARE(m_backend->playedUrls.last(), QString(QStringLiteral("http://127.0.0.1:42421/stream/Track2")));
}

void PlayerCoreTest::freshServiceLikeStateReplacesExisting()
{
    struct LikeResolver final : MediaResolver {
        QString nextLikeStatus;
        QString nextConnectionId = QStringLiteral("conn-B");
        int resolveCount = 0;
        Async::RequestId resolve(const Track &track, ResolvePurpose, Done done) override
        {
            ++resolveCount;
            PlayableSource src;
            src.url = "http://127.0.0.1:42422/stream/" + std::to_string(resolveCount);
            src.extensionId = "example.ext";
            src.mediaPath = track.path;
            src.connectionId = track.extensionConnectionId.empty() ? nextConnectionId.toStdString() : track.extensionConnectionId;
            src.queueOccurrenceId = track.queueOccurrenceId;
            src.lease.extensionId = src.extensionId;
            src.lease.leaseId = "lease-" + std::to_string(resolveCount);
            src.lease.occurrenceId = track.queueOccurrenceId;
            src.lease.connectionId = src.connectionId;
            src.lease.expiresAtMs = QDateTime::currentMSecsSinceEpoch() + 60000;
            src.metadata.likeStatus = nextLikeStatus.toStdString();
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
    const QScopeGuard detach([this] { m_core->setMediaResolver(nullptr); });

    const std::string sharedPath = MediaRef{"example.ext", "item-like"}.toUri();
    auto makeRow = [&](const QString &connId, const QString &likeStatus) {
        Track row;
        row.path = sharedPath;
        row.title = "Like Track";
        row.artistName = "Artist";
        row.extensionConnectionId = connId.toStdString();
        row.extensionLikeStatus = likeStatus.toStdString();
        return row;
    };

    // Queue the same extension URI under conn-A (row 0), conn-B (rows 1 & 2), and unpinned (row 3).
    m_core->resetQueue({
        makeRow(QStringLiteral("conn-A"), QStringLiteral("like")),
        makeRow(QStringLiteral("conn-B"), QStringLiteral("like")),
        makeRow(QStringLiteral("conn-B"), QStringLiteral("like")),
        makeRow(QString(), QStringLiteral("like")),
    });

    muzaiten::test::NativeSignalSpy rowsSpy(m_core.get()->queueTracksChanged);
    muzaiten::test::NativeSignalSpy backfillSpy(m_core.get()->extensionTrackMetadataBackfilled);
    muzaiten::test::NativeSignalSpy updatedSpy(m_core.get()->currentTrackUpdated);

    // 1. Fresh indifferent observation from media.resolve on conn-B replaces conn-B rows only;
    //    conn-A and unpinned occurrences stay untouched and never have their connection ID rewritten.
    resolver.nextLikeStatus = QStringLiteral("indifferent");
    m_core->playAt(1);
    QCOMPARE(m_core->currentTrack().extensionConnectionId, std::string("conn-B"));
    QCOMPARE(m_core->currentTrack().extensionLikeStatus, std::string("indifferent"));
    QCOMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("indifferent"));
    QCOMPARE(m_core->queue().at(2).extensionLikeStatus, std::string("indifferent"));
    QCOMPARE(m_core->queue().at(0).extensionConnectionId, std::string("conn-A"));
    QCOMPARE(m_core->queue().at(0).extensionLikeStatus, std::string("like"));
    QCOMPARE(m_core->queue().at(3).extensionConnectionId, QString());
    QCOMPARE(m_core->queue().at(3).extensionLikeStatus, std::string("like"));
    QVERIFY(rowsSpy.count() >= 1);
    QCOMPARE(backfillSpy.count(), 1);

    // 2. mergeExtensionTrackMetadata matches by (connection, item) and replaces like state on any fresh observation.
    rowsSpy.clear();
    updatedSpy.clear();
    Track dislikeUpdate;
    dislikeUpdate.path = sharedPath;
    dislikeUpdate.extensionConnectionId = "conn-B";
    dislikeUpdate.extensionLikeStatus = "dislike";
    QVERIFY(m_core->mergeExtensionTrackMetadata({dislikeUpdate}));
    QCOMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("dislike"));
    QCOMPARE(m_core->queue().at(2).extensionLikeStatus, std::string("dislike"));
    QCOMPARE(m_core->currentTrack().extensionLikeStatus, std::string("dislike"));
    QCOMPARE(m_core->queue().at(0).extensionConnectionId, std::string("conn-A"));
    QCOMPARE(m_core->queue().at(0).extensionLikeStatus, std::string("like"));
    QCOMPARE(m_core->queue().at(3).extensionConnectionId, QString());
    QCOMPARE(m_core->queue().at(3).extensionLikeStatus, std::string("like"));
    QCOMPARE(rowsSpy.count(), 1);
    QCOMPARE(updatedSpy.count(), 1);

    Track indifferentUpdate;
    indifferentUpdate.path = sharedPath;
    indifferentUpdate.extensionConnectionId = "conn-B";
    indifferentUpdate.extensionLikeStatus = "indifferent";
    QVERIFY(m_core->mergeExtensionTrackMetadata({indifferentUpdate}));
    QCOMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("indifferent"));
    QCOMPARE(m_core->queue().at(2).extensionLikeStatus, std::string("indifferent"));
    QCOMPARE(m_core->currentTrack().extensionLikeStatus, std::string("indifferent"));
    QCOMPARE(m_core->queue().at(0).extensionLikeStatus, std::string("like"));

    Track likeUpdate;
    likeUpdate.path = sharedPath;
    likeUpdate.extensionConnectionId = "conn-B";
    likeUpdate.extensionLikeStatus = "like";
    QVERIFY(m_core->mergeExtensionTrackMetadata({likeUpdate}));
    QCOMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("like"));
    QCOMPARE(m_core->queue().at(2).extensionLikeStatus, std::string("like"));
    QCOMPARE(m_core->currentTrack().extensionLikeStatus, std::string("like"));

    // 3. Partial patch without like_status (empty = unobserved) preserves existing observed state.
    Track artOnlyPatch;
    artOnlyPatch.path = sharedPath;
    artOnlyPatch.extensionConnectionId = "conn-B";
    artOnlyPatch.extensionArtworkRef = "art-ref-1";
    QVERIFY(m_core->mergeExtensionTrackMetadata({artOnlyPatch}));
    QCOMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("like"));
    QCOMPARE(m_core->currentTrack().extensionLikeStatus, std::string("like"));
    QVERIFY(m_core->queue().at(0).extensionArtworkRef.empty());

    // 4. Revalidate path (sibling caller of applySourceMetadata) replaces like state on conn-B only.
    rowsSpy.clear();
    updatedSpy.clear();
    backfillSpy.clear();
    resolver.nextLikeStatus = QStringLiteral("dislike");
    emit m_backend->serviceSourceOpenBlocked(0, true);
    QCOMPARE(m_core->currentTrack().extensionLikeStatus, std::string("dislike"));
    QCOMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("dislike"));
    QCOMPARE(m_core->queue().at(2).extensionLikeStatus, std::string("dislike"));
    QCOMPARE(m_core->queue().at(0).extensionConnectionId, std::string("conn-A"));
    QCOMPARE(m_core->queue().at(0).extensionLikeStatus, std::string("like"));
    QCOMPARE(m_core->queue().at(3).extensionConnectionId, QString());
    QCOMPARE(m_core->queue().at(3).extensionLikeStatus, std::string("like"));
    QCOMPARE(rowsSpy.count(), 1);
    QCOMPARE(updatedSpy.count(), 1);
    QCOMPARE(backfillSpy.count(), 1);

    // 5. Gapless advance path (sibling caller of applySourceMetadata) also isolates conn-B from conn-A/unpinned.
    resolver.nextLikeStatus = QStringLiteral("indifferent");
    emit m_backend->aboutToNeedNext();
    m_core->prepareNext();
    emit m_backend->preparedTrackStarted();
    QCOMPARE(m_core->queueIndex(), 2);
    QCOMPARE(m_core->currentTrack().extensionConnectionId, std::string("conn-B"));
    QCOMPARE(m_core->currentTrack().extensionLikeStatus, std::string("indifferent"));
    QCOMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("indifferent"));
    QCOMPARE(m_core->queue().at(2).extensionLikeStatus, std::string("indifferent"));
    QCOMPARE(m_core->queue().at(0).extensionConnectionId, std::string("conn-A"));
    QCOMPARE(m_core->queue().at(0).extensionLikeStatus, std::string("like"));
    QCOMPARE(m_core->queue().at(3).extensionConnectionId, QString());
    QCOMPARE(m_core->queue().at(3).extensionLikeStatus, std::string("like"));

    // 6. When conn-A is playing, a conn-B merge update must NOT overwrite currentTrack (conn-A).
    resolver.nextLikeStatus = QStringLiteral("like");
    m_core->playAt(0);
    QCOMPARE(m_core->currentTrack().extensionConnectionId, std::string("conn-A"));
    QCOMPARE(m_core->currentTrack().extensionLikeStatus, std::string("like"));
    updatedSpy.clear();
    Track connBDislike;
    connBDislike.path = sharedPath;
    connBDislike.extensionConnectionId = "conn-B";
    connBDislike.extensionLikeStatus = "dislike";
    QVERIFY(m_core->mergeExtensionTrackMetadata({connBDislike}));
    QCOMPARE(m_core->queue().at(1).extensionLikeStatus, std::string("dislike"));
    QCOMPARE(m_core->queue().at(2).extensionLikeStatus, std::string("dislike"));
    QCOMPARE(m_core->queue().at(0).extensionConnectionId, std::string("conn-A"));
    QCOMPARE(m_core->queue().at(0).extensionLikeStatus, std::string("like"));
    QCOMPARE(m_core->currentTrack().extensionConnectionId, std::string("conn-A"));
    QCOMPARE(m_core->currentTrack().extensionLikeStatus, std::string("like"));
    QCOMPARE(updatedSpy.count(), 0);

    // 7. Resolving an unpinned row carrying an older like with NO like_status (unobserved)
    //    assigns the resolved connection, clears the unscoped like on both currentTrack and the
    //    active queue row, and publishes queueTracksChanged without touching other accounts.
    rowsSpy.clear();
    updatedSpy.clear();
    backfillSpy.clear();
    resolver.nextConnectionId = QStringLiteral("conn-B");
    resolver.nextLikeStatus.clear();
    QCOMPARE(m_core->queue().at(3).extensionConnectionId, QString());
    QCOMPARE(m_core->queue().at(3).extensionLikeStatus, std::string("like"));
    m_core->playAt(3);
    QCOMPARE(m_core->currentTrack().extensionConnectionId, std::string("conn-B"));
    QCOMPARE(m_core->currentTrack().extensionLikeStatus, QString());
    QCOMPARE(m_core->queue().at(3).extensionConnectionId, std::string("conn-B"));
    QCOMPARE(m_core->queue().at(3).extensionLikeStatus, QString());
    QCOMPARE(m_core->queue().at(0).extensionConnectionId, std::string("conn-A"));
    QCOMPARE(m_core->queue().at(0).extensionLikeStatus, std::string("like"));
    QCOMPARE(rowsSpy.count(), 1);
    QVERIFY(rowsSpy.at(0).at(0).value<QVector<int>>().contains(3));
    QCOMPARE(backfillSpy.count(), 0);

    // 8. A pin-only resolve (unpinned row with no prior like and empty metadata) still emits
    //    queueTracksChanged for the pinned row without spuriously triggering metadata backfill.
    m_core->appendTracks({makeRow(QString(), QString())});
    const int pinOnlyRow = m_core->queue().size() - 1;
    rowsSpy.clear();
    backfillSpy.clear();
    resolver.nextConnectionId = QStringLiteral("conn-B");
    resolver.nextLikeStatus.clear();
    m_core->playAt(pinOnlyRow);
    QCOMPARE(m_core->currentTrack().extensionConnectionId, std::string("conn-B"));
    QCOMPARE(m_core->currentTrack().extensionLikeStatus, QString());
    QCOMPARE(m_core->queue().at(pinOnlyRow).extensionConnectionId, std::string("conn-B"));
    QCOMPARE(rowsSpy.count(), 1);
    QVERIFY(rowsSpy.at(0).at(0).value<QVector<int>>().contains(pinOnlyRow));
    QCOMPARE(backfillSpy.count(), 0);

    // 9. Resolving an unpinned row carrying an older like WITH a fresh observation replaces the
    //    like state with the new observation under the resolved connection.
    m_core->appendTracks({makeRow(QString(), QStringLiteral("like"))});
    const int freshPinRow = m_core->queue().size() - 1;
    rowsSpy.clear();
    backfillSpy.clear();
    resolver.nextConnectionId = QStringLiteral("conn-B");
    resolver.nextLikeStatus = QStringLiteral("dislike");
    m_core->playAt(freshPinRow);
    QCOMPARE(m_core->currentTrack().extensionConnectionId, std::string("conn-B"));
    QCOMPARE(m_core->currentTrack().extensionLikeStatus, std::string("dislike"));
    QCOMPARE(m_core->queue().at(freshPinRow).extensionConnectionId, std::string("conn-B"));
    QCOMPARE(m_core->queue().at(freshPinRow).extensionLikeStatus, std::string("dislike"));
    QCOMPARE(rowsSpy.count(), 1);
    QVERIFY(rowsSpy.at(0).at(0).value<QVector<int>>().contains(freshPinRow));
    QCOMPARE(backfillSpy.count(), 1);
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
        QHash<QString, ServiceRouteResult> routesByPath;
        QHash<QString, QString> waitByPath;
        QVector<Pending> pending;
        bool asyncResolve = false;

        std::optional<ServiceRouteResult> trackRoute(
            const Track &track, ServiceRoutingTable::TrackUse = ServiceRoutingTable::TrackUse::Playback) const override
        {
            if (const auto it = routesByPath.constFind(QString::fromStdString(track.path)); it != routesByPath.cend())
                return it.value();
            return ServiceRouteResult{ServiceRouteResult::Status::Routed, "ext.demo",
                                      "conn-1", "svc", track.path, {}, {}};
        }
        std::string playbackWaitReason(const Track &track, const ServiceRouteResult &route) const override
        {
            if (route.status == ServiceRouteResult::Status::ConnectionsLoading) return route.message;
            return waitByPath.value(QString::fromStdString(track.path)).toStdString();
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
    const QScopeGuard clearResolver([this] { m_core->setMediaResolver(nullptr); });

    const auto makeExt = [](const QString &item) {
        Track t = makeTrack(MediaRef{"ext.demo", item.toStdString()}.toUri());
        t.title = item.toStdString();
        return t;
    };
    const ServiceRouteResult loadingRoute{ServiceRouteResult::Status::ConnectionsLoading, "ext.demo",
                                          {}, "svc", {}, {}, "Waiting for accounts to load"};
    const ServiceRouteResult blockedRoute{ServiceRouteResult::Status::AccountNotSignedIn, "ext.demo",
                                          {}, "svc", {}, {}, "Sign in required."};

    // (a) Non-current removeRows and undo cancel m_routeWait so later routing never hijacks playback.
    {
        const Track t0 = makeTrack(QStringLiteral("/local-0"));
        const Track t1 = makeExt(QStringLiteral("loading-1"));
        resolver.routesByPath.insert(QString::fromStdString(t1.path), loadingRoute);
        m_core->resetQueue({t0, t1}, 0, 1);
        m_core->playAt(1, true, false, true);
        QVERIFY(m_core->hasPendingServiceResolution());
        m_core->removeRows({1});
        QVERIFY(!m_core->hasPendingServiceResolution());
        QVERIFY(m_core->undoQueueEdit());
        QVERIFY(!m_core->hasPendingServiceResolution());
        resolver.routesByPath.remove(QString::fromStdString(t1.path));
        m_core->serviceRoutingChanged();
        QCOMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
        QCOMPARE(m_core->queueIndex(), 0);
    }

    // (b) Queue mutations that move the deferred row (insert before it, move it, clearKeepingCurrent) cancel m_routeWait.
    {
        const Track t0 = makeTrack(QStringLiteral("/local-a"));
        const Track t1 = makeExt(QStringLiteral("loading-move"));
        resolver.routesByPath.insert(QString::fromStdString(t1.path), loadingRoute);
        m_core->resetQueue({t0, t1}, 0, 1);
        m_core->playAt(1, true, false, true);
        QVERIFY(m_core->hasPendingServiceResolution());
        m_core->insertTracksAt(0, {makeTrack(QStringLiteral("/inserted"))});
        QVERIFY(!m_core->hasPendingServiceResolution());

        m_core->resetQueue({t0, t1}, 0, 1);
        m_core->playAt(1, true, false, true);
        QVERIFY(m_core->hasPendingServiceResolution());
        m_core->moveRows({1}, 0);
        QVERIFY(!m_core->hasPendingServiceResolution());

        m_core->resetQueue({t0, t1}, 0, 1);
        m_core->playAt(1, true, false, true);
        QVERIFY(m_core->hasPendingServiceResolution());
        m_core->clearKeepingCurrent();
        QVERIFY(!m_core->hasPendingServiceResolution());
        resolver.routesByPath.remove(QString::fromStdString(t1.path));
    }

    // (c) appendAndPlay onto an already-queued blocked row preserves playNextInsertIndex and cursor.
    {
        const Track t0 = makeTrack(QStringLiteral("/local-play"));
        const Track t1 = makeExt(QStringLiteral("blocked-pn"));
        const Track t2 = makeTrack(QStringLiteral("/local-after"));
        resolver.routesByPath.insert(QString::fromStdString(t1.path), blockedRoute);
        m_core->resetQueue({t0, t1, t2}, 0, 2);
        QCOMPARE(m_core->playNextInsertIndex(), 2);
        muzaiten::test::NativeSignalSpy blockedSpy(m_core.get()->trackStartBlocked);
        m_core->appendAndPlay(t1);
        QCOMPARE(blockedSpy.count(), 1);
        QCOMPARE(m_core->queueIndex(), 0);
        QCOMPARE(m_core->playNextInsertIndex(), 2);
        resolver.routesByPath.remove(QString::fromStdString(t1.path));
    }

    // (d) previous() under Shuffle onto a blocked row checks route before emitting navigation or popping history.
    {
        const Track t0 = makeExt(QStringLiteral("blocked-prev"));
        const Track t1 = makeTrack(QStringLiteral("/local-cur"));
        m_core->setShuffleMode(ShuffleMode::Queue);
        m_core->resetQueue({t0, t1}, 0, 1);
        m_core->playAt(0, true, false, true);
        m_core->playAt(1, true, false, true);
        QCOMPARE(m_core->queueIndex(), 1);
        resolver.routesByPath.insert(QString::fromStdString(t0.path), blockedRoute);
        muzaiten::test::NativeSignalSpy blockedSpy(m_core.get()->trackStartBlocked);
        muzaiten::test::NativeSignalSpy navSpy(m_core.get()->aboutToNavigateWithoutRejecting);
        m_core->previous();
        m_core->previous();
        QCOMPARE(blockedSpy.count(), 2);
        QCOMPARE(navSpy.count(), 0);
        QCOMPARE(m_core->queueIndex(), 1);
        resolver.routesByPath.remove(QString::fromStdString(t0.path));
        m_core->setShuffleMode(ShuffleMode::Off);
    }

    // (e) Resumed deferred auto-next goes through applyAutoNext, preserving shuffle history and collapsing play-next.
    {
        const Track t0 = makeTrack(QStringLiteral("/shuf-0"));
        const Track t1 = makeExt(QStringLiteral("shuf-loading-1"));
        resolver.routesByPath.insert(QString::fromStdString(t1.path), loadingRoute);
        m_core->setShuffleMode(ShuffleMode::Queue);
        m_core->resetQueue({t0, t1}, 0, 2);
        m_core->playAt(0, true, false, false);
        m_core->next();
        QVERIFY(m_core->hasPendingServiceResolution());
        QCOMPARE(m_core->queueIndex(), 0);
        resolver.routesByPath.remove(QString::fromStdString(t1.path));
        m_core->serviceRoutingChanged();
        QCOMPARE(m_core->queueIndex(), 1);
        QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);
        m_core->previous();
        QCOMPARE(m_core->queueIndex(), 0);
        m_core->setShuffleMode(ShuffleMode::Off);
    }

    // (f) Injected async resolve failure on route block (needs_sign_in) stops with trackStartBlocked,
    //     does not record resolve_failed, and does not cascade-skip.
    {
        resolver.asyncResolve = true;
        resolver.pending.clear();
        const Track seed = makeTrack(QStringLiteral("/seed"));
        const Track pick1 = makeExt(QStringLiteral("radio-1"));
        const Track pick2 = makeTrack(QStringLiteral("/radio-fallback-2"));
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
        QVector<PlaybackSessionEvent> events;
        m_core->playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) {
            events.push_back(ev);
        });
        muzaiten::test::NativeSignalSpy blockedSpy(m_core.get()->trackStartBlocked);
        muzaiten::test::NativeSignalSpy skippedSpy(m_core.get()->trackStartSkipped);
        m_core->playAt(0, true, false, false);
        m_core->next();
        QCOMPARE(resolver.pending.size(), 1);
        const int callsBeforeFail = radioCalls;

        resolver.routesByPath.insert(QString::fromStdString(pick1.path), blockedRoute);
        auto req = std::move(resolver.pending.front());
        resolver.pending.clear();
        Async::Result<PlayableSource> fail;
        fail.request = req.id;
        fail.status = Async::Status::Failed;
        fail.error = {"needs_sign_in", "Sign in required."};
        req.done(std::move(fail));

        QCOMPARE(blockedSpy.count(), 1);
        QCOMPARE(skippedSpy.count(), 0);
        QCOMPARE(radioCalls, callsBeforeFail);
        QCOMPARE(m_core->queue().size(), std::size_t(1));
        QCOMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
        const bool anyResolveFailed = std::ranges::any_of(events, [](const PlaybackSessionEvent &ev) {
            return ev.endReason == PlaybackSessionEvent::EndReason::ResolveFailed;
        });
        QVERIFY(!anyResolveFailed);
        m_core->setRadioActive(false);
        m_core->setRadioProvider({});
    }
}

void PlayerCoreTest::publicListingDuplicateMetadataAndArtworkPreservation()
{
    class PublicRouteResolver final : public MediaResolver {
    public:
        QString nextTitle;
        qint64 nextDurationMs = 0;
        QString nextDate;
        QString nextLikeStatus;
        QString nextIsrc;
        QString nextArtRef;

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
            src.artwork.ref = nextArtRef.toStdString();
            src.metadata.title = nextTitle.toStdString();
            src.metadata.durationMs = nextDurationMs;
            src.metadata.date = nextDate.toStdString();
            src.metadata.likeStatus = nextLikeStatus.toStdString();
            src.metadata.isrc = nextIsrc.toStdString();
            res.value = std::move(src);
            done(std::move(res));
            return 1;
        }
        void cancel(Async::RequestId) override {}
    };

    PublicRouteResolver resolver;
    m_core->setMediaResolver(&resolver);
    const QScopeGuard clearResolver([this] { m_core->setMediaResolver(nullptr); });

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
    resolver.nextTitle = QStringLiteral("Resolved Display Title");
    resolver.nextDurationMs = 195000;
    resolver.nextDate = QStringLiteral("2026-05-01");
    resolver.nextLikeStatus = QStringLiteral("like");
    resolver.nextIsrc = QStringLiteral("USRC17607839");
    resolver.nextArtRef = QStringLiteral("green");
    m_core->playAt(0, true, false, false);

    // Playing public row 0 keeps its existing queue artwork hint ("shared"), stays unpinned,
    // rejects account-authenticated date/like/ISRC/artwork, and marks display-only title/duration
    // with account provenance so caches, enrichment, and public admission ignore them.
    QCOMPARE(m_core->queue().at(0).title, std::string("Resolved Display Title"));
    QCOMPARE(m_core->queue().at(0).durationMs, qint64{195000});
    QCOMPARE(m_core->queue().at(0).extensionAccountDisplayMask,
             quint32{Track::AccountDisplayTitle | Track::AccountDisplayDuration});
    QVERIFY(m_core->queue().at(0).date.empty());
    QVERIFY(m_core->queue().at(0).extensionLikeStatus.empty());
    QVERIFY(m_core->queue().at(0).isrc.empty());
    QCOMPARE(m_core->queue().at(0).extensionArtworkRef, std::string("shared"));
    QVERIFY(m_core->queue().at(0).extensionConnectionId.empty());

    // Duplicate public sibling row 1 receives no fields from an account-authenticated reply and stays unpinned.
    QVERIFY(m_core->queue().at(1).title.empty());
    QCOMPARE(m_core->queue().at(1).durationMs, qint64{0});
    QVERIFY(!m_core->queue().at(1).hasAccountDisplayMetadata());
    QVERIFY(m_core->queue().at(1).date.empty());
    QVERIFY(m_core->queue().at(1).extensionLikeStatus.empty());
    QVERIFY(m_core->queue().at(1).isrc.empty());
    QVERIFY(m_core->queue().at(1).extensionArtworkRef.empty());
    QVERIFY(m_core->queue().at(1).extensionConnectionId.empty());
}

void PlayerCoreTest::mediaResolveProvisionalArtworkNeverOverwritesRealCover()
{
    struct ProvisionalArtResolver final : MediaResolver {
        MediaArtworkRef nextArtwork;
        QString nextConnectionId = QStringLiteral("conn-A");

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
            src.connectionId = nextConnectionId.toStdString();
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
    const QScopeGuard clearResolver([this] { m_core->setMediaResolver(nullptr); });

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
    QCOMPARE(m_core->currentTrack().extensionArtworkRef, std::string("art-real-lh3"));
    QCOMPARE(m_core->currentTrack().extensionArtworkProvisional, false);
    QCOMPARE(m_core->queue().at(0).extensionArtworkRef, std::string("art-real-lh3"));
    QCOMPARE(m_core->queue().at(0).extensionArtworkProvisional, false);
    QCOMPARE(m_core->queue().at(1).extensionArtworkRef, std::string("art-real-lh3"));
    QCOMPARE(m_core->queue().at(1).extensionArtworkProvisional, false);

    // 2. Even a non-provisional unverified media.resolve thumbnail must not displace a stored
    //    real catalogue cover (media.resolve uses incomingIsFresherLive=false).
    resolver.nextArtwork = MediaArtworkRef{"art-video-frame", {}, 1280, 720, {}, /*provisional=*/false};
    m_core->playAt(1, true, false, false);
    QCOMPARE(m_core->currentTrack().extensionArtworkRef, std::string("art-real-lh3"));
    QCOMPARE(m_core->currentTrack().extensionArtworkProvisional, false);
    QCOMPARE(m_core->queue().at(0).extensionArtworkRef, std::string("art-real-lh3"));
    QCOMPARE(m_core->queue().at(1).extensionArtworkRef, std::string("art-real-lh3"));

    // 3. Re-applying the same provisional ref via media.resolve preserves provisional=true.
    resolver.nextArtwork = MediaArtworkRef{"art-hqdefault", {}, 480, 360, {}, /*provisional=*/true};
    m_core->playAt(2, true, false, false);
    QCOMPARE(m_core->currentTrack().extensionArtworkRef, std::string("art-hqdefault"));
    QCOMPARE(m_core->currentTrack().extensionArtworkProvisional, true);
    QCOMPARE(m_core->queue().at(2).extensionArtworkRef, std::string("art-hqdefault"));
    QCOMPARE(m_core->queue().at(2).extensionArtworkProvisional, true);

    // 4. A non-provisional media.resolve cover upgrades a stored provisional fallback.
    resolver.nextArtwork = MediaArtworkRef{"art-real-upgrade", {}, 544, 544, {}, /*provisional=*/false};
    m_core->playAt(2, true, false, false);
    QCOMPARE(m_core->currentTrack().extensionArtworkRef, std::string("art-real-upgrade"));
    QCOMPARE(m_core->currentTrack().extensionArtworkProvisional, false);
    QCOMPARE(m_core->queue().at(2).extensionArtworkRef, std::string("art-real-upgrade"));
    QCOMPARE(m_core->queue().at(2).extensionArtworkProvisional, false);

    // 5. An empty stored ref accepts a provisional fallback and marks it provisional=true.
    resolver.nextArtwork = MediaArtworkRef{"art-hqdefault-empty", {}, 480, 360, {}, /*provisional=*/true};
    m_core->playAt(3, true, false, false);
    QCOMPARE(m_core->currentTrack().extensionArtworkRef, std::string("art-hqdefault-empty"));
    QCOMPARE(m_core->currentTrack().extensionArtworkProvisional, true);
    QCOMPARE(m_core->queue().at(3).extensionArtworkRef, std::string("art-hqdefault-empty"));
    QCOMPARE(m_core->queue().at(3).extensionArtworkProvisional, true);
}

void PlayerCoreTest::artworkMetadataPreservesOwnerAndVersion()
{
    using namespace Qt::StringLiterals;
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
    QVERIFY(m_core->mergeExtensionTrackMetadata({pub}));
    QVERIFY(m_core->queue().at(0).extensionArtworkSha256.empty());
    QCOMPARE(m_core->queue().at(0).extensionArtworkWidth, 1200);
    QCOMPARE(m_core->queue().at(1).extensionArtworkSha256, pub.extensionArtworkSha256);

    Track changed = account;
    changed.extensionArtworkSha256 = std::string(64, 'a');
    QVERIFY(m_core->mergeExtensionTrackMetadata({changed}));
    changed.extensionArtworkSha256 = std::string(64, 'b');
    QVERIFY(m_core->mergeExtensionTrackMetadata({changed}));
    QCOMPARE(m_core->queue().at(0).extensionArtworkSha256, changed.extensionArtworkSha256);
    changed.extensionArtworkWidth = 256;
    changed.extensionArtworkSha256 = std::string(64, 'c');
    QVERIFY(!m_core->mergeExtensionTrackMetadata({changed}));
    QCOMPARE(m_core->queue().at(0).extensionArtworkSha256, std::string(64, 'b'));
    changed.extensionArtworkRef = "other-release";
    changed.extensionAlbumKey = "edition-b";
    QVERIFY(!m_core->mergeExtensionTrackMetadata({changed}));
    QCOMPARE(m_core->queue().at(0).extensionArtworkRef, account.extensionArtworkRef);

    pub.extensionArtworkRefDead = true;
    QVERIFY(m_core->mergeExtensionTrackMetadata({pub}));
    QVERIFY(!m_core->queue().at(0).extensionArtworkRefDead);
    QVERIFY(m_core->queue().at(1).extensionArtworkRefDead);
    QVERIFY(m_core->queue().at(2).extensionArtworkRefDead);
    QVERIFY(m_core->queue().at(2).extensionArtworkSha256.empty());
}

void PlayerCoreTest::artworkConfidenceChangeDropsOldBytes()
{
    using namespace Qt::StringLiterals;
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
    QVERIFY(m_core->mergeExtensionTrackMetadata({t}));
    const auto &row = m_core->queue().front();
    QVERIFY(!row.extensionArtworkProvisional);
    QVERIFY(row.extensionArtworkSha256.empty());
    QCOMPARE(row.extensionArtworkWidth, 0);
}

void PlayerCoreTest::artworkCompletionMatchesOnlyProvenAccountAndRequestedRef()
{
    using namespace Qt::StringLiterals;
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
    const QScopeGuard clearResolver([this] { m_core->setMediaResolver(nullptr); });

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
    muzaiten::test::NativeSignalSpy rows(m_core.get()->queueTracksChanged);
    QVERIFY(m_core->updateExtensionArtwork(owner, {Digest, old.extensionArtworkRef, {}, digest, false, old.extensionAlbumKey}));
    QVERIFY(m_core->queue().at(7).extensionArtworkSha256.empty());
    QCOMPARE(rows.count(), 1);
    QCOMPARE(m_core->currentTrack().extensionArtworkSha256, digest);
    for (int i = 0; i < 7; ++i)
        QCOMPARE(m_core->queue().at(i).extensionArtworkSha256, i < 2 ? digest : std::string{});
    QVERIFY(!m_core->updateExtensionArtwork(owner, {Digest, old.extensionArtworkRef, {}, std::string(64, 'b'), false, old.extensionAlbumKey}));
    QVERIFY(!m_core->updateExtensionArtwork(owner, {Heal, old.extensionArtworkRef, "temporary", {}, true}));
    QVERIFY(m_core->updateExtensionArtwork(owner, {Heal, old.extensionArtworkRef, "new", {}, false, old.extensionAlbumKey}));
    QCOMPARE(m_core->queue().at(7).extensionArtworkRef, old.extensionArtworkRef);
    QVERIFY(!m_core->updateExtensionArtwork(owner, {Dead, old.extensionArtworkRef, {}, {}, false, old.extensionAlbumKey}));
    QVERIFY(!m_core->updateExtensionArtwork(owner, {Heal, old.extensionArtworkRef, "late", {}, false, old.extensionAlbumKey}));
    QCOMPARE(m_core->currentTrack().extensionArtworkRef, std::string("new"));
    QCOMPARE(m_core->queue().front().extensionConnectionId, old.extensionConnectionId);
    QCOMPARE(m_core->queue().at(6).extensionArtworkRef, rotated.extensionArtworkRef);
    for (int i = 2; i <= 5; ++i) QCOMPARE(m_core->queue().at(i).extensionArtworkRef, old.extensionArtworkRef);

    const ExtensionTrackOwnerKey publicOwner{old.path, ExtensionCatalogue::ObservationScope::Public, ext.id, {}};
    QVERIFY(m_core->updateExtensionArtwork(publicOwner, {Dead, old.extensionArtworkRef, {}, {}, false, old.extensionAlbumKey}));
    for (int i = 0; i < 7; ++i) QCOMPARE(m_core->queue().at(i).extensionArtworkRefDead, i == 4);
    QVERIFY(m_core->updateExtensionArtwork(owner, {Dead, "new", {}, {}}));
    QVERIFY(!m_core->updateExtensionArtwork(owner, {Digest, "new", {}, digest}));
    QVERIFY(m_core->updateExtensionArtwork(owner, {Heal, "new", "new", {}, true}));
    QVERIFY(m_core->currentTrack().extensionArtworkProvisional);
    QVERIFY(m_core->currentTrack().extensionArtworkSha256.empty());
}

void PlayerCoreTest::insertContinuationTracksPreservesPlaybackPlayNextAndUndo()
{
    m_core->resetQueue(makeTracks({"/p1", "/p2", "/x", "/y"}), 0);
    m_core->playAt(1);
    m_core->playTracksNext(makeTracks({"/detour"}));
    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->playNextInsertIndex(), 3);
    const std::string playingOcc = m_core->currentOccurrenceId();

    muzaiten::test::NativeSignalSpy idxSpy(m_core.get()->currentIndexChanged);
    muzaiten::test::NativeSignalSpy trackSpy(m_core.get()->currentTrackChanged);
    muzaiten::test::NativeSignalSpy recoSpy(m_core.get()->recommendationsAdded);
    muzaiten::test::NativeSignalSpy addSpy(m_core.get()->aboutToAddTracks);
    const int undoBefore = m_core->undoDepthForActor(PlayerCore::defaultActorId());

    // Inserting at playNextInsertIndex places continuation AFTER Play Next without absorbing it.
    const std::vector<std::string> page2Ids = m_core->insertContinuationTracksAt(3, makeTracks({"/p3", "/p4"}));
    QCOMPARE(page2Ids.size(), std::size_t(2));
    QCOMPARE(m_core->queue().size(), std::size_t(7));
    QCOMPARE(m_core->queue().at(2).path, std::string("/detour"));
    QCOMPARE(m_core->queue().at(3).path, std::string("/p3"));
    QCOMPARE(m_core->queue().at(4).path, std::string("/p4"));
    QCOMPARE(m_core->queue().at(5).path, std::string("/x"));
    QCOMPARE(m_core->queue().at(6).path, std::string("/y"));
    QCOMPARE(m_core->queue().at(3).queueOccurrenceId, page2Ids.at(0));
    QCOMPARE(m_core->queue().at(4).queueOccurrenceId, page2Ids.at(1));
    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->currentOccurrenceId(), playingOcc);
    QCOMPARE(m_core->playNextInsertIndex(), 3);
    QCOMPARE(idxSpy.count(), 0);
    QCOMPARE(trackSpy.count(), 0);
    QCOMPARE(recoSpy.count(), 0);
    QCOMPARE(addSpy.count(), 0);
    QCOMPARE(m_core->undoDepthForActor(PlayerCore::defaultActorId()), undoBefore);

    // Undoing the prior manual Play Next removes only /detour, never the continuation rows.
    QVERIFY(m_core->undoQueueEdit());
    QCOMPARE(m_core->queue().size(), std::size_t(6));
    QCOMPARE(m_core->queue().at(2).path, std::string("/p3"));
    QCOMPARE(m_core->queue().at(3).path, std::string("/p4"));
    QCOMPARE(m_core->queue().at(4).path, std::string("/x"));

    // Inserting before the actively playing row shifts both currentIndex and playNextInsertIndex cleanly.
    m_core->playAt(4); // play /x
    m_core->playTracksNext(makeTracks({"/after-x"})); // at index 5, playNextInsertIndex = 6
    const std::string xOcc = m_core->currentOccurrenceId();
    QCOMPARE(m_core->queueIndex(), 4);
    QCOMPARE(m_core->playNextInsertIndex(), 6);
    idxSpy.clear();
    trackSpy.clear();
    const std::vector<std::string> page3Ids = m_core->insertContinuationTracksAt(4, makeTracks({"/p5"}));
    QCOMPARE(page3Ids.size(), std::size_t(1));
    QCOMPARE(m_core->queue().at(4).path, std::string("/p5"));
    QCOMPARE(m_core->queueIndex(), 5);
    QCOMPARE(m_core->currentOccurrenceId(), xOcc);
    QCOMPARE(m_core->playNextInsertIndex(), 7);
    QCOMPARE(m_core->queue().at(6).path, std::string("/after-x"));
    QCOMPARE(idxSpy.count(), 0);
    QCOMPARE(trackSpy.count(), 0);
}

void PlayerCoreTest::appendAndPlayHonorsExplicitInsertRow()
{
    m_core->resetQueue(makeTracks({"/seed", "/gen1", "/gen2"}), 0);
    m_core->playAt(0);

    // Explicit insertRow places a new song before trailing generated recommendations and plays it immediately.
    m_core->appendAndPlay(makeTrack(QStringLiteral("/manual")), PlayerCore::defaultActorId(), 1);
    QCOMPARE(m_core->queue().size(), std::size_t(4));
    QCOMPARE(m_core->queue().at(1).path, std::string("/manual"));
    QCOMPARE(m_core->queue().at(2).path, std::string("/gen1"));
    QCOMPARE(m_core->queue().at(3).path, std::string("/gen2"));
    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->currentTrack().path, std::string("/manual"));

    // An already-queued track still jumps to the existing row without duplicating.
    m_core->appendAndPlay(makeTrack(QStringLiteral("/seed")), PlayerCore::defaultActorId(), 1);
    QCOMPARE(m_core->queue().size(), std::size_t(4));
    QCOMPARE(m_core->queueIndex(), 0);
}

void PlayerCoreTest::stopAfterStageDefersDurableStartUntilPlay()
{
    class ReportingResolver final : public MediaResolver {
    public:
        QVector<PlaybackSessionEvent> admittedEvents;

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
    const QScopeGuard clearResolver([this] { m_core->setMediaResolver(nullptr); });

    QVector<PlaybackSessionEvent> sessionEvents;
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
    m_core->resetQueue({makeTrack(QStringLiteral("/a")), makeTrack(extUri)});
    m_core->playAt(0);
    sessionEvents.clear();
    resolver.admittedEvents.clear();

    m_core->armStopAfterCompletions(1);
    emit m_backend->finished();

    QCOMPARE(m_core->currentTrack().path, extUri);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    QCOMPARE(resolver.admittedEvents.size(), 0);
    QCOMPARE(startedCount(), 0);
    QVERIFY(m_core->currentPlaybackSessionId().empty());

    // Pressing Play commits exactly one durable started event and resumes playback.
    m_core->play();
    QCOMPARE(resolver.admittedEvents.size(), 1);
    QCOMPARE(resolver.admittedEvents.first().kind, PlaybackSessionEvent::Kind::Started);
    QCOMPARE(startedCount(), 1);
    QVERIFY(!m_core->currentPlaybackSessionId().empty());
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);

    // A staged row that is stopped without ever playing yields no started and no session.
    m_core->stop();
    sessionEvents.clear();
    resolver.admittedEvents.clear();
    m_core->resetQueue({makeTrack(QStringLiteral("/a")), makeTrack(extUri)});
    m_core->playAt(0);
    m_core->armStopAfterCompletions(1);
    emit m_backend->finished();
    m_core->stop();

    QCOMPARE(resolver.admittedEvents.size(), 0);
    QCOMPARE(sessionEvents.size(), 0);
    QVERIFY(m_core->currentPlaybackSessionId().empty());
}

void PlayerCoreTest::pausedRowRemovalDefersDurableStartUntilPlay()
{
    class ReportingResolver final : public MediaResolver {
    public:
        QVector<PlaybackSessionEvent> admittedEvents;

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
    const QScopeGuard clearResolver([this] { m_core->setMediaResolver(nullptr); });

    QVector<PlaybackSessionEvent> sessionEvents;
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
    m_core->resetQueue({makeTrack(QStringLiteral("/a")), makeTrack(extUri)});
    m_core->playAt(0);
    m_core->pause();
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    sessionEvents.clear();
    resolver.admittedEvents.clear();

    m_core->removeRows({0});

    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_core->currentTrack().path, extUri);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Paused);
    QCOMPARE(resolver.admittedEvents.size(), 0);
    QCOMPARE(startedCount(), 0);
    QVERIFY(m_core->currentPlaybackSessionId().empty());

    // Pressing Play commits exactly one durable started event and resumes playback.
    m_core->play();
    QCOMPARE(resolver.admittedEvents.size(), 1);
    QCOMPARE(resolver.admittedEvents.first().kind, PlaybackSessionEvent::Kind::Started);
    QCOMPARE(startedCount(), 1);
    QVERIFY(!m_core->currentPlaybackSessionId().empty());
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);

    // Stopping before Play yields no started event and no session.
    m_core->stop();
    sessionEvents.clear();
    resolver.admittedEvents.clear();
    m_core->resetQueue({makeTrack(QStringLiteral("/a")), makeTrack(extUri)});
    m_core->playAt(0);
    m_core->pause();
    m_core->removeRows({0});
    m_core->stop();

    QCOMPARE(resolver.admittedEvents.size(), 0);
    QCOMPARE(sessionEvents.size(), 0);
    QVERIFY(m_core->currentPlaybackSessionId().empty());
}

void PlayerCoreTest::pausedAndStagedResolveFailureStopsWithoutAudibleSkip()
{
    class FailingResolver final : public MediaResolver {
    public:
        QString errorCode = QStringLiteral("upstream_unavailable");
        QString errorMessage = QStringLiteral("network offline");
        std::optional<qint64> retryAfterMs;

        Async::RequestId resolve(const Track &, ResolvePurpose, Done done) override
        {
            Async::Result<PlayableSource> res;
            res.status = Async::Status::Failed;
            res.error.code = errorCode.toStdString();
            res.error.message = errorMessage.toStdString();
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
    const QString localFollowing = fileUrl(QStringLiteral("/c"));

    // (1) Stop-after stage onto a failing extension row stops and presents it without playing /c.
    {
        FailingResolver resolver;
        m_core->setMediaResolver(&resolver);
        const QScopeGuard clearResolver([this] { m_core->setMediaResolver(nullptr); });

        m_core->resetQueue({makeTrack(QStringLiteral("/a")), makeTrack(extFail), makeTrack(QStringLiteral("/c"))});
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_core->armStopAfterCompletions(1);
        emit m_backend->finished();

        QCOMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
        QCOMPARE(m_core->queueIndex(), 1);
        QCOMPARE(m_core->currentTrack().path, extFail);
        QVERIFY(!m_backend->playedUrls.contains(localFollowing));
    }

    // (2) Current-row removal while paused onto a failing extension row stops and presents it without playing /c.
    {
        m_backend = new FakeBackend;
        m_core = std::make_unique<PlayerCore>(m_backend);
        FailingResolver resolver;
        m_core->setMediaResolver(&resolver);
        const QScopeGuard clearResolver([this] { m_core->setMediaResolver(nullptr); });

        m_core->resetQueue({makeTrack(QStringLiteral("/a")), makeTrack(extFail), makeTrack(QStringLiteral("/c"))});
        m_core->playAt(0);
        m_core->pause();
        m_backend->playedUrls.clear();

        m_core->removeRows({0});

        QCOMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
        QCOMPARE(m_core->queueIndex(), 0);
        QCOMPARE(m_core->currentTrack().path, extFail);
        QVERIFY(!m_backend->playedUrls.contains(localFollowing));
    }

    // (3) Tripped-breaker failure during a stop-after stage with a healthy successor still stops without playing /c.
    {
        m_backend = new FakeBackend;
        m_core = std::make_unique<PlayerCore>(m_backend);
        FailingResolver resolver;
        resolver.errorCode = QStringLiteral("upstream_unavailable");
        resolver.retryAfterMs = 15000;
        m_core->setMediaResolver(&resolver);
        const QScopeGuard clearResolver([this] { m_core->setMediaResolver(nullptr); });

        m_core->resetQueue({makeTrack(QStringLiteral("/a")), makeTrack(extFail), makeTrack(QStringLiteral("/c"))});
        m_core->playAt(0);
        m_backend->playedUrls.clear();

        m_core->armStopAfterCompletions(1);
        emit m_backend->finished();

        QCOMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
        QCOMPARE(m_core->queueIndex(), 1);
        QCOMPARE(m_core->currentTrack().path, extFail);
        QVERIFY(!m_backend->playedUrls.contains(localFollowing));
        QVERIFY(m_core->isSourceBreakerOpen("ext.offline"));

        // A second stop-after stage while the breaker is already open before resolve also stops without playing /c.
        m_core->playAt(0);
        m_backend->playedUrls.clear();
        m_core->armStopAfterCompletions(1);
        emit m_backend->finished();

        QCOMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
        QCOMPARE(m_core->queueIndex(), 1);
        QCOMPARE(m_core->currentTrack().path, extFail);
        QVERIFY(!m_backend->playedUrls.contains(localFollowing));
    }

    // (4) Explicit paused start onto a failing extension row stops and presents it without playing /c.
    {
        m_backend = new FakeBackend;
        m_core = std::make_unique<PlayerCore>(m_backend);
        FailingResolver resolver;
        m_core->setMediaResolver(&resolver);
        const QScopeGuard clearResolver([this] { m_core->setMediaResolver(nullptr); });

        m_core->resetQueue({makeTrack(QStringLiteral("/a")), makeTrack(extFail), makeTrack(QStringLiteral("/c"))});
        m_core->playAt(1, /*notifyScrobbler=*/false, /*startPaused=*/true);

        QCOMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
        QCOMPARE(m_core->queueIndex(), 1);
        QCOMPARE(m_core->currentTrack().path, extFail);
        QVERIFY(!m_backend->playedUrls.contains(localFollowing));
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
    const QScopeGuard clearResolver([this] { m_core->setMediaResolver(nullptr); });

    const std::string extFail = MediaRef{"ext.offline", "audible-fail"}.toUri();
    m_core->resetQueue({makeTrack(extFail), makeTrack(QStringLiteral("/next"))});

    m_core->playAt(0);

    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->currentTrack().path, std::string("/next"));
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);
    QCOMPARE(m_backend->playedUrls.last(), fileUrl(QStringLiteral("/next")));
}

void PlayerCoreTest::insertTracksAtPreservesPlayNextAboveCurrentAndAfterBoundary()
{
    // Queue: [/a, /b, /c, /d], playing /c at index 2, play-next /pn at index 3 (playNextInsertIndex = 4).
    m_core->resetQueue(makeTracks({"/a", "/b", "/c", "/d"}), 0);
    m_core->playAt(2);
    m_core->playTracksNext(makeTracks({"/pn"}));
    QCOMPARE(m_core->queueIndex(), 2);
    QCOMPARE(m_core->playNextInsertIndex(), 4);

    // 1. Inserting 3 tracks above m_queueIndex (at row 1) shifts both m_queueIndex (2->5)
    //    and m_playNextInsertIndex (4->7), keeping /pn at row 6 inside [6, 7).
    m_core->insertTracksAt(1, makeTracks({"/x1", "/x2", "/x3"}));
    QCOMPARE(m_core->queueIndex(), 5);
    QCOMPARE(m_core->currentTrack().path, std::string("/c"));
    QCOMPARE(m_core->playNextInsertIndex(), 7);
    QCOMPARE(m_core->queue().at(6).path, std::string("/pn"));

    // 2. Inserting a normal track right at playNextInsertIndex (row 7) places it AFTER
    //    the play-next block without absorbing it into the play-next region.
    m_core->insertTracksAt(7, makeTracks({"/after-pn"}));
    QCOMPARE(m_core->queueIndex(), 5);
    QCOMPARE(m_core->playNextInsertIndex(), 7);
    QCOMPARE(m_core->queue().at(6).path, std::string("/pn"));
    QCOMPARE(m_core->queue().at(7).path, std::string("/after-pn"));

    // 3. Inserting strictly inside the play-next block (row 6) expands the region end (7->8).
    m_core->insertTracksAt(6, makeTracks({"/inside-pn"}));
    QCOMPARE(m_core->queueIndex(), 5);
    QCOMPARE(m_core->playNextInsertIndex(), 8);
    QCOMPARE(m_core->queue().at(6).path, std::string("/inside-pn"));
    QCOMPARE(m_core->queue().at(7).path, std::string("/pn"));
}

void PlayerCoreTest::undoAndRedoStabilizeGaplessHandoffBeforeMutatingQueue()
{
    m_core->resetQueue(makeTracks({"/a", "/b", "/c"}), 0);
    m_core->playAt(0);
    m_core->insertTracksAt(1, makeTracks({"/inserted"}));
    QCOMPARE(m_core->queue().at(1).path, std::string("/inserted"));

    // 1. Undo calls stabilizeGaplessHandoff() before mutating the queue; if a sink-started
    //    handoff commits onto /inserted during stabilizeGaplessHandoff(), undo must detect
    //    that /inserted is now actively playing and refuse with UndoStatus::Conflict.
    const int stabilizesBefore = m_backend->stabilizeCalls;
    m_backend->commitOnStabilize = true;
    const auto outcome = m_core->undoQueueEditForActor(PlayerCore::defaultActorId());
    QCOMPARE(m_backend->stabilizeCalls, stabilizesBefore + 1);
    QCOMPARE(outcome.status, PlayerCore::UndoStatus::Conflict);
    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_core->currentTrack().path, std::string("/inserted"));

    // 2. Normal undo and redo of a non-conflicting edit each call stabilizeGaplessHandoff().
    m_core->insertTracksAt(3, makeTracks({"/tail"}));
    const int beforeUndo = m_backend->stabilizeCalls;
    QVERIFY(m_core->undoQueueEdit());
    QCOMPARE(m_backend->stabilizeCalls, beforeUndo + 1);
    const int beforeRedo = m_backend->stabilizeCalls;
    QVERIFY(m_core->redoQueueEdit());
    QCOMPARE(m_backend->stabilizeCalls, beforeRedo + 1);
}

void PlayerCoreTest::seekPastEndDoesNotConsumeStopAfterCompletions()
{
    Track t1 = makeTrack(QStringLiteral("/t1"));
    t1.durationMs = 10000;
    Track t2 = makeTrack(QStringLiteral("/t2"));
    t2.durationMs = 10000;
    Track t3 = makeTrack(QStringLiteral("/t3"));
    t3.durationMs = 10000;

    m_core->resetQueue({t1, t2, t3}, 0);
    m_core->playAt(0);
    m_backend->durationMs = 10000;
    m_core->armStopAfterCompletions(1);
    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::NaturalCompletions);
    QCOMPARE(m_core->stopAfterStatus().remainingCompletions, 1);

    // Seeking past the end is a user skip, not a natural completion, so stop-after stays armed.
    m_core->seekTo(12000);
    QCOMPARE(m_core->queueIndex(), 1);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);
    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::NaturalCompletions);
    QCOMPARE(m_core->stopAfterStatus().remainingCompletions, 1);

    // A genuine natural completion then consumes the remaining count and triggers stop-after.
    emit m_backend->finished();
    QCOMPARE(m_core->stopAfterStatus().mode, PlayerCore::StopAfterMode::None);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Paused);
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
            source.expiresAtMs = QDateTime::currentMSecsSinceEpoch() + 60000;
            done({static_cast<Async::RequestId>(attempt), 0, Async::Status::Ok, std::move(source), {}});
            return static_cast<Async::RequestId>(attempt);
        }
        void cancel(Async::RequestId) override {}
    };

    BusyResolver resolver;
    m_core->setMediaResolver(&resolver);
    const QScopeGuard clearResolver([this] { m_core->setMediaResolver(nullptr); });

    const std::string ext1 = MediaRef{"ext.busy", "track-1"}.toUri();
    const std::string ext2 = MediaRef{"ext.busy", "track-2"}.toUri();
    m_core->resetQueue({makeTrack(ext1), makeTrack(QStringLiteral("/local-fallback"))});

    // 1. Single transient extension_busy retries once (~200ms) and plays track-1 without skipping.
    resolver.calls = 0;
    resolver.failCount = 1;
    resolver.failCode = "extension_busy";
    m_core->playAt(0);
    QCOMPARE(resolver.calls, 1);
    QCOMPARE(m_core->queueIndex(), 0);
    QTRY_COMPARE_WITH_TIMEOUT(resolver.calls, 2, 1500);
    QCOMPARE(m_core->queueIndex(), 0);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);
    QVERIFY(m_backend->playedUrls.last().contains(QStringLiteral("recovered-2")));

    // 2. Persistent capacity_exhausted exhausts the single retry and skips forward (no infinite loop).
    m_core->resetQueue({makeTrack(ext2), makeTrack(QStringLiteral("/local-fallback"))});
    resolver.calls = 0;
    resolver.failCount = 10;
    resolver.failCode = "capacity_exhausted";
    resolver.retryAfterMs = 150;
    m_core->playAt(0);
    QCOMPARE(resolver.calls, 1);
    QTRY_COMPARE_WITH_TIMEOUT(m_core->queueIndex(), 1, 1500);
    QCOMPARE(resolver.calls, 2);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Playing);
    QCOMPARE(m_backend->playedUrls.last(), fileUrl(QStringLiteral("/local-fallback")));

    // 3. Explicit stop() during the retry backoff cancels the pending retry cleanly.
    m_core->resetQueue({makeTrack(ext1), makeTrack(QStringLiteral("/local-fallback"))});
    resolver.calls = 0;
    resolver.failCount = 1;
    resolver.failCode = "extension_busy";
    resolver.retryAfterMs = 200;
    m_core->playAt(0);
    QCOMPARE(resolver.calls, 1);
    m_core->stop();
    QTest::qWait(350);
    QCOMPARE(resolver.calls, 1);
    QCOMPARE(m_backend->state(), PlaybackBackend::State::Stopped);
}

QTEST_GUILESS_MAIN(PlayerCoreTest)
#include "test_player_core.moc"
