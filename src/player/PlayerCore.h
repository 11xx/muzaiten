#pragma once

#include "core/QueueRevision.h"

#include "core/RuntimeIdentity.h"
#include "core/Track.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Signal.h"
#include "player/MediaResolver.h"
#include "player/PlaybackSessionEvent.h"
#include "player/PlaybackSourceBreaker.h"

#include <QHash>
#include <QSet>
#include <QStringList>
#include <QVector>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <vector>

class PlaybackBackend;
class PlaybackSessionTracker;

// Auto-advance behaviour when a track ends or the queue runs out.
enum class RepeatMode {
    Off,   // stop at end of queue
    All,   // wrap to the first track at the end of the queue
    One    // replay the current track
};

// How the next track is chosen on auto-advance / Next.
enum class ShuffleMode {
    Off,      // linear queue order
    Queue,    // random order within the current queue
    Library,  // queue shuffle, but with a tunable chance to pull a fresh track
              // from the whole library instead
    Radio     // queue shuffle, but library pulls come from the radio provider
};

// Window-free playback/queue state machine: owns the playback backend, the
// canonical queue triple (tracks, current index, play-next boundary), the
// current track and the volume. MainWindow (and MPRIS/IPC/scrobble wiring)
// observe it through signals; everything UI- or persistence-shaped stays in
// the owner. The play-next region is [queueIndex + 1, playNextInsertIndex).
class PlayerCore final {
public:
    // Resolves a track to a readable file path (link roots etc.); an empty
    // result marks the track unplayable.
    using PathResolver = std::function<QString(const Track &)>;
    // Optional admission predicate guarding tracks entering the queue or
    // presentation state (used in Core mode to reject unadmitted raw local tracks).
    using TrackGuard = std::function<bool(const Track &)>;
    // Supplies up to `count` library tracks for library-wide shuffle, excluding
    // anything already in the queue. Keeps PlayerCore free of any DB dependency.
    using RandomTrackProvider = std::function<QVector<Track>(int count, const QSet<QString> &excludePaths)>;
    // Accepts or declines a radio pick once playback admission succeeds and
    // right before it enters the queue. A radio provider's picks are proposals
    // until then, so a pick that is skipped, declined, superseded, or
    // unresolvable leaves nothing behind; the owner declines one proposed
    // against session state that has since changed.
    using RadioPickCommit = std::function<bool(const Track &pick)>;
    // Non-mutating check of whether a proposed radio pick still matches the
    // owner's session state before playback admission inspects it.
    using RadioPickCheck = std::function<bool(const Track &pick)>;

    // The app decides whether a track can start normally, needs native DSD
    // output, or must wait for a user-confirmed device takeover. The decision
    // stays a narrow callback so transport state remains window-free.
    struct PlaybackStartPlan {
        enum class Action { Normal, NativeDsd, DeferForDsdTakeover, Skip };
        Action action = Action::Normal;
        QString device;
        QString reason;
    };
    struct DsdTakeoverRequest {
        Track track;
        QString device;
        qint64 resumePositionMs = 0;
    };
    using PlaybackStartPlanner = std::function<PlaybackStartPlan(const Track &)>;

    enum class StopAfterMode { None, Deadline, NaturalCompletions };

    enum class QueueResetIntent {
        IntentionalReplace,
        DerivedEdit,
    };

    enum class UndoStatus {
        Applied,
        Empty,
        Conflict,
    };

    enum class UndoPolicy {
        PreserveActiveAround,
        RefuseIfWouldRemoveActive,
    };

    struct UndoOutcome {
        UndoStatus status = UndoStatus::Empty;
        QString errorCode;
        QString errorMessage;
    };

    struct QueueHistoryEntry {
        quint64 seq = 0;
        qint64 timestampMs = 0;
        QString actorId;
        QString operation;
        QStringList occurrenceIds;
    };

    struct StopAfterStatus {
        StopAfterMode mode = StopAfterMode::None;
        qint64 remainingMs = 0;
        int remainingCompletions = 0;
    };

    // Takes ownership of the (required) backend; tests inject a fake.
    explicit PlayerCore(PlaybackBackend *backend, muzaiten::native::EventLoop *loop = nullptr);
    ~PlayerCore();

