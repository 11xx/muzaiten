#pragma once

#include "core/QueueRevision.h"
#include "core/RuntimeIdentity.h"
#include "core/Track.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Signal.h"
#include "playback/PlaybackBackend.h"
#include "player/MediaResolver.h"
#include "player/PlaybackSessionEvent.h"
#include "player/PlaybackSourceBreaker.h"
#include "player/PlayerTypes.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

class PlaybackSessionTracker;

// Window-free playback/queue state machine: owns the playback backend, the
// canonical queue triple (tracks, current index, play-next boundary), the
// current track and the volume. MainWindow (and MPRIS/IPC/scrobble wiring)
// observe it through signals; everything UI- or persistence-shaped stays in
// the owner. The play-next region is [queueIndex + 1, playNextInsertIndex).
class PlayerCore final {
public:
    // Resolves a track to a readable file path (link roots etc.); an empty
    // result marks the track unplayable.
    using PathResolver = std::function<std::string(const Track &)>;
    // Optional admission predicate guarding tracks entering the queue or
    // presentation state (used in Core mode to reject unadmitted raw local tracks).
    using TrackGuard = std::function<bool(const Track &)>;
    // Supplies up to `count` library tracks for library-wide shuffle, excluding
    // anything already in the queue. Keeps PlayerCore free of any DB dependency.
    using RandomTrackProvider = std::function<std::vector<Track>(int count, const std::unordered_set<std::string> &excludePaths)>;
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
        std::string device;
        std::string reason;
    };
    using DsdTakeoverRequest = PlayerDsdTakeoverRequest;
    using PlaybackStartPlanner = std::function<PlaybackStartPlan(const Track &)>;

    using StopAfterMode = PlayerStopAfterMode;
    using QueueResetIntent = PlayerQueueResetIntent;

    enum class UndoStatus {
        Applied,
        Empty,
        Conflict,
    };

    using UndoPolicy = PlayerUndoPolicy;

    struct UndoOutcome {
        UndoStatus status = UndoStatus::Empty;
        std::string errorCode;
        std::string errorMessage;
    };

    struct QueueHistoryEntry {
        std::uint64_t seq = 0;
        std::int64_t timestampMs = 0;
        std::string actorId;
        std::string operation;
        std::vector<std::string> occurrenceIds;
    };

    using StopAfterStatus = PlayerStopAfterStatus;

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
    void setLongPauseThresholdMs(std::int64_t thresholdMs) { m_longPauseThresholdMs = std::max<std::int64_t>(0, thresholdMs); }
    void setClock(std::function<std::int64_t()> clock) { m_clock = std::move(clock); }
    void setSessionClock(std::function<std::int64_t()> monotonicClock, std::function<std::int64_t()> wallClock = {});
    PlaybackSessionTracker *sessionTracker() const { return m_sessionTracker.get(); }
    std::uint64_t startGeneration() const { return m_startGeneration; }
    std::uint64_t playbackSessionGeneration() const { return m_playbackSessionGeneration; }
    muzaiten::PlayInstanceId playInstanceId() const { return m_playInstanceId; }
    muzaiten::PlayInstanceState playInstanceState() const { return m_playInstanceState; }
    std::string playInstanceOccurrenceId() const { return m_playInstanceOccurrenceId; }
    std::uint64_t playInstanceMintCount() const { return m_playInstanceMintCount; }
    muzaiten::TimebaseSnapshot timebaseSnapshot() const;
    std::string currentOccurrenceId() const;
    std::string playNextBoundaryOccurrenceId() const;
    int indexOfOccurrence(const std::string &occurrenceId) const;
    std::string preparedOccurrenceId() const { return m_preparedOccurrenceId; }
    const PlayableSource &preparedSource() const { return m_preparedSource; }
    bool hasArmedServiceHandoff() const { return m_serviceHandoff.has_value() && !m_serviceHandoff->refreshing; }
    static std::string defaultActorId() { return "default"; }
    std::string playbackStallReason() const;
    std::string playbackErrorCode() const;
    std::string playbackErrorMessage() const;
    bool isSourceBreakerOpen(const std::string &extensionId, const std::string &connectionId = {}) const;
    std::uint64_t queueRevision() const { return m_queueRevision->current(); }
    muzaiten::QueueRevision::Fence queueRevisionFence(std::uint64_t expected) const
    {
        return {m_queueRevision, expected};
    }
    std::string currentPlaybackSessionId() const;
    std::optional<PlaybackReportScope> admittedReportScope(const Track &track) const;
    bool usesExtensionForPlayback(const std::string &id) const;
    const PlayableSource &activeSource() const { return m_activeSource; }
    const PlayableSource *currentServiceArtworkSource() const;
    void attachListenId(const std::string &sessionId, const std::string &listenId);
    void resumeCurrentAfterOutputSwitch(int index, std::int64_t positionMs, bool playing);
    void finishPlaybackSession(PlaybackSessionEvent::EndReason reason);
    void seekTo(std::int64_t positionMs);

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

    const std::vector<Track> &queue() const { return m_queue; }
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
    void seedRandom(std::uint32_t seed)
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

    void restoreServicePaused(int index, std::int64_t positionMs);
    // Continues a local song where it was left. Nothing before the position is heard.
    void playAtPosition(int index, std::int64_t positionMs, bool startPaused);
    void pause();

    // -- transport ---------------------------------------------------------
    void playAt(int index, bool notifyScrobbler = true, bool startPaused = false,
                bool explicitJump = false, bool userInitiated = true,
                ResolvePurpose purpose = ResolvePurpose::Play, std::uint64_t timingAttempt = 0);
    void next();
    void previous();
    void togglePlayPause();
    void play();  // resume, or start the queue when nothing is loaded (MPRIS Play)
    void stop();
    void seekRelative(std::int64_t offsetMs);
    StopAfterStatus stopAfterStatus() const;
    void armStopAfterMinutes(int minutes);
    void armStopAfterDuration(std::chrono::milliseconds duration);
    void armStopAfterCompletions(int count);
    // Stop after the last song of the current album, or of the queue. The songs
    // that remain are counted again whenever the queue or the position changes.
    // Repeat One waits meanwhile.
    void armStopAfterAlbum();
    void armStopAfterQueueEnd();
    void cancelStopAfter();
    void setVolume(double volume0To1);
    // Completes the one outstanding native-DSD takeover request. Stale UI timer
    // callbacks are harmless: they become no-ops after a different track starts.
    void resolveDsdTakeover(bool accepted);
    // The last choice between play and pause for the song that was started.
    bool playRequested() const { return m_playRequested; }
    std::optional<DsdTakeoverRequest> pendingDsdTakeoverRequest() const;
    // Where a restored song starts that is still being fetched. A seek moves it.
    std::optional<std::int64_t> pendingRestorePosition() const;
    // Records the saved position for a deferred DSD takeover. When seekOnResolve
    // is false, an external resume coordinator (PlaybackStateKeeper) owns the
    // post-start seek and settlement rather than resolveDsdTakeover().
    bool setPendingDsdResumePosition(std::int64_t positionMs, bool seekOnResolve = true);
    bool hasPendingServiceResolution() const { return m_resolveRequest != 0 || m_pendingServiceStart.has_value() || m_routeWait.has_value(); }
    // Also true while a start that waited for its accounts is being handed on.
    bool resumedStartIsPending() const { return hasPendingServiceResolution() || m_leavingRouteWait; }
    struct ExtensionIdentityScope {
        bool publicScope = false;
        std::string connectionId; // Empty for public scope or connectionless @extension.
    };
    void patchExtensionIdentity(const ExtensionTrackOwnerKey &ownerKey, const LocalCatalogueIdentity &catalogue,
                                const std::string &listingId);
    void patchExtensionIdentity(const std::string &path, const LocalCatalogueIdentity &catalogue, const std::string &listingId,
                                const ExtensionIdentityScope &scope);
    void backfillCurrentTrackDuration(std::int64_t durationMs);

    // -- queue mutation ------------------------------------------------------
    void appendAndPlay(const Track &track, const std::string &actorId = {}, int insertRow = -1,
                       std::uint64_t timingAttempt = 0);
    void playTracksNext(const std::vector<Track> &tracks, const std::string &actorId = {});
    void appendTracks(const std::vector<Track> &tracks, const std::string &actorId = {});
    void restoreEnqueuedTracks(const std::vector<std::pair<std::ptrdiff_t, Track>> &placements);
    // Radio's batch-append path: appends each track through the SAME
    // aboutToInjectLibraryTrack signal a single JIT pick uses, one emission per
    // track, then updates the queue once. Deliberately distinct from
    // appendTracks()/aboutToAddTracks: for a playlist-sourced queue,
    // aboutToAddTracks tells the owner to mirror the tracks into that playlist
    // (see MainWindow::prepareQueueForTrackAddition): exactly what a batch of
    // radio picks must NOT do, since they were never part of that playlist.
    void injectTracks(const std::vector<Track> &tracks);
    // Runtime-internal finite continuation splice: inserts accepted tracks at
    // `destinationRow` without pushing user undo entries, mirroring into a
    // backing playlist, or marking rows as generated recommendations. Shifts
    // current and play-next indices strictly so active playback and play-next
    // priority stay intact.
    std::vector<std::string> insertContinuationTracksAt(int destinationRow, const std::vector<Track> &tracks);
    void insertTracksAt(int destinationRow, const std::vector<Track> &tracks, const std::string &actorId = {});
    void moveRows(const std::vector<int> &rows, int destinationRow, const std::string &actorId = {});
    void removeRows(const std::vector<int> &rows, const std::string &actorId = {});
    int deduplicateQueue(const std::string &actorId = {});
    UndoOutcome undoQueueEditForActor(const std::string &actorId,
                                      UndoPolicy policy = UndoPolicy::PreserveActiveAround);
    UndoOutcome redoQueueEditForActor(const std::string &actorId,
                                      UndoPolicy policy = UndoPolicy::PreserveActiveAround);
    bool undoQueueEdit();
    bool redoQueueEdit();
    bool canUndoQueueEdit(const std::string &actorId = {}) const;
    bool canRedoQueueEdit(const std::string &actorId = {}) const;
    int undoDepthForActor(const std::string &actorId) const;
    int redoDepthForActor(const std::string &actorId) const;
    std::uint64_t lastUndoOpSeqForActor(const std::string &actorId) const;
    std::uint64_t activeUndoOpSeq() const noexcept { return m_activeUndoOpSeq; }
    bool extendReplaceUndoOpWithInjected(const std::string &actorId, std::uint64_t opSeq,
                                         const std::vector<Track> &appended);
    bool discardTopUndoOp(const std::string &actorId, std::uint64_t opSeq);
    void clearQueueUndoHistory();
    std::vector<QueueHistoryEntry> queueOperationHistory() const { return m_queueOperationHistory; }
    // Queue clearing; user confirmation and snapshot/backlog policy stay with
    // the caller.
    void clearKeepingCurrent(const std::string &actorId = {});
    void clearAll(const std::string &actorId = {});
    void collapsePlayNext();
    void patchTracksFromMetadata(const std::vector<Track> &tracks);
    // Fills queue rows that have no file yet, by occurrence.
    void locateTracks(const std::vector<Track> &tracks);
    bool mergeExtensionTrackMetadata(const std::vector<Track> &updates, bool fresherLive = true);
    bool patchHydratedExtensionQueueRows(const std::vector<Track> &hydrated);
    bool updateExtensionArtwork(const ExtensionTrackOwnerKey &owner, const ExtensionArtworkUpdate &update);
    void markTracksMissing(const std::vector<std::string> &paths);
    void markTracksPresent(const std::vector<std::string> &paths);
    void updateTrackRating(const std::string &path, int rating0To100, bool hasUserRating,
                           bool useFileFallback = true, const std::string &recordingSubject = {},
                           const std::optional<ExtensionTrackOwnerKey> &ownerKey = std::nullopt);
    void updateTrackPreference(const std::string &path, const std::string &preference,
                               const std::string &recordingSubject = {},
                               const std::optional<ExtensionTrackOwnerKey> &ownerKey = std::nullopt);
    // After a tag write the file rating equals the user rating; patch all three
    // rating fields. Returns true when the current track was affected.
    bool applyRatingSync(const std::string &path, int effectiveRating0To100);

    // -- restore / snapshot support ----------------------------------------
    // Replaces the queue triple. IntentionalReplace clears/rebuilds preparation
    // when the active occurrence is excluded; DerivedEdit matches the active
    // row strictly by queueOccurrenceId and preserves untouched preparation.
    void resetQueue(const std::vector<Track> &tracks, int index = -1, int playNextInsertIndex = -1,
                    QueueResetIntent intent = QueueResetIntent::IntentionalReplace,
                    const std::string &actorId = {}, bool recordUndo = false,
                    bool touchOccurrences = true);
    // Re-presents a track as current without starting playback.
    void presentTrack(const Track &track);
    void armBootPrefetchForRestoredCurrent();
    void prepareNext();

    muzaiten::native::Signal<const PlaybackSessionEvent &> playbackSessionEvent;
    muzaiten::native::Signal<const muzaiten::PlayInstanceId &, muzaiten::PlayInstanceState, const std::string &> playInstanceChanged;
    muzaiten::native::Signal<const muzaiten::TimebaseSnapshot &> timebaseChanged;
    muzaiten::native::Signal<const muzaiten::PlayInstanceId &, const std::string &> playInstanceDurable;
    muzaiten::native::Signal<const muzaiten::PlayInstanceId &> playInstanceFirstAudible;
    muzaiten::native::Signal<const muzaiten::PlayInstanceId &, const muzaiten::PlayInstanceId &> playInstanceSuperseded;
    muzaiten::native::Signal<const muzaiten::PlayInstanceId &, const std::string &, const std::string &> playInstanceFailed;
    // Emitted before a navigation that should not count as rejecting the
    // outgoing track: Previous, or a direct jump to a chosen queue row.
    muzaiten::native::Signal<> aboutToNavigateWithoutRejecting;
    // Emitted before tracks are added, so the owner can apply its queue
    // identity policy (append to source playlist / mark spontaneous).
    muzaiten::native::Signal<const std::vector<Track> &> aboutToAddTracks;
    // Emitted before a library-wide-shuffle OR radio injection appends a fresh,
    // non-source track that the player itself chose (never a user edit). Distinct
    // from aboutToAddTracks: the owner must treat the track as queue-only and must
    // not mirror it into any backing playlist, since it was never part of that
    // source: exactly the semantics a radio session wants for its picks.
    muzaiten::native::Signal<const Track &> aboutToInjectLibraryTrack;
    muzaiten::native::Signal<const std::vector<std::string> &> recommendationsAdded;
    muzaiten::native::Signal<const std::vector<std::string> &> playNextAdded;
    // Queue contents/order changed; observers re-derive every queue view.
    muzaiten::native::Signal<> queueChanged;
    muzaiten::native::Signal<> queueUndoStateChanged;
    muzaiten::native::Signal<std::uint64_t> queueUndoApplied;
    muzaiten::native::Signal<const Track &> queueEndedNaturally;
    muzaiten::native::Signal<> playbackStoppedExplicitly;
    // A silent queue replacement completed; emitted because resetQueue() intentionally does not emit queueChanged.
    muzaiten::native::Signal<> queueReset;
    // Queue track metadata changed in place; row order/current index did not.
    muzaiten::native::Signal<const std::vector<int> &> queueTracksChanged;
    // userInitiated gates "reveal the playing row" behaviour (explicit plays
    // reveal, gapless auto-advance does not).
    muzaiten::native::Signal<int, bool> currentIndexChanged;
    muzaiten::native::Signal<> playNextRangeChanged;
    // A track became current for playback (presentation + optional scrobble).
    muzaiten::native::Signal<const Track &, bool> currentTrackChanged;
    // An in-place output-switch or service-recovery start opened and positioned
    // the current occurrence without replacing its session.
    muzaiten::native::Signal<const Track &, std::int64_t, bool> outputSwitchResumed;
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
    muzaiten::native::Signal<const Track &, const std::string &> dsdTakeoverRequested;
    muzaiten::native::Signal<const Track &, const std::string &, std::string> trackStartSkipped;
    muzaiten::native::Signal<> playbackStallChanged;
    muzaiten::native::Signal<const std::string &> trackStartBlocked;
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
    void setTracksMissing(const std::vector<std::string> &paths, bool missing);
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
        std::string currentOccurrenceId;
        std::string nextOccurrenceId;
        std::string playNextBoundaryOccurrenceId;
        std::uint64_t shufflePoolVersion = 0;
        ShuffleMode shuffleMode = ShuffleMode::Off;
        int libraryShufflePercent = 0;
        int radioShufflePercent = 0;
        bool radioActive = false;
        bool retracing = false;
        RepeatMode repeatMode = RepeatMode::Off;
        bool operator==(const DecisionContext &) const = default;
    };
    DecisionContext decisionContext() const;
    // Whether songs added at the end of the queue replace the prepared one.
    bool appendChangesSuccessor() const;
    std::string effectiveNextOccurrenceId() const;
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
        std::uint64_t timingAttempt = 0;
        Track occurrence;
        bool radioPick = false;
        bool userInitiated = false;
        bool recordHistory = true;
        bool startPaused = false;
        bool startsOnPlay = false; // found while paused, and started only by Play
        std::uint64_t providerRevision = 0;
        std::uint64_t startGeneration = 0;
        std::uint64_t queueRevision = 0;
        std::unordered_set<std::string> excludePaths;
        std::string routedExtensionId;
        std::string routedConnectionId;
    };
    InjectedAdmission applyInjectedAutoNext(AutoNext next, bool userInitiated, bool recordHistory,
                                            bool endSessionAsSkipped, bool enterSkipCascade, std::uint64_t timingAttempt = 0);
    bool isPendingInjectedServiceCurrent(std::uint64_t generation, const std::string &occurrenceId) const;
    void clearMatchingPendingInjectedServiceStart(std::uint64_t generation, const std::string &occurrenceId);
    void cancelPendingInjectedServiceStart();
    InjectedAdmission startInjectedExtensionTrack(const Track &track, bool radioPick, bool userInitiated,
                                                  bool recordHistory, bool endSessionAsSkipped, std::uint64_t timingAttempt);
    void resolvePendingInjectedServiceStart(PendingInjectedServiceStart pending,
                                            const std::shared_ptr<InjectedAdmission> &syncOutcome = {});
    void admitPendingInjectedServiceStart(PendingInjectedServiceStart pending, PlayableSource source,
                                          const std::shared_ptr<InjectedAdmission> &syncOutcome = {});
    InjectedAdmission commitInjectedServiceTrack(const PendingInjectedServiceStart &pending,
                                                 const PlayableSource &source,
                                                 const PlaybackSessionEvent *durableStart);
    void commitInjectedLocalTrack(const Track &track, const std::string &playbackPath,
                                  bool notifyScrobbler, bool startPaused, bool userInitiated,
                                  bool recordHistory, const PlaybackStartPlan &plan, std::uint64_t timingAttempt = 0);
    bool applyAutoNext(const AutoNext &next, bool userInitiated,
                       ResolvePurpose purpose = ResolvePurpose::Play,
                       bool endSessionAsSkipped = false, std::uint64_t timingAttempt = 0,
                       bool startPaused = false);
    void markVisited(int index);
    void pushHistory(int index);
    // Records a forward auto-advance from `fromIndex` to `toIndex`: pushes the
    // departing row onto the back history and consumes the matching entry from
    // the forward trail (a remembered Next), or drops the trail on a fresh pick.
    void recordForwardStep(int fromIndex, int toIndex);
    // A user-selected track starts a fresh no-repeat shuffle bucket from that
    // row, but keeps back navigation meaningful by preserving history and
    // adding the row we left as the immediate Previous target.
    void refreshShuffleForManualPick(int previousIndex, int selectedIndex);
    void resetShuffleState();
    void remapShuffleStateByOccurrence(const std::vector<std::string> &oldOrder);
    bool isInjectedPullPlayable(const AutoNext &prepared) const;

    struct ServiceStart {
        bool notifyScrobbler;
        bool startPaused;
        bool stagedStart;
        std::uint64_t timingAttempt = 0;
        std::int64_t restoredPositionMs = -1;
        bool preservePlayInstance = false;
    };
    // Navigates to `index` as an internal shuffle jump (Previous retrace / Next
    // replay): always collapses the play-next region so the rows skipped over
    // aren't badged, but keeps the shuffle forward trail intact.
    void playShuffleJump(int index, ServiceStart start);
    void startAt(int index, ServiceStart start, bool explicitJump, bool userInitiated, ResolvePurpose purpose);
    // A song is on its way to the backend but has not reached it yet.
    bool startIsPending() const;
    bool pendingStartIsPaused() const;
    void consumePendingStagedStart();
    void playCurrent(ServiceStart start, ResolvePurpose purpose = ResolvePurpose::Play);
    void resumeActiveSource();
    bool needsResumeAdmission() const;
    void startTrack(Track track, const std::string &playbackPath, bool notifyScrobbler,
                    bool startPaused, const PlaybackStartPlan &plan, std::uint64_t timingAttempt = 0,
                    std::int64_t positionMs = -1);
    void startResolvedTrack(Track track, PlayableSource source, bool notifyScrobbler,
                            bool startPaused, const PlaybackStartPlan &plan, bool stagedStart = false,
                            const PlaybackSessionEvent *durableStart = nullptr, std::int64_t restoredPositionMs = -1);
    struct ResolvedMetadataUpdate {
        bool rowChanged = false;
        bool metadataBackfilled = false;
    };
    ResolvedMetadataUpdate applySourceMetadata(Track &track, const PlayableSource &source,
                                               bool isPlayingRow = true) const;
    ResolvedMetadataUpdate applyResolvedSourceMetadata(const PlayableSource &source);
    void admitResolvedTrack(Track track, PlayableSource source, ServiceStart start, std::uint64_t generation,
                            bool resume = false);
    void clearPlaybackStall();
    void clearPlaybackError();
    void cancelMediaResolution();
    void releaseActiveLease();
    void releaseReadReservations();
    void endReadReservation(std::uint64_t token);
    void clearServiceArtworkSource();
    void releasePreparedLease(bool preserveOpening = false, bool keepCachedOpening = false);
    void maybeBootPrefetch();
    void releaseBootPrefetch(bool preserveOpening = false, bool keepCachedOpening = false);
    void cancelDeeperPrefetch();
    void startDeeperPrefetch(int depth);
    void revalidatePreparedLease();
    std::int64_t preparedSourceExpiryMs() const;
    bool preparedSourceNeedsRefresh(bool armed) const;
    void schedulePreparedRefreshTimer();
    void refreshPreparedSource(bool keepAdmittedHandoff);
    bool serviceHandoffEligible() const;
    void maybeArmServiceHandoff();
    void disarmServiceHandoff(const char *reason);
    std::int64_t seekPosition() const;
    void revalidateAndResumeActive(std::int64_t resumePositionMs, bool playing);
    bool canOpenServiceSource(const std::string &url) const;
    void recoverServiceSource(std::int64_t positionMs, bool playing);
    void handleServiceContinuationStalled(bool terminal);
    void withdrawPendingServiceSource();
    void onLeaseInvalidated(const std::string &extensionId, const std::string &connectionId,
                            const std::string &leaseId, const std::string &reason);
    void onSourceReadinessChanged(const std::string &extensionId, const std::string &connectionId,
                                  bool ready, const std::string &code, const std::string &reason);
    std::optional<PlaybackSourceKey> serviceSourceKey(const Track &track) const;
    std::string sourceDisplayName(const std::string &extensionId) const;
    bool hasReachableHealthyTrackFrom(int fromIndex) const;
    void stopForTrippedSource(const PlaybackSourceKey &key, const Track &fallbackTrack,
                              const std::string &code = {}, const std::string &reason = {},
                              const std::string &fallbackMessage = {}, bool preserveExactTrack = false);
    std::int64_t nowMs() const;
    std::int64_t monotonicNowMs() const;
    muzaiten::PlayInstanceId mintPlayInstance(
        const std::string &occurrenceId,
        muzaiten::PlayInstanceState initialState = muzaiten::PlayInstanceState::Pending,
        std::int64_t initialPositionMs = 0);
    void transitionPlayInstanceState(muzaiten::PlayInstanceState newState,
                                     const std::string &errorCode = {},
                                     const std::string &errorMessage = {});
    void publishTimebaseSnapshot(std::int64_t positionMs, double rate);
    bool isPlayInstanceActive() const;
    void settleTakeoverResume(PlaybackBackend::State state);
    bool sourceUsable(const PlayableSource &source) const;
    // Whether a row has a file or a source that is not switched off for now.
    bool rowCanStart(int index) const;
    void stepBack(int position, std::uint64_t attempt, std::uint64_t search);
    std::uint64_t m_previousSearch = 0; // Every later transport request ends a search that still runs.
    void skipCurrentTrack(const std::string &excludePath = {});
    // Passes over a local song that cannot be opened or decoded.
    void skipBrokenSong(const std::string &code, const std::string &reason);
    void collapsePlayNextIfStale();
    // Rows the listener asked to play next wait right after the current row.
    bool playNextAhead() const;
    // Whether stepping to index follows the queue order or the play-next rows.
    bool isLinearConsume(int index) const;
    void scheduleStopAfterDeadlineWakeup();
    void handleStopAfterDeadlineWakeup();
    bool consumeNaturalCompletion();
    // currentHeard tells whether shuffle played the row that is current now.
    void continueAfterRemovedEnd(bool currentHeard);
    void disarmStopAfter(bool restoreGaplessPreparation);
    enum class StopAfterScope { Count, Album, QueueEnd };
    void armStopAfterScope(StopAfterScope scope, std::vector<std::string> album);
    // Songs to play until the scope ends, with the current one. Zero when the
    // listener has left the album.
    bool repeatsSong() const;
    int stopAfterScopeRemaining() const;
    void recountStopAfter();
    void stageExistingAutoNext(const AutoNext &next);
    struct PreResolvedAutoNext {
        AutoNext target;
        DecisionContext context;
        RepeatMode repeatMode = RepeatMode::Off;
        bool radioActive = false;
        std::uint64_t providerRevision = 0;
    };
    void onPreparedTrackStarted();
    void onFinished();
    void finishCurrentTrack(std::optional<PreResolvedAutoNext> preResolved, bool emitFinishedSignal = true,
                            PlaybackSessionEvent::EndReason endReason = PlaybackSessionEvent::EndReason::Natural);
    std::string resolvePath(const Track &track) const;
    bool acceptTrack(const Track &track) const;
    struct QueueUndoOp {
        enum class Kind { Insert, Remove, Move, Replace };
        struct AnchoredTrack {
            Track track;
            std::string prevOriginalOccId;
            std::string prevSurvivingOccId;
            std::string nextSurvivingOccId;
            bool wasCurrent = false;
        };
        struct MovedOccurrence {
            std::string occurrenceId;
            std::string prevOriginalOccId;
            std::string prevSurvivingOccId;
            std::string nextSurvivingOccId;
        };
        Kind kind = Kind::Insert;
        std::uint64_t opSeq = 0;
        std::string actorId;
        std::vector<std::string> touchedOccurrenceIds;
        std::unordered_map<std::string, std::uint64_t> expectedTopTouchByOccurrence;
        std::uint64_t redoWatermark = 0;
        bool hasRedoWatermark = false;
        std::string playNextBoundaryBefore;
        std::string playNextBoundaryAfter;
        // Insert
        std::vector<Track> insertedTracks;
        std::string insertPrevAnchorOccId;
        std::string insertNextAnchorOccId;
        bool insertWasPlayNext = false;
        // Remove
        std::vector<AnchoredTrack> removedItems;
        // Move
        std::vector<MovedOccurrence> movedItems;
        std::string moveAfterAnchorOccId;
        bool moveBeforeStart = false;
        // Replace
        std::vector<Track> beforeQueue;
        std::string beforeCurrentOccurrenceId;
        int beforeCurrentIndex = -1;
        std::vector<Track> afterQueue;
        std::vector<std::string> afterOccurrenceIds;
        std::string afterCurrentOccurrenceId;
        QueueResetIntent replaceIntent = QueueResetIntent::IntentionalReplace;
    };
    struct ActorUndoStacks {
        std::vector<QueueUndoOp> undoStack;
        std::vector<QueueUndoOp> redoStack;
    };
    static std::string normalizeActorId(const std::string &actorId);
    std::uint64_t nextQueueOpSeq() { return ++m_queueOpSeq; }
    std::uint64_t topOccurrenceTouchSeq(const std::string &occurrenceId) const;
    void pushOccurrenceTouch(const std::vector<std::string> &occurrenceIds, std::uint64_t opSeq);
    void popOccurrenceTouch(const std::vector<std::string> &occurrenceIds, std::uint64_t expectedSeq);
    bool checkCausalTopTouch(const std::string &occurrenceId, const QueueUndoOp &op, bool isRedo) const;
    void pruneOccurrenceTouchStacks();
    void pushActorUndoOp(const std::string &actorId, QueueUndoOp op);
    void recordQueueHistory(const std::string &actorId, const std::string &operation, const std::vector<std::string> &occurrenceIds);
    void restorePlayNextBoundaryByOccurrence(const std::string &boundaryOccurrenceId);
    bool hasActivePlayback() const;
    UndoOutcome applyUndoOp(const std::string &actorId, QueueUndoOp &op, bool isRedo, UndoPolicy policy,
                            QueueUndoOp &inverseOut);
    bool sourceMatchesOccurrence(const PlayableSource &source, const Track &track) const;

    struct PlaybackStall {
        std::string occurrenceId;
        std::string code;
        std::string reason;
        std::string extensionId;
        std::string connectionId;
        std::string leaseId;
    } m_playbackStall;
    struct PlaybackError {
        std::string occurrenceId;
        std::string code;
        std::string message;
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
    std::uint64_t m_preparedReadReservation = 0;
    bool m_preparedRefreshFailed = false;
    int m_preparedRefreshCount = 0;
    Async::RequestId m_bootResolveRequest = 0;
    Async::RequestId m_deeperResolveRequest = 0;
    std::uint64_t m_deeperGeneration = 0;
    bool m_deeperBlocked = false;
    PlayableSource m_deeperSource;
    std::string m_preparedOpeningKey;
    std::uint64_t m_startGeneration = 0;
    // Counts explicit playback transport commands (playAt/playCurrent/stop/clearAll/stage).
    std::uint64_t m_playbackCommandGeneration = 0;
    std::uint64_t m_playbackSessionGeneration = 0;
    muzaiten::PlayInstanceId m_playInstanceId;
    std::string m_playInstanceOccurrenceId;
    muzaiten::PlayInstanceState m_playInstanceState = muzaiten::PlayInstanceState::None;
    std::uint64_t m_playInstanceMintCount = 0;
    bool m_playInstanceHasRenderedAudio = false;
    std::int64_t m_playInstancePositionMs = 0;
    double m_playInstanceRate = 0.0;
    std::int64_t m_playInstanceMonotonicAtMs = 0;
    bool m_inOutputSwitch = false;
    bool m_startUserInitiated = true;
    std::ptrdiff_t m_resolutionFailures = 0;
    // Local songs that failed without a sound since one was last heard.
    static constexpr int kMaxBrokenSongsInARow = 5;
    int m_brokenSongsInARow = 0;
    // Whether the current source was asked to sound, as opposed to a silent load
    // or a pause.
    bool m_playRequested = false;
    PlaybackSourceBreaker m_sourceBreaker;
    std::string m_failureStreakAnchorOccurrenceId;
    std::optional<PlaybackSourceKey> m_pendingTrippedSourceKey;
    Track m_pendingTrippedTrack;
    QualityPolicy m_qualityPolicy;
    std::function<std::int64_t()> m_clock;
    std::int64_t m_longPauseThresholdMs = 60000;
    std::int64_t m_pausedAtMs = 0;
    bool m_activeLeaseInvalidated = false;
    std::optional<std::int64_t> m_withdrawnServicePosition;
    std::string m_continuationRecoveryOccurrenceId;
    int m_continuationRecoveryCount = 0;
    std::int64_t m_continuationRecoveryPositionMs = -1;
    bool m_preparedLeaseInvalidated = false;
    bool m_preparedLeaseChecked = false;
    std::string m_bootOccurrenceId;
    PlayableSource m_bootSource;
    bool m_bootPrefetchEligible = false;
    bool m_currentFirstAudioRendered = false;
    std::optional<bool> m_resumeAfterAdmission;
    bool m_startInProgress = false;
    std::uint64_t m_firstAudioAttempt = 0;
    struct RouteWait {
        enum class Kind { PlayAt, PlayCurrent, AutoNext, StagedAutoNext, PreviousLinear, PreviousShuffle, NextLinear };
        std::string occurrenceId;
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
    // The wait belongs to an occurrence. It survives edits that keep that row
    // in the queue, wherever the row lands, and ends when the row is gone.
    void followRouteWaitRow();
    std::optional<ServiceStart> m_pendingServiceStart;
    std::optional<RouteWait> m_routeWait;
    bool m_leavingRouteWait = false;
    // The start of a restored song that waits for its accounts or its source.
    const ServiceStart *pendingRestore() const;
    std::string m_activeResolveExtensionId;
    std::string m_activeResolveConnectionId;
    std::string m_preparedResolveExtensionId;
    std::string m_preparedResolveConnectionId;
    struct ServiceResume {
        std::int64_t position;
        bool playing;
    };
    std::optional<ServiceResume> m_pendingServiceResume;
    PlayableSource m_activeSource;
    PlayableSource m_preparedSource;
    std::unordered_map<std::uint64_t, std::string> m_activeReadReservations;
    std::string m_preparedOccurrenceId;
    std::uint64_t m_preparedSourceGeneration = 0;
    muzaiten::native::Deadline m_stopAfterDeadline;
    muzaiten::native::NativeTimer m_stopAfterTimer;
    StopAfterMode m_stopAfterMode = StopAfterMode::None;
    int m_stopAfterRemainingCompletions = 0;
    StopAfterScope m_stopAfterScope = StopAfterScope::Count;
    std::vector<std::string> m_stopAfterAlbum; // Occurrence IDs of its songs.
    bool m_preservePreparedNextForStopAfter = false;
    PathResolver m_resolvePath;
    TrackGuard m_trackGuard;
    RandomTrackProvider m_randomTracks;
    RandomTrackProvider m_radioTracks;
    RadioPickCommit m_commitRadioPick;
    RadioPickCheck m_canCommitRadioPick;
    PlaybackStartPlanner m_playbackStartPlanner;
    std::vector<Track> m_queue;
    int m_queueIndex = -1;
    int m_playNextInsertIndex = -1;
    Track m_currentTrack;
    std::string m_pendingStagedStartPath;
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
    std::uint64_t m_prepareNextGeneration = 0;
    struct ServiceHandoff {
        std::uint64_t generation;
        std::uint64_t attempt;
        std::optional<PlaybackSessionEvent> admitted;
        bool admitting = false;
        bool refreshing = false;
    };
    std::optional<ServiceHandoff> m_serviceHandoff;
    std::uint64_t m_handoffGeneration = 0;
    bool m_handoffRefused = false;
    // Counts structural queue changes (queueChanged / queueReset).
    const std::shared_ptr<muzaiten::QueueRevision> m_queueRevision = std::make_shared<muzaiten::QueueRevision>();
    // Counts full queue replacements (resetQueue).
    std::uint64_t m_queueResetGeneration = 0;
    // Increments when shuffle cycle state is reset (not on unrelated tail edits).
    std::uint64_t m_shufflePoolVersion = 1;
    // Counts provider installations or replacements (setRandomTrackProvider / setRadioProvider).
    std::uint64_t m_providerRevision = 1;
    std::mt19937 m_random{std::random_device{}()};
    // Queue rows already played in the current shuffle cycle (includes current).
    std::unordered_set<int> m_shuffleVisited;
    // Previously-current rows, for retracing under shuffle on Previous (back trail).
    std::vector<int> m_shuffleHistory;
    // Rows retraced past by Previous, so a subsequent Next/auto-advance replays the
    // same shuffle order forward instead of re-rolling. Top is the immediate next.
    // Populated only by Previous; consumed by forward navigation; dropped on any
    // explicit jump, fresh pick, or queue mutation.
    std::vector<int> m_shuffleForward;
    struct PendingDsdTakeover {
        bool active = false;
        Track track;
        std::string playbackPath;
        std::string device;
        bool notifyScrobbler = true;
        bool startPaused = false;
        std::int64_t resumePositionMs = 0;
        bool seekOnResolve = true;
        bool injectTrack = false;
        bool radioPick = false;
        bool userInitiated = false;
        bool recordHistory = true;
        std::uint64_t providerRevision = 0;
        std::uint64_t timingAttempt = 0;
    };
    PendingDsdTakeover m_pendingDsdTakeover;
    // The saved position of an accepted takeover, applied once the device has
    // opened and the song is playing or paused there.
    struct TakeoverResume {
        std::string occurrenceId;
        std::int64_t positionMs = 0;
        std::uint64_t transportRequests = 0;
    };
    std::optional<TakeoverResume> m_takeoverResume;
    std::optional<PendingInjectedServiceStart> m_pendingInjectedServiceStart;
    bool m_waitingInjectedStart = false;
    // Unqueued tracks rejected during the current skip cascade, excluded from
    // subsequent provider proposals until admission succeeds or the cascade ends.
    std::unordered_set<std::string> m_transientExcludePaths;
    // Set after a declined/timed-out prompt. Native DSD tracks are then skipped
    // without further prompts until any track has successfully started.
    bool m_skipDsdTakeoverBlock = false;
    // Re-entrancy guard for skipCurrentTrack(): flattens a cascade of skips into
    // one loop instead of recursing a stack frame per skipped track.
    bool m_skipInProgress = false;
    bool m_skipPending = false;
    std::unordered_map<std::string, ActorUndoStacks> m_actorUndoStacks;
    std::uint64_t m_queueOpSeq = 0;
    std::uint64_t m_queueHistorySeq = 0;
    std::unordered_map<std::string, std::vector<std::uint64_t>> m_occurrenceTouchStacks;
    std::size_t m_touchPruneThreshold = 256;
    std::unordered_set<std::string> m_runtimeInjectedOccurrences;
    std::vector<QueueHistoryEntry> m_queueOperationHistory;
    std::uint64_t m_activeUndoOpSeq = 0;
    bool m_suppressQueueUndo = false;
    // Set when resetQueue() does not preserve the active occurrence, detaching any
    // prior backend or play-instance state from queue-undo attribution until a new
    // playback start occurs on the current queue.
    bool m_activePlaybackDetachedByReset = false;
};