    PlayerCore(const PlayerCore &) = delete;
    PlayerCore &operator=(const PlayerCore &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }
    void setMediaResolver(MediaResolver *resolver);
    MediaResolver *mediaResolver() const { return m_mediaResolver; }
    void serviceRoutingChanged(bool approvalsSettled = false);
    void setQualityPolicy(QualityPolicy policy);
    const QualityPolicy &qualityPolicy() const { return m_qualityPolicy; }
    void setLongPauseThresholdMs(qint64 thresholdMs) { m_longPauseThresholdMs = std::max<qint64>(0, thresholdMs); }
    void setClock(std::function<qint64()> clock) { m_clock = std::move(clock); }
    void setSessionClock(std::function<qint64()> monotonicClock, std::function<qint64()> wallClock = {});
    PlaybackSessionTracker *sessionTracker() const { return m_sessionTracker.get(); }
    quint64 startGeneration() const { return m_startGeneration; }
    quint64 playbackSessionGeneration() const { return m_playbackSessionGeneration; }
    muzaiten::PlayInstanceId playInstanceId() const { return m_playInstanceId; }
    muzaiten::PlayInstanceState playInstanceState() const { return m_playInstanceState; }
    QString playInstanceOccurrenceId() const { return m_playInstanceOccurrenceId; }
    quint64 playInstanceMintCount() const { return m_playInstanceMintCount; }
    muzaiten::TimebaseSnapshot timebaseSnapshot() const;
    QString currentOccurrenceId() const;
    QString playNextBoundaryOccurrenceId() const;
    int indexOfOccurrence(const QString &occurrenceId) const;
    QString preparedOccurrenceId() const { return m_preparedOccurrenceId; }
    const PlayableSource &preparedSource() const { return m_preparedSource; }
    bool hasArmedServiceHandoff() const { return m_serviceHandoff.has_value() && !m_serviceHandoff->refreshing; }
    static QString defaultActorId() { return QStringLiteral("default"); }
    QString playbackStallReason() const;
    QString playbackErrorCode() const;
    QString playbackErrorMessage() const;
    bool isSourceBreakerOpen(const QString &extensionId, const QString &connectionId = {}) const;
    quint64 queueRevision() const { return m_queueRevision->current(); }
    muzaiten::QueueRevision::Fence queueRevisionFence(quint64 expected) const
    {
        return {m_queueRevision, expected};
    }
    QString currentPlaybackSessionId() const;
    std::optional<PlaybackReportScope> admittedReportScope(const Track &track) const;
    bool usesExtensionForPlayback(const QString &id) const;
    const PlayableSource &activeSource() const { return m_activeSource; }
    const PlayableSource *currentServiceArtworkSource() const;
    void attachListenId(const QString &sessionId, const QString &listenId);
    void resumeCurrentAfterOutputSwitch(int index, qint64 positionMs, bool playing);
    void finishPlaybackSession(PlaybackSessionEvent::EndReason reason);
    void seekTo(qint64 positionMs);

    PlaybackBackend *backend() const { return m_backend.get(); }
    void setPathResolver(PathResolver resolver) { m_resolvePath = std::move(resolver); }
    void setTrackGuard(TrackGuard guard) { m_trackGuard = std::move(guard); }
    // The next boundary decides afresh with the installed provider.
    void setRandomTrackProvider(RandomTrackProvider provider);
    // Radio's recommendation-driven provider. Explicit Start Radio consults it
    // while radioActive(); ambient Radio shuffle consults it for taste-aware
    // library pulls while radioActive() remains false. When `canCommit` is set,
    // stale proposals are replaced before playback admission runs; each admitted
    // pick is committed through `commit` right before playback begins (without
    // one, every pick is accepted). The next boundary decides afresh with the
    // installed provider.
    void setRadioProvider(RandomTrackProvider provider, RadioPickCommit commit = {},
                          RadioPickCheck canCommit = {});
    void setPlaybackStartPlanner(PlaybackStartPlanner planner) { m_playbackStartPlanner = std::move(planner); }

    const QVector<Track> &queue() const { return m_queue; }
    int queueIndex() const { return m_queueIndex; }
    int continuationSeedIndex() const;
    bool shuffleHasPendingRows() const;
    int playNextInsertIndex() const { return m_playNextInsertIndex; }
    const Track &currentTrack() const { return m_currentTrack; }
    double volume() const { return m_volume; }

    // -- shuffle / repeat ---------------------------------------------------
    RepeatMode repeatMode() const { return m_repeatMode; }
    ShuffleMode shuffleMode() const { return m_shuffleMode; }
    int libraryShufflePercent() const { return m_libraryShufflePercent; }
    int radioShufflePercent() const { return m_radioShufflePercent; }
    void setRepeatMode(RepeatMode mode);
    void setShuffleMode(ShuffleMode mode);
    // Chance (0..100) that a library-wide-shuffle advance pulls a fresh track.
    void setLibraryShufflePercent(int percent);
    // Chance (0..100) that Radio shuffle pulls a taste-aware library track.
    void setRadioShufflePercent(int percent);
    // Reseeds the generator behind shuffle picks and pull-chance rolls, so a
    // sequence of advances is reproducible.
    void seedRandom(quint32 seed)
    {
        m_random.seed(seed);
        m_preparedContext.reset();
    }

    // -- radio --------------------------------------------------------------
    // An explicit Start Radio session installs a scored provider
    // (setRadioProvider) and, while active, extends past the queue's end with
    // recommendation picks instead of stopping. Ambient Radio shuffle uses the
    // same provider with this flag false; deactivating clears nothing else.
    bool radioActive() const { return m_radioActive; }
    void setRadioActive(bool active);

    void restoreServicePaused(int index, qint64 positionMs);
    void pause();

    // -- transport ---------------------------------------------------------
    void playAt(int index, bool notifyScrobbler = true, bool startPaused = false,
                bool explicitJump = false, bool userInitiated = true,
                ResolvePurpose purpose = ResolvePurpose::Play, quint64 timingAttempt = 0);
    void next();
    void previous();
    void togglePlayPause();
    void play();  // resume, or start the queue when nothing is loaded (MPRIS Play)
    void stop();
    void seekRelative(qint64 offsetMs);
    StopAfterStatus stopAfterStatus() const;
    void armStopAfterMinutes(int minutes);
    void armStopAfterDuration(std::chrono::milliseconds duration);
    void armStopAfterCompletions(int count);
    void cancelStopAfter();
    void setVolume(double volume0To1);
    // Completes the one outstanding native-DSD takeover request. Stale UI timer
    // callbacks are harmless: they become no-ops after a different track starts.
    void resolveDsdTakeover(bool accepted);
    std::optional<DsdTakeoverRequest> pendingDsdTakeoverRequest() const;
    // Records the saved position for a deferred DSD takeover. When seekOnResolve
    // is false, an external resume coordinator (PlaybackStateKeeper) owns the
    // post-start seek and settlement rather than resolveDsdTakeover().
    bool setPendingDsdResumePosition(qint64 positionMs, bool seekOnResolve = true);
    bool hasPendingServiceResolution() const { return m_resolveRequest != 0 || m_pendingServiceStart.has_value() || m_routeWait.has_value(); }
    struct ExtensionIdentityScope {
        bool publicScope = false;
        QString connectionId; // Empty for public scope or connectionless @extension.
    };
    void patchExtensionIdentity(const ExtensionTrackOwnerKey &ownerKey, const LocalCatalogueIdentity &catalogue,
                                const QString &listingId);
    void patchExtensionIdentity(const QString &path, const LocalCatalogueIdentity &catalogue, const QString &listingId,
                                const ExtensionIdentityScope &scope);
    void backfillCurrentTrackDuration(qint64 durationMs);

    // -- queue mutation ------------------------------------------------------
    void appendAndPlay(const Track &track, const QString &actorId = {}, int insertRow = -1,
                       quint64 timingAttempt = 0);
    void playTracksNext(const QVector<Track> &tracks, const QString &actorId = {});
    void appendTracks(const QVector<Track> &tracks, const QString &actorId = {});
    void restoreEnqueuedTracks(const QVector<std::pair<qsizetype, Track>> &placements);
    // Radio's batch-append path: appends each track through the SAME
    // aboutToInjectLibraryTrack signal a single JIT pick uses, one emission per
    // track, then updates the queue once. Deliberately distinct from
    // appendTracks()/aboutToAddTracks: for a playlist-sourced queue,
    // aboutToAddTracks tells the owner to mirror the tracks into that playlist
    // (see MainWindow::prepareQueueForTrackAddition) -- exactly what a batch of
    // radio picks must NOT do, since they were never part of that playlist.
    void injectTracks(const QVector<Track> &tracks);
    // Runtime-internal finite continuation splice: inserts accepted tracks at
    // `destinationRow` without pushing user undo entries, mirroring into a
    // backing playlist, or marking rows as generated recommendations. Shifts
    // current and play-next indices strictly so active playback and play-next
    // priority stay intact.
    QStringList insertContinuationTracksAt(int destinationRow, const QVector<Track> &tracks);
    void insertTracksAt(int destinationRow, const QVector<Track> &tracks, const QString &actorId = {});
    void moveRows(const QVector<int> &rows, int destinationRow, const QString &actorId = {});
    void removeRows(const QVector<int> &rows, const QString &actorId = {});
    int deduplicateQueue(const QString &actorId = {});
    UndoOutcome undoQueueEditForActor(const QString &actorId,
                                      UndoPolicy policy = UndoPolicy::PreserveActiveAround);
    UndoOutcome redoQueueEditForActor(const QString &actorId,
                                      UndoPolicy policy = UndoPolicy::PreserveActiveAround);
    bool undoQueueEdit();
    bool redoQueueEdit();
    bool canUndoQueueEdit(const QString &actorId = {}) const;
    bool canRedoQueueEdit(const QString &actorId = {}) const;
    int undoDepthForActor(const QString &actorId) const;
    int redoDepthForActor(const QString &actorId) const;
    void clearQueueUndoHistory();
    QVector<QueueHistoryEntry> queueOperationHistory() const { return m_queueOperationHistory; }
    // Queue clearing; user confirmation and snapshot/backlog policy stay with
    // the caller.
    void clearKeepingCurrent(const QString &actorId = {});
    void clearAll(const QString &actorId = {});
    void collapsePlayNext();
    void patchTracksFromMetadata(const QVector<Track> &tracks);
    bool mergeExtensionTrackMetadata(const QVector<Track> &updates, bool fresherLive = true);
    bool patchHydratedExtensionQueueRows(const QVector<Track> &hydrated);
    bool updateExtensionArtwork(const ExtensionTrackOwnerKey &owner, const ExtensionArtworkUpdate &update);
    void markTracksMissing(const QStringList &paths);
    void markTracksPresent(const QStringList &paths);
    void updateTrackRating(const QString &path, int rating0To100, bool hasUserRating,
                           bool useFileFallback = true, const QString &recordingSubject = {},
                           const std::optional<ExtensionTrackOwnerKey> &ownerKey = std::nullopt);
    void updateTrackPreference(const QString &path, const QString &preference,
                               const QString &recordingSubject = {},
                               const std::optional<ExtensionTrackOwnerKey> &ownerKey = std::nullopt);
    // After a tag write the file rating equals the user rating; patch all three
    // rating fields. Returns true when the current track was affected.
    bool applyRatingSync(const QString &path, int effectiveRating0To100);

    // -- restore / snapshot support ----------------------------------------
    // Replaces the queue triple. IntentionalReplace clears/rebuilds preparation
    // when the active occurrence is excluded; DerivedEdit matches the active
    // row strictly by queueOccurrenceId and preserves untouched preparation.
    void resetQueue(const QVector<Track> &tracks, int index = -1, int playNextInsertIndex = -1,
                    QueueResetIntent intent = QueueResetIntent::IntentionalReplace,
                    const QString &actorId = {}, bool recordUndo = false);
    // Re-presents a track as current without starting playback.
    void presentTrack(const Track &track);
    void armBootPrefetchForRestoredCurrent();
    void prepareNext();

    muzaiten::native::Signal<const PlaybackSessionEvent &> playbackSessionEvent;
    muzaiten::native::Signal<const muzaiten::PlayInstanceId &, muzaiten::PlayInstanceState, const QString &> playInstanceChanged;
    muzaiten::native::Signal<const muzaiten::TimebaseSnapshot &> timebaseChanged;
    muzaiten::native::Signal<const muzaiten::PlayInstanceId &, const QString &> playInstanceDurable;
    muzaiten::native::Signal<const muzaiten::PlayInstanceId &> playInstanceFirstAudible;
    muzaiten::native::Signal<const muzaiten::PlayInstanceId &, const muzaiten::PlayInstanceId &> playInstanceSuperseded;
    muzaiten::native::Signal<const muzaiten::PlayInstanceId &, const QString &, const QString &> playInstanceFailed;
    // Emitted before a navigation that should not count as rejecting the
    // outgoing track: Previous, or a direct jump to a chosen queue row.
    muzaiten::native::Signal<> aboutToNavigateWithoutRejecting;
    // Emitted before tracks are added, so the owner can apply its queue
    // identity policy (append to source playlist / mark spontaneous).
    muzaiten::native::Signal<const QVector<Track> &> aboutToAddTracks;
    // Emitted before a library-wide-shuffle OR radio injection appends a fresh,
    // non-source track that the player itself chose (never a user edit). Distinct
    // from aboutToAddTracks: the owner must treat the track as queue-only and must
    // not mirror it into any backing playlist, since it was never part of that
    // source: exactly the semantics a radio session wants for its picks.
    muzaiten::native::Signal<const Track &> aboutToInjectLibraryTrack;
    muzaiten::native::Signal<const QStringList &> recommendationsAdded;
    muzaiten::native::Signal<const QStringList &> playNextAdded;
    // Queue contents/order changed; observers re-derive every queue view.
    muzaiten::native::Signal<> queueChanged;
    muzaiten::native::Signal<> queueUndoStateChanged;
    // A silent queue replacement completed; emitted because resetQueue() intentionally does not emit queueChanged.
    muzaiten::native::Signal<> queueReset;
    // Queue track metadata changed in place; row order/current index did not.
    muzaiten::native::Signal<const QVector<int> &> queueTracksChanged;
    // userInitiated gates "reveal the playing row" behaviour (explicit plays
    // reveal, gapless auto-advance does not).
    muzaiten::native::Signal<int, bool> currentIndexChanged;
    muzaiten::native::Signal<> playNextRangeChanged;
    // A track became current for playback (presentation + optional scrobble).
    muzaiten::native::Signal<const Track &, bool> currentTrackChanged;
    // An in-place output-switch or service-recovery start opened and positioned
    // the current occurrence without replacing its session.
    muzaiten::native::Signal<const Track &, qint64, bool> outputSwitchResumed;
    muzaiten::native::Signal<> serviceArtworkSourceChanged;
    // The current track object changed in place (metadata/rating refresh);
    // update displays without resetting playback position or scrobble state.
    muzaiten::native::Signal<const Track &> currentTrackUpdated;
    // Newly resolved or observed stream metadata backfilled missing fields on
    // an extension track; observers may persist the enriched facts to Core.
    muzaiten::native::Signal<const Track &> extensionTrackMetadataBackfilled;
    // The playing track reached its natural end (backend-finished or gapless
    // advance). Telemetry-only: observers must not drive transport from it,
    // auto-advance is already handled internally. Covers both the
    // backend-finished path (onFinished) and the gapless-advance path
    // (onPreparedTrackStarted, where PlaybackBackend::finished never fires).
    muzaiten::native::Signal<const Track &> trackFinished;
    // Nothing is current anymore (queue emptied / current removed).
    muzaiten::native::Signal<> playbackCleared;
    muzaiten::native::Signal<double> volumeChanged;
    muzaiten::native::Signal<const Track &> trackUnresolvable;
    muzaiten::native::Signal<const Track &, const QString &> dsdTakeoverRequested;
    muzaiten::native::Signal<const Track &, const QString &, QString> trackStartSkipped;
    muzaiten::native::Signal<> playbackStallChanged;
    muzaiten::native::Signal<const QString &> trackStartBlocked;
    muzaiten::native::Signal<RepeatMode> repeatModeChanged;
    muzaiten::native::Signal<ShuffleMode> shuffleModeChanged;
    muzaiten::native::Signal<int> libraryShufflePercentChanged;
    muzaiten::native::Signal<int> radioShufflePercentChanged;
    muzaiten::native::Signal<bool> radioActiveChanged;
    muzaiten::native::Signal<> stopAfterChanged;
    // Signals a deadline pause in place, an existing-row completion staged
    // paused at zero, or a no-existing-row completion that stopped playback.
    muzaiten::native::Signal<> stopAfterTriggered;

private:
    bool patchExtensionRows(const std::function<bool(Track &)> &mergeRow);
    void setTracksMissing(const QStringList &paths, bool missing);
    // A resolved auto-advance target: either an existing queue row (`index`) or
    // a fresh library track to append and play (`injected`). `radioPick` marks
    // an injection the radio provider proposed, which must be committed.
    struct AutoNext {
        int index = -1;
        Track injected;
        bool radioPick = false;
        bool radioDecided = false;
    };
    // What an advance was decided under. Narrowed to the advance decision's
    // actual read set so unrelated tail edits never force re-rolls or teardown.
    struct DecisionContext {
        QString currentOccurrenceId;
        QString nextOccurrenceId;
        QString playNextBoundaryOccurrenceId;
        quint64 shufflePoolVersion = 0;
        ShuffleMode shuffleMode = ShuffleMode::Off;
        int libraryShufflePercent = 0;
        int radioShufflePercent = 0;
        bool radioActive = false;
        bool retracing = false;
        RepeatMode repeatMode = RepeatMode::Off;
        bool operator==(const DecisionContext &) const = default;
    };
    DecisionContext decisionContext() const;
    QString effectiveNextOccurrenceId() const;
    // Whether an advance rolls the Library or Radio shuffle pull chance, keeps
    // to the queue because the roll came up empty, or keeps a positive roll
    // outcome while picking a fresh candidate.
    enum class ShufflePull { Roll, Skip, ForcePull };
    AutoNext decideAutoNext(ShufflePull pull = ShufflePull::Roll);
    // The advance a track boundary makes. While the advance prepared for it
    // still applies, its pull plays, and a prepared advance without a pull
    // keeps to the queue (re-picking a shuffled row), so each step rolls the
    // pull chance and asks a provider once. Otherwise it decides afresh.
    AutoNext boundaryAutoNext();
    // Replaces a stale radio proposal before playback admission runs when
    // m_canCommitRadioPick is installed; a second stale pick ends the advance.
    AutoNext validatedRadioAutoNext(AutoNext next);
    int pickShuffleIndex();
    enum class InjectedAdmission { Started, Deferred, Skipped, Declined };
    struct PendingInjectedServiceStart {
        quint64 timingAttempt = 0;
        Track occurrence;
        bool radioPick = false;
        bool userInitiated = false;
        bool recordHistory = true;
        quint64 providerRevision = 0;
        quint64 startGeneration = 0;
        quint64 queueRevision = 0;
        QSet<QString> excludePaths;
        QString routedExtensionId;
        QString routedConnectionId;
    };
    InjectedAdmission applyInjectedAutoNext(AutoNext next, bool userInitiated, bool recordHistory,
                                            bool endSessionAsSkipped, bool enterSkipCascade, quint64 timingAttempt = 0);
    bool isPendingInjectedServiceCurrent(quint64 generation, const QString &occurrenceId) const;
    void clearMatchingPendingInjectedServiceStart(quint64 generation, const QString &occurrenceId);
    void cancelPendingInjectedServiceStart();
    InjectedAdmission startInjectedExtensionTrack(const Track &track, bool radioPick, bool userInitiated,
                                                  bool recordHistory, bool endSessionAsSkipped, quint64 timingAttempt);
    void resolvePendingInjectedServiceStart(PendingInjectedServiceStart pending,
                                            const std::shared_ptr<InjectedAdmission> &syncOutcome = {});
    void admitPendingInjectedServiceStart(PendingInjectedServiceStart pending, PlayableSource source,
                                          const std::shared_ptr<InjectedAdmission> &syncOutcome = {});
    InjectedAdmission commitInjectedServiceTrack(const PendingInjectedServiceStart &pending,
                                                 const PlayableSource &source,
                                                 const PlaybackSessionEvent *durableStart);
    void commitInjectedLocalTrack(const Track &track, const QString &playbackPath,
                                  bool notifyScrobbler, bool startPaused, bool userInitiated,
                                  bool recordHistory, const PlaybackStartPlan &plan, quint64 timingAttempt = 0);
    bool applyAutoNext(const AutoNext &next, bool userInitiated,
                       ResolvePurpose purpose = ResolvePurpose::Play,
                       bool endSessionAsSkipped = false, quint64 timingAttempt = 0);
    void markVisited(int index);
    void pushHistory(int index);
    // Records a forward auto-advance from `fromIndex` to `toIndex`: pushes the
    // departing row onto the back history and consumes the matching entry from
    // the forward trail (a remembered Next), or drops the trail on a fresh pick.
    void recordForwardStep(int fromIndex, int toIndex);
    // Navigates to `index` as an internal shuffle jump (Previous retrace / Next
    // replay): always collapses the play-next region so the rows skipped over
    // aren't badged, but keeps the shuffle forward trail intact.
    void playShuffleJump(int index, quint64 timingAttempt);
    // A user-selected track starts a fresh no-repeat shuffle bucket from that
    // row, but keeps back navigation meaningful by preserving history and
    // adding the row we left as the immediate Previous target.
    void refreshShuffleForManualPick(int previousIndex, int selectedIndex);
    void resetShuffleState();
    void remapShuffleStateByOccurrence(const QVector<QString> &oldOrder);
    bool isInjectedPullPlayable(const AutoNext &prepared) const;

    struct ServiceStart {
        bool notifyScrobbler;
        bool startPaused;
        bool stagedStart;
        quint64 timingAttempt = 0;
        qint64 restoredPositionMs = -1;
        bool preservePlayInstance = false;
    };
    void startAt(int index, ServiceStart start, bool explicitJump, bool userInitiated, ResolvePurpose purpose);
    void consumePendingStagedStart();
    void playCurrent(ServiceStart start, ResolvePurpose purpose = ResolvePurpose::Play);
    void resumeActiveSource();
    bool needsResumeAdmission() const;
    void startTrack(Track track, const QString &playbackPath, bool notifyScrobbler,
                    bool startPaused, const PlaybackStartPlan &plan, quint64 timingAttempt = 0);
    void startResolvedTrack(Track track, PlayableSource source, bool notifyScrobbler,
                            bool startPaused, const PlaybackStartPlan &plan, bool stagedStart = false,
                            const PlaybackSessionEvent *durableStart = nullptr, qint64 restoredPositionMs = -1);
    struct ResolvedMetadataUpdate {
        bool rowChanged = false;
        bool metadataBackfilled = false;
    };
    ResolvedMetadataUpdate applySourceMetadata(Track &track, const PlayableSource &source,
                                               bool isPlayingRow = true) const;
    ResolvedMetadataUpdate applyResolvedSourceMetadata(const PlayableSource &source);
    void admitResolvedTrack(Track track, PlayableSource source, ServiceStart start, quint64 generation,
                            bool resume = false);
    void clearPlaybackStall();
    void clearPlaybackError();
    void cancelMediaResolution();
    void releaseActiveLease();
    void releaseReadReservations();
    void endReadReservation(quint64 token);
    void clearServiceArtworkSource();
    void releasePreparedLease(bool preserveOpening = false, bool keepCachedOpening = false);
    void maybeBootPrefetch();
    void releaseBootPrefetch(bool preserveOpening = false, bool keepCachedOpening = false);
    void cancelDeeperPrefetch();
    void startDeeperPrefetch(int depth);
    void revalidatePreparedLease();
    qint64 preparedSourceExpiryMs() const;
    bool preparedSourceNeedsRefresh(bool armed) const;
    void schedulePreparedRefreshTimer();
    void refreshPreparedSource(bool keepAdmittedHandoff);
    bool serviceHandoffEligible() const;
    void maybeArmServiceHandoff();
    void disarmServiceHandoff(const char *reason);
    qint64 seekPosition() const;
    void revalidateAndResumeActive(qint64 resumePositionMs, bool playing);
    bool canOpenServiceSource(const QString &url) const;
    void recoverServiceSource(qint64 positionMs, bool playing);
    void handleServiceContinuationStalled(bool terminal);
    void withdrawPendingServiceSource();
    void onLeaseInvalidated(const QString &extensionId, const QString &connectionId,
                            const QString &leaseId, const QString &reason);
    void onSourceReadinessChanged(const QString &extensionId, const QString &connectionId,
                                  bool ready, const QString &code, const QString &reason);
    std::optional<PlaybackSourceKey> serviceSourceKey(const Track &track) const;
    QString sourceDisplayName(const QString &extensionId) const;
    bool hasReachableHealthyTrackFrom(int fromIndex) const;
    void stopForTrippedSource(const PlaybackSourceKey &key, const Track &fallbackTrack,
                              const QString &code = {}, const QString &reason = {},
                              const QString &fallbackMessage = {}, bool preserveExactTrack = false);
    qint64 nowMs() const;
    qint64 monotonicNowMs() const;
    muzaiten::PlayInstanceId mintPlayInstance(
        const QString &occurrenceId,
        muzaiten::PlayInstanceState initialState = muzaiten::PlayInstanceState::Pending,
        qint64 initialPositionMs = 0);
    void transitionPlayInstanceState(muzaiten::PlayInstanceState newState,
                                     const QString &errorCode = {},
                                     const QString &errorMessage = {});
    void publishTimebaseSnapshot(qint64 positionMs, double rate);
    bool isPlayInstanceActive() const;
    bool sourceUsable(const PlayableSource &source) const;
    void skipCurrentTrack(const QString &excludePath = {});
    void collapsePlayNextIfStale();
    void scheduleStopAfterDeadlineWakeup();
    void handleStopAfterDeadlineWakeup();
    bool consumeNaturalCompletion();
    void disarmStopAfter(bool restoreGaplessPreparation);
    void stageExistingAutoNext(const AutoNext &next);
    struct PreResolvedAutoNext {
        AutoNext target;
        DecisionContext context;
        RepeatMode repeatMode = RepeatMode::Off;
        bool radioActive = false;
        quint64 providerRevision = 0;
    };
    void onPreparedTrackStarted();
    void onFinished();
    void finishCurrentTrack(std::optional<PreResolvedAutoNext> preResolved, bool emitFinishedSignal = true,
                            PlaybackSessionEvent::EndReason endReason = PlaybackSessionEvent::EndReason::Natural);
    QString resolvePath(const Track &track) const;
    bool acceptTrack(const Track &track) const;
    struct QueueUndoOp {
        enum class Kind { Insert, Remove, Move, Replace };
        struct AnchoredTrack {
            Track track;
            QString prevOriginalOccId;
            QString prevSurvivingOccId;
            QString nextSurvivingOccId;
            bool wasCurrent = false;
        };
        struct MovedOccurrence {
            QString occurrenceId;
            QString prevOriginalOccId;
            QString prevSurvivingOccId;
            QString nextSurvivingOccId;
        };
        Kind kind = Kind::Insert;
        quint64 opSeq = 0;
        QString actorId;
        QStringList touchedOccurrenceIds;
        QHash<QString, quint64> expectedTopTouchByOccurrence;
        quint64 redoWatermark = 0;
        bool hasRedoWatermark = false;
        QString playNextBoundaryBefore;
        QString playNextBoundaryAfter;
        // Insert
        QVector<Track> insertedTracks;
        QString insertPrevAnchorOccId;
        QString insertNextAnchorOccId;
        bool insertWasPlayNext = false;
        // Remove
        QVector<AnchoredTrack> removedItems;
        // Move
        QVector<MovedOccurrence> movedItems;
        QString moveAfterAnchorOccId;
        bool moveBeforeStart = false;
        // Replace
        QVector<Track> beforeQueue;
        QString beforeCurrentOccurrenceId;
        int beforeCurrentIndex = -1;
        QVector<Track> afterQueue;
        QVector<QString> afterOccurrenceIds;
        QString afterCurrentOccurrenceId;
        QueueResetIntent replaceIntent = QueueResetIntent::IntentionalReplace;
    };
    struct ActorUndoStacks {
        QVector<QueueUndoOp> undoStack;
        QVector<QueueUndoOp> redoStack;
    };
    static QString normalizeActorId(const QString &actorId);
    quint64 nextQueueOpSeq() { return ++m_queueOpSeq; }
    quint64 topOccurrenceTouchSeq(const QString &occurrenceId) const;
    void pushOccurrenceTouch(const QStringList &occurrenceIds, quint64 opSeq);
    void popOccurrenceTouch(const QStringList &occurrenceIds, quint64 expectedSeq);
    bool checkCausalTopTouch(const QString &occurrenceId, const QueueUndoOp &op, bool isRedo) const;
    void pruneOccurrenceTouchStacks();
    void pushActorUndoOp(const QString &actorId, QueueUndoOp op);
    void recordQueueHistory(const QString &actorId, const QString &operation, const QStringList &occurrenceIds);
    void restorePlayNextBoundaryByOccurrence(const QString &boundaryOccurrenceId);
    bool hasActivePlayback() const;
    UndoOutcome applyUndoOp(const QString &actorId, QueueUndoOp &op, bool isRedo, UndoPolicy policy,
                            QueueUndoOp &inverseOut);
    bool sourceMatchesOccurrence(const PlayableSource &source, const Track &track) const;

    struct PlaybackStall {
        QString occurrenceId;
        QString code;
        QString reason;
        QString extensionId;
        QString connectionId;
        QString leaseId;
    } m_playbackStall;
    struct PlaybackError {
        QString occurrenceId;
        QString code;
        QString message;
    } m_playbackError;
    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_internalConns;
    std::unique_ptr<PlaybackBackend> m_backend;
    MediaResolver *m_mediaResolver = nullptr;
    std::unique_ptr<PlaybackSessionTracker> m_sessionTracker;
    Async::RequestId m_resolveRequest = 0;
    Async::RequestId m_prepareResolveRequest = 0;
    Async::RequestId m_leaseCheckRequest = 0;
    Async::RequestId m_preparedCheckRequest = 0;
    Async::RequestId m_preparedRefreshRequest = 0;
    muzaiten::native::NativeTimer m_preparedRefreshTimer;
    quint64 m_preparedReadReservation = 0;
    bool m_preparedRefreshFailed = false;
    int m_preparedRefreshCount = 0;
    Async::RequestId m_bootResolveRequest = 0;
    Async::RequestId m_deeperResolveRequest = 0;
    quint64 m_deeperGeneration = 0;
    bool m_deeperBlocked = false;
    PlayableSource m_deeperSource;
    QString m_preparedOpeningKey;
    quint64 m_startGeneration = 0;
    // Counts explicit playback transport commands (playAt/playCurrent/stop/clearAll/stage).
    quint64 m_playbackCommandGeneration = 0;
    quint64 m_playbackSessionGeneration = 0;
    muzaiten::PlayInstanceId m_playInstanceId;
    QString m_playInstanceOccurrenceId;
    muzaiten::PlayInstanceState m_playInstanceState = muzaiten::PlayInstanceState::None;
    quint64 m_playInstanceMintCount = 0;
    bool m_playInstanceHasRenderedAudio = false;
    qint64 m_playInstancePositionMs = 0;
    double m_playInstanceRate = 0.0;
    qint64 m_playInstanceMonotonicAtMs = 0;
    bool m_inOutputSwitch = false;
    bool m_startUserInitiated = true;
    qsizetype m_resolutionFailures = 0;
    PlaybackSourceBreaker m_sourceBreaker;
    QString m_failureStreakAnchorOccurrenceId;
    std::optional<PlaybackSourceKey> m_pendingTrippedSourceKey;
    Track m_pendingTrippedTrack;
    QualityPolicy m_qualityPolicy;
    std::function<qint64()> m_clock;
    qint64 m_longPauseThresholdMs = 60000;
    qint64 m_pausedAtMs = 0;
    bool m_activeLeaseInvalidated = false;
    std::optional<qint64> m_withdrawnServicePosition;
    QString m_continuationRecoveryOccurrenceId;
    int m_continuationRecoveryCount = 0;
    qint64 m_continuationRecoveryPositionMs = -1;
    bool m_preparedLeaseInvalidated = false;
    bool m_preparedLeaseChecked = false;
    QString m_bootOccurrenceId;
    PlayableSource m_bootSource;
    bool m_bootPrefetchEligible = false;
    bool m_currentFirstAudioRendered = false;
    std::optional<bool> m_resumeAfterAdmission;
    bool m_startInProgress = false;
    quint64 m_firstAudioAttempt = 0;
    struct RouteWait {
        enum class Kind { PlayAt, PlayCurrent, AutoNext, StagedAutoNext, PreviousLinear, PreviousShuffle, NextLinear };
        QString occurrenceId;
        int rowIndex = -1;
        ServiceStart start;
        ResolvePurpose purpose;
        bool explicitJump;
        bool userInitiated;
        Kind kind = Kind::PlayAt;
        bool endSessionAsSkipped = false;
    };
    bool blockServiceStart(const Track &track, ServiceStart start, ResolvePurpose purpose,
                           bool explicitJump = false, bool userInitiated = false,
                           RouteWait::Kind kind = RouteWait::Kind::PlayAt,
                           bool endSessionAsSkipped = false);
    void cancelRouteWaitIfRowMovedOrRemoved();
    std::optional<ServiceStart> m_pendingServiceStart;
    std::optional<RouteWait> m_routeWait;
    QString m_activeResolveExtensionId;
    QString m_activeResolveConnectionId;
    QString m_preparedResolveExtensionId;
    QString m_preparedResolveConnectionId;
    struct ServiceResume {
        qint64 position;
        bool playing;
    };
    std::optional<ServiceResume> m_pendingServiceResume;
    PlayableSource m_activeSource;
    PlayableSource m_preparedSource;
    QHash<quint64, QString> m_activeReadReservations;
    QString m_preparedOccurrenceId;
    quint64 m_preparedSourceGeneration = 0;
    muzaiten::native::Deadline m_stopAfterDeadline;
    muzaiten::native::NativeTimer m_stopAfterTimer;
    StopAfterMode m_stopAfterMode = StopAfterMode::None;
    int m_stopAfterRemainingCompletions = 0;
    bool m_preservePreparedNextForStopAfter = false;
    PathResolver m_resolvePath;
    TrackGuard m_trackGuard;
    RandomTrackProvider m_randomTracks;
    RandomTrackProvider m_radioTracks;
    RadioPickCommit m_commitRadioPick;
    RadioPickCheck m_canCommitRadioPick;
    PlaybackStartPlanner m_playbackStartPlanner;
    QVector<Track> m_queue;
    int m_queueIndex = -1;
    int m_playNextInsertIndex = -1;
    Track m_currentTrack;
    QString m_pendingStagedStartPath;
    double m_volume = 1.0;

    RepeatMode m_repeatMode = RepeatMode::Off;
    ShuffleMode m_shuffleMode = ShuffleMode::Off;
    int m_libraryShufflePercent = 20;
    int m_radioShufflePercent = 80;
    bool m_radioActive = false;
    // The advance gaplessly prepared for the current track; committed when the
    // backend reports the prepared track started (so the index lands on the row
    // actually preloaded, not a freshly re-rolled shuffle pick). A radio
    // extension prepared here is never preloaded; the boundary plays it.
    AutoNext m_preparedNext;
    // Set while m_preparedNext may still serve the boundary it was decided for.
    std::optional<DecisionContext> m_preparedContext;
    bool m_backendGaplessCleared = false;
    quint64 m_prepareNextGeneration = 0;
    struct ServiceHandoff {
        quint64 generation;
        quint64 attempt;
        std::optional<PlaybackSessionEvent> admitted;
        bool admitting = false;
        bool refreshing = false;
    };
    std::optional<ServiceHandoff> m_serviceHandoff;
    quint64 m_handoffGeneration = 0;
    bool m_handoffRefused = false;
    // Counts structural queue changes (queueChanged / queueReset).
    const std::shared_ptr<muzaiten::QueueRevision> m_queueRevision = std::make_shared<muzaiten::QueueRevision>();
    // Counts full queue replacements (resetQueue).
    quint64 m_queueResetGeneration = 0;
    // Increments when shuffle cycle state is reset (not on unrelated tail edits).
    quint64 m_shufflePoolVersion = 1;
    // Counts provider installations or replacements (setRandomTrackProvider / setRadioProvider).
    quint64 m_providerRevision = 1;
    std::mt19937 m_random{std::random_device{}()};
    // Queue rows already played in the current shuffle cycle (includes current).
    QSet<int> m_shuffleVisited;
    // Previously-current rows, for retracing under shuffle on Previous (back trail).
    QVector<int> m_shuffleHistory;
    // Rows retraced past by Previous, so a subsequent Next/auto-advance replays the
    // same shuffle order forward instead of re-rolling. Top is the immediate next.
    // Populated only by Previous; consumed by forward navigation; dropped on any
    // explicit jump, fresh pick, or queue mutation.
    QVector<int> m_shuffleForward;
    struct PendingDsdTakeover {
        bool active = false;
        Track track;
        QString playbackPath;
        QString device;
        bool notifyScrobbler = true;
        bool startPaused = false;
        qint64 resumePositionMs = 0;
        bool seekOnResolve = true;
        bool injectTrack = false;
        bool radioPick = false;
        bool userInitiated = false;
        bool recordHistory = true;
        quint64 providerRevision = 0;
        quint64 timingAttempt = 0;
    };
    PendingDsdTakeover m_pendingDsdTakeover;
    std::optional<PendingInjectedServiceStart> m_pendingInjectedServiceStart;
    bool m_waitingInjectedStart = false;
    // Unqueued tracks rejected during the current skip cascade, excluded from
    // subsequent provider proposals until admission succeeds or the cascade ends.
    QSet<QString> m_transientExcludePaths;
    // Set after a declined/timed-out prompt. Native DSD tracks are then skipped
    // without further prompts until any track has successfully started.
    bool m_skipDsdTakeoverBlock = false;
    // Re-entrancy guard for skipCurrentTrack(): flattens a cascade of skips into
    // one loop instead of recursing a stack frame per skipped track.
    bool m_skipInProgress = false;
    bool m_skipPending = false;
    QHash<QString, ActorUndoStacks> m_actorUndoStacks;
    quint64 m_queueOpSeq = 0;
    quint64 m_queueHistorySeq = 0;
    QHash<QString, QVector<quint64>> m_occurrenceTouchStacks;
    qsizetype m_touchPruneThreshold = 256;
    QSet<QString> m_runtimeInjectedOccurrences;
    QVector<QueueHistoryEntry> m_queueOperationHistory;
    bool m_suppressQueueUndo = false;
    // Set when resetQueue() does not preserve the active occurrence, detaching any
    // prior backend or play-instance state from queue-undo attribution until a new
    // playback start occurs on the current queue.
    bool m_activePlaybackDetachedByReset = false;
};
