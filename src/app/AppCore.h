#pragma once

#include "app/RadioPreparation.h"
#include "app/StoreGeneration.h"
#include "core/ScanRoot.h"
#include "core/Track.h"
#include "domain/DomainCoordinator.h"
#include "domain/PortableCommands.h"
#include "extensions/ExtensionCatalogue.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ServiceRouting.h"
#include "fs/StorageProbe.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Signal.h"
#include "playback/PlaybackTypes.h"
#include "reco/RadioProfile.h"
#include "reco/TrackScorer.h"
#include "runtime/PlaybackSources.h"
#include "scrobble/BackfillStatus.h"
#include "scrobble/ListenTracker.h"
#include "scrobble/ScrobbleBackfill.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "scrobble/ScrobbleDestination.h"
#include "scrobble/ScrobbleSessions.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace muzaiten::domain { class HistoryPath; class DomainCoordinator; struct NativeListenAssociation; struct PortableMatch; }
namespace ExtensionArtwork { struct PlaybackImage; }
namespace ExtensionCatalogue { struct ActionSelection; struct DirectActionSelection; }
class CoreScanStore;

class Database;
class DirectDeviceResolver;
class FeatureStore;
class IpcServer;
namespace LegacySource { class ProfileLease; }
class LastFmScrobbler;
class ListenBrainzHub;
class ListenHistoryStore;
class PlayEventRecorder;
class MprisService;
class PlaybackBackend;
class PlayerCore;
class PlaylistDatabase;
class RadioSession;
namespace muzaiten::native {
class LockFile;
class ScopedTempDir;
}
class QueueSession;
class OutputController;
class PlaybackStateKeeper;
class ScanService;
class ImportService;
class RatingSyncService;
class AnalysisService;
class ExtensionHost;
struct ExtensionRadioPage;
class HistoryWriter;
class ServiceRoutingTable;
class SettingsStore;
class WalCheckpointer;
class RecoveryFolder;
class RuntimeIpcV2;

// AppCore and its returned services are confined to the owning runtime thread.
class AppCore final {
    friend class LocalFileExplorerTest;
    friend class TestScrobbleBackfill;
    friend class RuntimeIpcV2;
    friend class RuntimeIpcV2Test;

public:
    // Runtime-thread lookup of one window against a single published snapshot.
    muzaiten::runtime::SourceDecisions playbackSources(const muzaiten::runtime::SourceWindow &window,
        const muzaiten::runtime::SourceAvailability &availability,
        const muzaiten::runtime::SourcePreferences &preferences) const;
    muzaiten::runtime::SourceAvailability serviceAvailability(const muzaiten::runtime::SourceWindow &window,
        muzaiten::runtime::SourceAvailability base = {}) const;
    muzaiten::runtime::SourceDecisions playbackSources(const muzaiten::runtime::SourceWindow &window,
        const muzaiten::runtime::SourcePreferences &preferences) const;
    std::shared_ptr<const ServiceRoutingTable> serviceRouting() const;

    // Runtime-thread mirror of the backfill worker's state, refreshed from its
    // progress/finished/failed signals and published to frontends and IPC.
    using BackfillStatus = ::BackfillStatus;

    // An injected backend is owned by the player and supplies its device policy.
    AppCore(StoreGeneration generation, PlaybackBackend *backend,
        const muzaiten::domain::HistoryPath *selected = nullptr, bool demo = false);
    ~AppCore();

    PlayerCore          *player() const;
    OutputController *outputController() const { return m_output; }
    PlaybackStateKeeper *playbackStateKeeper() const { return m_playbackStateKeeper; }
    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }
    ScanService *scanService() const { return m_scanService; }
    ImportService *importService() const { return m_importService; }
    RatingSyncService *ratingSyncService() const { return m_ratingSyncService; }
    AnalysisService *analysisService() const { return m_analysisService; }
    ExtensionHost *extensionHost() const { return m_extensions; }
    HistoryWriter *historyWriter() const { return m_historyWriter; }
    void beginShutdown(std::function<void(bool)> done,
                       std::chrono::milliseconds budget = std::chrono::milliseconds(5000));
    void scheduleLegacyIdentityReconciliation();
    void scheduleFileSummaryBackfill();
    void pumpFileSummaryBackfill();
    void scheduleFeaturesProjectionMaintenance();
    void beginLibraryRootsUpdate(std::function<void()> ready);
    void endLibraryRootsUpdate(std::optional<std::vector<ScanRoot>> updated = std::nullopt);
    bool libraryRootsUpdateActive() const
    {
        return m_libraryRootsUpdating.load(std::memory_order_acquire);
    }
    bool legacyIdentityReconciliationIdle() const
    {
        return m_legacyIdentityIdle.load(std::memory_order_acquire);
    }
    void setFrontendAvailable(bool available);
    RecoveryFolder *recoveryFolder() const { return m_recoveryFolder.get(); }
    // Persists the queue and radio session a closing window owns.
    void saveWindowState();
    // Drops retained store pages once the frontend that asked for them is
    // destroyed, and restores the interactive budget when a window opens.
    void releaseIdleMemory();
    void trimMemoryCaches();
    void restoreInteractiveMemory();
    void setAnalysisRunning(bool running) { m_analysisRunning = running; }
    bool radioLoading() const { return m_radioLoading; }
    PlaybackBackend     *backend() const;
    Database            *database() const;
    PlaylistDatabase    *playlistDatabase() const;
    SettingsStore       *settings() const;
    QueueSession  *queueSession() const;
    FeatureStore        *features() const;
    ListenHistoryStore  *listenHistory() const;
    ListenTracker       *listenTracker() const;
    PlayEventRecorder   *playEventRecorder() const;
    MprisService        *mpris() const;
    void matchPortable(muzaiten::native::AliveToken requester, muzaiten::domain::PortableMatch match, std::function<void(muzaiten::native::Json)> reply);
    void exportPortable(muzaiten::native::AliveToken requester, muzaiten::domain::ExportPortable command,
        std::function<void(muzaiten::native::Json)> reply);
    void importPortable(muzaiten::native::AliveToken requester, muzaiten::domain::ImportPortable command,
        std::function<void(muzaiten::domain::CoreResult<muzaiten::domain::PortableImportOutcome>)> reply);
    IpcServer           *ipc() const;
    RuntimeIpcV2        *runtimeIpcV2() const { return m_runtimeIpcV2; }
    void onCoreCatalogueBound();
    void notifyCoreCatalogueChanged();
    void notifyCoreRatingsChanged();
    void notifyCorePlaylistsChanged();
    bool isHeadlessRuntime() const;
    void markStartupComplete();
    void completeShutdownReplies(bool clean);
    std::string ipcStoreGeneration() const;
    void setIpcStoreGeneration(std::string generation);
    void setLibraryNotice(muzaiten::native::Json outcome) { m_libraryNotice = std::move(outcome); }
    const muzaiten::native::Json &libraryNotice() const { return m_libraryNotice; }
    std::uint64_t ipcIncarnation() const { return m_ipcIncarnation; }
    void setIpcIncarnation(std::uint64_t incarnation);
    void bumpIpcIncarnation();
    void setIpcClock(std::function<std::int64_t()> clock);
    struct IpcDedupStats {
        int trackedActors = 0;
        int totalEntries = 0;
        std::size_t totalBytes = 0;
        int maxActors = 0;
        std::size_t maxTotalBytes = 0;
    };
    void setIpcDedupPolicy(std::int64_t windowMs, int maxEntriesPerActor);
    void setIpcDedupBounds(int maxActors, std::size_t maxTotalBytes);
    IpcDedupStats ipcDedupStats() const;
    std::uint64_t ipcEffectWatermark() const { return m_ipcEffectWatermark; }
    muzaiten::native::Json ipcDiagnosticStatus() const;
    // Resolves the direct output card by identity for playback and output policy.
    DirectDeviceResolver *directDevices() const { return m_directDevices; }
    const PlaybackProfile &activePlaybackProfile() const { return m_activePlaybackProfile; }
    void setActivePlaybackProfile(const PlaybackProfile &profile) { m_activePlaybackProfile = profile; }
    bool saveActivePlaybackProfile(const PlaybackProfile &profile);
    std::string playbackProfileSaveError() const { return m_playbackProfileSaveError; }
    std::vector<std::string> storageWarnings() const { return m_storageWarnings; }

    ListenBrainzHub       *listenBrainzHub() const;
    LastFmScrobbler       *lastFmScrobbler() const;

    // The configured scrobbling destinations, read from the library settings.
    ScrobbleDestinationSet scrobbleDestinations() const;
    // Removes custom token rows whose destination id is absent from a parseable
    // destinations document.
    void sweepOrphanScrobbleTokens();
    void setScrobbleDestinations(const ScrobbleDestinationSet &destinations);
    void saveScrobbleDestination(const ScrobbleDestination &destination, bool newDestination);
    // Only the named parts change. An empty user name removes it.
    struct ScrobbleDestinationChange {
        std::optional<std::string> apiRoot, name, username;
    };
    void changeScrobbleDestination(const std::string &id, const ScrobbleDestinationChange &change);
    void removeScrobbleDestination(const std::string &id);
    void reconfigureScrobblers();
    void setScrobbleOffline(bool offline);
    ExtensionSecrets &scrobbleSecrets() const;
    using ScrobbleCredentialReply = std::function<void(ScrobbleSessions::Status)>;
    void scrobbleCredentialStatus(const std::string &id, ScrobbleCredentialReply reply);
    void adoptScrobbleCredential(const std::string &id, ExtensionSecretBackend backend, ScrobbleSessions::Done done);
    void moveScrobbleCredential(const std::string &id, ExtensionSecretBackend backend, ScrobbleSessions::Done done);
    // The change takes effect together with the new sign-in, or not at all.
    void storeScrobbleCredential(const std::string &id, ExtensionSecretBackend backend, ScrobbleSessions::Value value,
                                 ScrobbleSessions::Done done, ScrobbleDestinationChange change = {});
    void disconnectScrobbleCredential(const std::string &id, ScrobbleSessions::Done done);
    void retryScrobbleCredential(const std::string &id);
    void testScrobbleCredential(const std::string &id, std::uint64_t requestId, const std::string &apiRoot);
    std::pair<std::string, std::string> resolvedLastFmCredentials() const;
    void startLastFmAuthentication(ExtensionSecretBackend backend);
    void startLastFmAuthentication(const std::string &key, const std::string &secret, ExtensionSecretBackend backend);
    void cancelLastFmAuthentication();

    // Every radio start prepares its session (library-wide song identity,
    // candidate pool, affinities, embeddings) on a worker with its own
    // read-only connections, so the runtime thread never waits on it; radioLoading()
    // is true meanwhile. A later start or stopRadio() discards a preparation
    // still running, and one whose library snapshot no longer matches the live
    // library is prepared again: it never starts playback or records history.

    // Start a rule-based radio session seeded from one or more library tracks.
    // An already playing first seed is kept in place without restarting; another
    // seed starts immediately. Recommendation preparation and queue extension
    // follow asynchronously. Returns false when any path is not in the library.
    bool startRadio(const std::vector<std::string> &seedPaths, bool preserveQueueHistory = false);
    bool startRadio(const std::string &seedPath);

    // How a start whose preparation outlives the call ended. Canceled: a later
    // start or stopRadio() superseded it before it could replace the queue.
    enum class RadioStartOutcome { Started, Unavailable, Canceled };
    // Optional callbacks for such a start, run on the runtime thread.
    // stillAccepted, when set, is polled before retrying and before mutating
    // the queue; returning false cancels the start without touching the queue.
    // commitAcceptance, when set, runs at the final commit boundary right
    // before backlog capture is persisted and the queue is replaced; once it
    // returns true, the start is committed and finished(Started) must agree.
    // beforeQueueReplaced runs once the start committed, right before the queue
    // is replaced; finished runs exactly once with the outcome.
    struct RadioStartHooks {
        std::function<void()> beforeQueueReplaced;
        std::function<void(RadioStartOutcome)> finished;
        std::function<bool()> stillAccepted;
        std::function<bool()> commitAcceptance;
    };
    // The starts below return whether the request was accepted; the queue
    // changes, and hooks.finished reports the outcome, once the preparation
    // finishes. Nothing changes when the outcome is not Started.

    // Start a radio session seeded from an album-artist name. Uses a synthetic
    // seed built from the artist's genre/era aggregate and opens with a
    // representative track by that artist. Returns false when the artist has
    // no library tracks.
    bool startArtistRadio(const std::string &artistName, RadioStartHooks hooks = {});
    // Start a session biased by a saved taste seed. TooLarge: the seed fits the
    // exchange bound as saved but not once this library's genre aliases are
    // applied, so its session copy could not be stored; nothing changes.
    // Unavailable here means the seed itself is missing; an empty candidate
    // pool is reported through hooks.finished.
    enum class TasteRadioStart { Started, Unavailable, TooLarge };
    TasteRadioStart startTasteRadio(const std::string &name, RadioStartHooks hooks = {});
    std::string activeTasteSeedName() const;
    // Start a seedless, radio-backed library mix. Returns false when the mode
    // is unknown; a mix whose filtering cannot produce playable candidates
    // finishes Unavailable.
    bool startMix(const std::string &mode, RadioStartHooks hooks = {});
    // End the session: deactivates radio, discards a start still preparing,
    // and tears down the provider/session. Queue contents stay as they are.
    void stopRadio();
    // Replace only unplayed radio picks below queueRow. Manual queue entries and
    // every row at or above the anchor are preserved. Returns true when a refresh
    // was started.
    bool refreshRadioPicksBelow(int queueRow);
    std::string radioPickReason(const std::string &path) const;
    std::unordered_map<std::string, std::string> radioPickReasonsForPaths(const std::unordered_set<std::string> &paths) const;
    bool trackFlag(const std::string &trackPath, const std::string &flag) const;
    void editGenreSettings(muzaiten::domain::GenreSettingsEdit edit, muzaiten::native::AliveToken requester,
        std::function<void(muzaiten::domain::CoreResult<std::string>)> reply);
    void editContentGroupPin(std::int64_t groupId, const std::string &path, muzaiten::native::AliveToken requester,
        std::function<void(muzaiten::domain::CoreResult<void>)> reply);

    struct LocalFileAdmissionItem {
        std::string path;
        std::optional<Track> track;
        std::string error;
    };
    struct LocalFileAdmissionResult {
        std::vector<LocalFileAdmissionItem> items;
        std::string error;
    };
    using LocalFileAdmissionReply = std::function<void(LocalFileAdmissionResult)>;
    void admitLocalFiles(muzaiten::native::AliveToken requester, std::vector<std::string> paths, LocalFileAdmissionReply reply,
        std::function<bool()> cancelled = {});
    void admitExtensionTracks(muzaiten::native::AliveToken requester, std::vector<Track> tracks, LocalFileAdmissionReply reply,
        std::function<bool()> cancelled = {});
    struct TrackFlagEdit {
        std::string path;
        bool on = false;
        std::optional<ExtensionTrackOwnerKey> ownerKey = std::nullopt;
        std::string recordingId = {};
        std::string extensionListingId = {};
        std::string queueOccurrenceId = {};
    };
    struct TrackFlagEditResult {
        std::string path;
        bool ok = false;
        std::vector<std::string> changedPaths;
    };
    bool setTrackFlagForSong(const Track &track, const std::string &flag, bool on, std::vector<std::string> *changedPaths = nullptr);
    bool setTrackFlagForSong(const std::string &trackPath, const std::string &flag, bool on, std::vector<std::string> *changedPaths = nullptr);
    void setTrackFlagForSongAsync(const std::string &trackPath, const std::string &flag, bool on,
                                  std::function<void(bool, std::vector<std::string>)> reply);
    void setTrackFlagsForSongsAsync(const std::string &flag, const std::vector<TrackFlagEdit> &edits,
                                    std::function<void(std::vector<TrackFlagEditResult>)> reply);
    std::optional<muzaiten::domain::CorePath> selectedCorePath() const;
    int forgetTrackBehaviorForSong(const std::string &trackPath, bool includeImportedListens);
    bool recordRatingEvent(const Track &track,
                           bool hadOldUserRating,
                           int oldUserRating0To100,
                           int oldEffectiveRating0To100,
                           int newRating0To100,
                           const std::string &sourceSurface, const std::string &annotation = {});
    void recordUserQueueRemovals(const std::vector<int> &rows);

    // Radio exploration/batch/refill knobs (plans/music-recommendation-plan.md,
    // "Batch radio queue"). Backed by library-DB settings and exposed through
    // PlayerBar's radio menus. radioExploration() reports the persisted value;
    // a live session can temporarily be higher while "adventurous" is armed.
    int radioExploration() const;
    void setRadioExploration(int value0To100, bool persist);
    int radioBatchSize() const;
    void setRadioBatchSize(int value1To100);
    int radioRefillThreshold() const;
    void setRadioRefillThreshold(int value0To100);
    std::string radioAnchorMode() const;
    void setRadioAnchorMode(const std::string &mode);
    // The "Adventurous (this session)" boost: while a session is active, toggles
    // the LIVE session exploration between 85 and the persisted value; with no
    // session active it arms the next startRadio to begin at 85 (one-shot,
    // consumed and reset by startRadio). Reset on stopRadio too.
    bool radioAdventurous() const;
    void setRadioAdventurous(bool on);

    enum class QueuePlacement { Append, Next, Play, Replace };
    enum class PlayItemClass { Item, Collection };
    enum class PlayIntent { Default, Append, Replace };
    static std::optional<PlayIntent> parsePlayIntent(std::string_view value);
    std::string queuePlayItemsMode() const;
    std::string queuePlayCollectionsMode() const;
    muzaiten::native::Json queuePlayConfigJson() const;
    QueuePlacement resolvePlayPlacement(PlayItemClass itemClass, PlayIntent intent, bool singleTrack) const;

    std::string databasePath() const;
    void submitCatalogueAction(ExtensionCatalogue::ActionSelection selection, muzaiten::native::Json input,
                               std::function<void(muzaiten::native::Json)> reply,
                               PlayIntent intent = PlayIntent::Default);
    void submitDirectCatalogueAction(ExtensionCatalogue::DirectActionSelection selection,
                                     std::function<void(muzaiten::native::Json)> reply, std::string observedRevision = {},
                                     PlayIntent intent = PlayIntent::Default);
    void requestMoreDynamicQueueTracks();
    bool dynamicQueueHasMore() const;
    bool dynamicQueueLoading() const;
    bool dynamicQueueIsGenerated() const;
    bool queueAutoplay() const { return m_radioAutoplay.value_or(m_queueAutoplay); }
    bool queueCanGenerate() const;
    std::string queueContinuationKind() const;
    std::string queueAutoplaySource() const;
    std::string queueAutoplaySourceId() const;
    std::string queueAutoplayPreference() const { return m_queueAutoplaySourcePref; }
    std::string queueAutoplayLabel() const;
    std::string queueAutoplayReason() const;
    muzaiten::native::Json queueAutoplaySourcesJson() const;
    std::string queueAutoplayRun() const;
    int queueGeneratedStartIndex() const;
    void setQueueAutoplay(bool enabled);
    bool setQueueAutoplaySource(const std::string &source, std::string *error = nullptr);
    struct CachedArtworkHint {
        std::string artworkRef;
        std::string artworkSha256;
        std::string extensionId;
        std::string connectionId;
        std::string listingId;
        std::string recordingId;
        std::string releaseId;
        bool isPublic = false;
        bool provisional = false;
        int width = 0;
        int height = 0;
        std::string albumKey;
    };

    struct CachedCoreIds {
        std::string listingId;
        std::string recordingId;
        std::string releaseId;
        bool empty() const { return listingId.empty() && recordingId.empty() && releaseId.empty(); }
    };

    void hydrateExtensionTracks(std::vector<Track> &tracks, bool fresherLive = false, bool patchLiveQueue = true,
                                std::shared_ptr<const ServiceRoutingTable> routingOverride = {},
                                bool allowCoreOpen = true);
    void rehydrateLiveQueueExtensionTracks(std::shared_ptr<const ServiceRoutingTable> routingOverride = {});
    static bool isAdmittedCoreTrack(const Track &track);
    void rememberExtensionTrackMetadata(const Track &track, bool fresherLive = true);
    void rememberExtensionTrackMetadata(const std::vector<Track> &tracks,
                                        muzaiten::domain::CoreStore *openedCore = nullptr,
                                        bool patchLiveQueue = true,
                                        bool fresherLive = true);
    std::optional<CachedArtworkHint> lookupCachedExtensionArtwork(
        const std::string &mediaUri, const std::string &connectionId,
        bool *blockedByPinOut = nullptr) const;
    std::optional<CachedCoreIds> lookupCachedExtensionCoreIds(
        const std::string &mediaUri, const std::string &connectionId) const;
    void rememberExtensionArtworkSha256(const std::string &subjectUri, const std::string &extensionId,
                                        const std::string &connectionId, const std::string &artworkRef,
                                        const std::string &sha256Hex);
    void markExtensionTrackArtworkRefDead(const std::string &subjectUri,
                                          const std::string &extensionId,
                                          const std::string &connectionId,
                                          const std::string &deadRef);
    void healExtensionTrackArtworkRef(const std::string &subjectUri,
                                      const std::string &extensionId,
                                      const std::string &connectionId,
                                      const std::string &newRef,
                                      const std::string &newSha256Hex,
                                      bool newProvisional,
                                      const std::string &requestedRef,
                                      bool publicScope);
    void clearExtensionArtworkCacheHints();
    void scheduleExtensionQueueBackfill(int delayMs = 250);
    void propagatePreferenceToExtension(const Track &track, const std::string &recordingSubject,
                                        const std::string &preference, bool playbackCheckOnly = false);
    const StoreGeneration &stores() const { return m_stores; }
    std::string playlistDatabasePath() const;
    std::string featuresPath() const;
    std::string listenHistoryPath() const;
    // The front command next to the app binary, else on PATH; empty when neither exists.
    static std::string featuresBinary();
    // True while the launch's background `muzaiten features indexes` run holds
    // the feature store's writer lock.
    bool featureIndexMaintenanceRunning() const;
    bool scrobbleOffline() const;
    ListenTracker::Policy scrobbleThreshold() const;
    void persistScrobbleThreshold(ListenTracker::Policy policy, muzaiten::native::AliveToken context,
                                  std::function<void(bool, std::string)> done);
    bool isQuitting() const;

    // Shared start path for the scrobbler backfill, used by both the IPC
    // handler and the Scrobblers menu. Returns "started" | "already-running" |
    // "missing-credentials" | "unknown-service". Starting ListenBrainz clears
    // any stale canceled flag so a later interruption can auto-resume again.
    bool canResumeListenBrainzBackfill() const;
    std::string startBackfill(const std::string &service);
    // Explicit cancel: the ONLY thing that stops eager auto-resume. Marks the
    // ListenBrainz canceled flag (via the runtime store, so it survives
    // even if the app quits before the worker acknowledges) then asks the
    // worker to abort.
    void cancelBackfill();
    // Clear a service's completed/synced marker so the next import re-walks full
    // history (recovers listens added behind an already-imported range). Returns
    // "reset" | "already-running" | "history-unavailable" | "unknown-service".
    // Refuses while any backfill is running so it can't race the live cursor.
    std::string resetBackfill(const std::string &service);
    BackfillStatus backfillStatus() const { return m_backfillStatus; }

    const std::vector<RadioProfile> &radioProfiles() const;
    const RadioProfile &activeRadioProfile() const;
    bool selectRadioProfile(const std::string &name);
    bool previewActiveRadioProfile(const RadioProfile &profile);
    bool commitActiveRadioProfilePreview();
    bool restoreActiveRadioProfile(const RadioProfile &profile);
    bool undoRadioProfile();
    bool redoRadioProfile();
    bool canUndoRadioProfile() const;
    bool canRedoRadioProfile() const;
    bool createRadioProfile(const std::string &name, bool duplicateActive);
    bool renameActiveRadioProfile(const std::string &name);
    bool deleteActiveRadioProfile();
    bool resetActiveRadioProfile();
    bool importRadioProfile(const RadioProfile &profile, bool replace, std::string *error);

    muzaiten::native::Signal<std::string, int> notice;
    muzaiten::native::Signal<> showWindowRequested;
    muzaiten::native::Signal<std::uint64_t> releaseWindowRequested;
    muzaiten::native::Signal<> quitRequested;
    muzaiten::native::Signal<> radioWorkersIdle;
    // Emitted on every backfill progress/finished/failed update, so the
    // Scrobblers menu (which stays open while browsing) can refresh live.
    muzaiten::native::Signal<std::string> scrobbleCredentialsChanged;
    muzaiten::native::Signal<std::string, ScrobbleRemovalStatus> scrobbleRemovalChanged;
    muzaiten::native::Signal<std::string> lastFmAuthenticationSucceeded;
    muzaiten::native::Signal<std::string> lastFmAuthenticationFailed;
    muzaiten::native::Signal<std::string> lastFmAuthenticationUrlReady;
    muzaiten::native::Signal<> backfillStatusChanged;
    // A destination switched itself off after repeated delivery failures.
    muzaiten::native::Signal<std::string, std::string> scrobbleDestinationDisabled;
    muzaiten::native::Signal<bool> radioLoadingChanged;
    muzaiten::native::Signal<> dynamicQueueStateChanged;
    muzaiten::native::Signal<bool> queueAutoplayChanged;
    muzaiten::native::Signal<> featureIndexMaintenanceStarted;
    muzaiten::native::Signal<> featureIndexMaintenanceFinished;

    void showWindow();
    void releaseWindow();
    void quit();

    // Called by playback restoration to resume scrobble state
    // after restoring a saved playback position.
    void resumeScrobblers(const Track &track, std::int64_t elapsedMs, bool playing);
    // Save an output chosen in a mixer as the profile's shared output. Lives
    // here, with playback, so the choice is kept with or without a window.
    void saveAdoptedSharedEndpoint(const std::string &name, const std::string &label);

private:
    friend class RuntimeHost;
    struct NativeWorkerThread;
    std::thread::id m_ownerTid = std::this_thread::get_id();
    muzaiten::native::EventLoop *m_loop = nullptr;
    std::unique_ptr<muzaiten::domain::DomainCoordinator> m_catalogueOwner;
    std::unique_ptr<RecoveryFolder> m_recoveryFolder;

    std::vector<std::string> m_storageWarnings;
    // Counts the frontend shows the runtime has accepted; a release reports the
    // count at its own start so the frontend can drop one that predates its
    // latest show.
    std::uint64_t m_frontendShowGeneration = 0;
    // ~20s after construction, eagerly resume an interrupted ListenBrainz
    // import if one is pending (see startBackfill's cancel-vs-interrupt rule).
    void maybeAutoResumeListenBrainzBackfill();
    // Once per launch: when the feature store lacks an index and no analysis
    // run is active, adds it with `muzaiten features indexes` in the background.
    void maintainFeatureIndexes();
    void finishFeatureIndexMaintenance(const std::string &failure);
    void setupMprisWiring();
    void configureScrobbleDestination(const ScrobbleDestination &destination, bool preserveSameRouteInFlight = false);
    void retireScrobbleInFlight(const std::string &id);
    ScrobblePermit scrobbleUploadPermit(const std::string &id);
    void invalidateScrobbleUploadPermit(const std::string &id);
    void invalidateAllScrobbleUploadPermits();
    void invalidateScrobbleDestination(const std::string &id);
    void restoreScrobblePermit(const std::string &id);
    ScrobbleSessions::SettingRows scrobbleDestinationRows(const std::string &id,
                                                          const ScrobbleDestinationChange &change) const;
    void finishScrobbleCredentialChange(const std::string &id, bool preserveSameRouteInFlight);
    std::string startListenBrainzBackfill(bool manual);
    void setupScrobbleWiring();
    bool publishExternalControls();
    bool setupIpcHandler();
    void restoreQueueSession();
    void restoreSavedPlayback();
    void restorePlaybackModes();
    void updateMprisCapabilities();
    void updateRecoveryBulkActivity();
    void notifyScrobblersTrackStarted(const Track &track);
    muzaiten::native::Json submitQueueTracks(const std::vector<Track> &tracks, QueuePlacement placement, bool play = false,
                                             int replaceStartIndex = 0, const std::string &actorId = {});
    std::vector<Track> portableTracks(const std::string &kind, const std::string &id) const;
    Track ipcPathTrack(const RadioSources &sources, const std::string &path) const;
    std::string queuePrecondition(const muzaiten::native::Json &args) const;
    struct ExtensionAdmission {
        Track track;
        std::optional<ExtensionTrackOwnerKey> owner;
        std::optional<muzaiten::domain::AdmitObservation> command;
    };
    std::expected<ExtensionAdmission, std::string> prepareExtensionAdmission(Track track);
    void patchAdmittedExtensionTrack(const ExtensionAdmission &admission);
    using AnnotationReply = std::function<void(muzaiten::native::Json)>;
    void editPortableAnnotation(const Track &track, std::string recording, const std::string &preference,
                                int rating, AnnotationReply reply, std::optional<muzaiten::QueueRevision::Fence> queueRevision = {});
    muzaiten::native::Json handlePortableIpc(const std::string &command, const muzaiten::native::Json &args);
    std::shared_ptr<muzaiten::native::ScopedTempDir> m_portableTransfer;
    std::weak_ptr<muzaiten::native::ScopedTempDir> m_portableActive;
    std::uint64_t m_portableRequester = 0;
    muzaiten::native::ScopedConnection m_portableDisconnectConn;
    int m_portableAncestors = 0;
    muzaiten::native::Json handleIpcCommand(const std::string &command, const muzaiten::native::Json &args);
    muzaiten::native::Json dispatchIpcCommand(const std::string &command, const muzaiten::native::Json &args,
                                              const std::string &effectiveActor, std::uint64_t effectiveCommandId);
    struct QueueSliceSpec {
        int totalCount = 0;
        int offset = 0;
        int limit = 0;
        bool sliced = false;
        bool hasMore = false;
    };
    muzaiten::native::Json ipcStatus() const;
    bool queueIsPlaylistSourced() const;
    muzaiten::native::Json ipcActiveJobsJson() const;
    muzaiten::native::Json ipcRuntimeInfo() const;
    muzaiten::native::Json ipcPromptJson() const;
    muzaiten::native::Json ipcQueueArray() const;
    muzaiten::native::Json ipcQueueSlice(const muzaiten::native::Json &args, bool defaultSliced, QueueSliceSpec &spec) const;
    std::unordered_map<std::string, std::string> corePreferencesForTracks(const std::vector<Track> &tracks, int offset = 0, int end = -1) const;
    // The same lookup against one Core generation. Opens its own read snapshot
    // once per call and touches no AppCore state, so any thread may call it.
    static std::unordered_map<std::string, std::string> corePreferencesFrom(const muzaiten::domain::CorePath &corePath,
                                                                            const std::vector<Track> &tracks,
                                                                            int offset = 0, int end = -1);
    void publishIpcCoveringDelta(const std::string &domain, const std::vector<std::string> &changedKeys,
                                 const std::string &actorId = {}, std::uint64_t commandId = 0);
    void publishIpcMilestone(const std::string &stage, std::uint64_t commandId, const std::string &actorId,
                             std::uint64_t watermark, const std::string &playInstanceId,
                             const std::string &supersededBy = {}, std::uint64_t supersededByCommandId = 0,
                             const std::string &reportingSessionId = {},
                             const std::string &errorCode = {}, const std::string &errorMessage = {});
    std::int64_t ipcNowMs() const;
    // Build the scrobbler-backfill match index from the library DB (folded
    // artist+title and recording MBID -> track path).
    ScrobbleBackfill::LibraryIndex buildLibraryIndex() const;
    std::vector<std::string> pathsForSongKeyOfTrack(const std::string &trackPath) const;
    // Radio's reads over this core's own (runtime-thread) stores.
    RadioSources radioSources() const;
    // What a start preparation's worker opens for itself.
    RadioStorePaths radioStorePaths() const;
    // The library's content revision, compared against a preparation's snapshot.
    std::int64_t liveLibraryRevision() const;
    // A preparation whose snapshot the library has moved past is prepared
    // again, at most kRadioPreparationRetries times: during a scan the library
    // moves on every completion, and an unbounded retry would never start.
    // The last preparation installs even when outdated; each finish checks
    // what it queues at once (seeds, artist representative, opening picks)
    // against the live library, and the pool's picks are resolved live later.
    static constexpr int kRadioPreparationRetries = 1;
    static constexpr int kRadioArtistRestoreRevalidations = 2;
    bool radioPreparationOutdated(std::int64_t snapshotRevision, int attempt) const;
    TrackScorer::Weights radioScoringWeights() const;
    TrackScorer::RadioSessionDecay radioSessionDecay() const;
    void applyActiveRadioProfile();
    Track resolveRadioPick(const std::string &path, const std::unordered_set<std::string> &blockedPaths) const;
    // Installs `session` (null ends it) as m_radioSession. Picks proposed or
    // batches drawn from the session it replaces are stale from then on.
    void replaceRadioSession(std::unique_ptr<RadioSession> session);
    void installRadioProvider(bool markPicksAsRadio);
    // PlayerCore's radio provider and its commit. Picks are drawn on a copy of
    // the session that replaces it only when PlayerCore commits them, so a
    // pick that never plays leaves no history event and no constraint state.
    std::vector<Track> proposeRadioPicks(int count, const std::unordered_set<std::string> &excludePaths, bool markPicksAsRadio);
    bool canCommitRadioPick(const Track &pick) const;
    bool commitRadioPicks(const Track &pick);
    void recordRadioPicks(const std::vector<Track> &picks);
    bool startPoolRadio(const std::string &kind, const TasteProfile *taste = nullptr, const std::string &name = {},
                        RadioStartHooks hooks = {});
    void saveRadioSessionState();
    void clearRadioSessionState();
    // Resumes the saved session once its rebuild, prepared on a worker,
    // finishes; a start or Stop in the meantime wins and the rebuild is dropped.
    void maybeRestoreRadioSession();
    void prepareRestoredRadioSession(const RestoredRadioRequest &request, std::uint64_t requestId,
                                     int attempt, int artistRevalidations = 0);
    void finishRestoredRadioSession(const RestoredRadioRequest &request, RestoredRadio restored);
    void reconcileRadioPendingState();
    // Maintains the ambient, anchorless radio provider used only by
    // ShuffleMode::Radio. Explicit Start Radio owns m_radioSession while
    // PlayerCore::radioActive() is true and takes precedence. The session is
    // prepared on a worker and replaces the previous one when it finishes,
    // unless a later sync, a mode change or an explicit session came first.
    void syncRadioShuffleSession();
    void prepareRadioShuffleSession(const std::string &currentPath, std::uint64_t syncId, int attempt);
    void finishRadioShuffleSession(ShuffleRadioInputs inputs);

    // Generates up to `count` fresh picks from a snapshot of the rolling
    // context on a worker, resolves the chosen paths on the runtime thread, then
    // queues them via PlayerCore::injectTracks. Stale snapshots are discarded.
    void appendRadioBatch(int count, bool automatic = false);

    // Runs prepare(RadioSources) on a worker over RadioWorkerStores, then
    // finish(RadioPrepared<Result>) on the runtime thread.
    template <typename Result, typename Prepare, typename Finish>
    void prepareRadioOnWorker(Prepare prepare, Finish finish);
    void startRadioWork(std::function<void()> work, std::function<void()> finished, bool duringShutdown = false);
    // Seeded starts are fenced by m_radioRequestId alone, as their queue is
    // already replaced; artist and pool starts also by m_radioStartPreparationId,
    // since they leave the current radio alone until they succeed.
    void prepareSeededRadioStart(const std::vector<std::string> &seedPaths, std::uint64_t requestId, int attempt);
    void finishSeededRadioStart(SeededRadioInputs inputs);
    // Starts an artist or pool start's preparation, superseding one still
    // running. On a current completion, usable(result) checks the result
    // against the live library, dropping what has left it, and a usable
    // result is handed to install(result) right after
    // hooks.beforeQueueReplaced; hooks.finished reports the outcome either way.
    template <typename Result, typename Prepare, typename Usable, typename Install>
    void prepareRadioStart(Prepare prepare, Usable usable, Install install, RadioStartHooks hooks);
    template <typename Result, typename Prepare, typename Usable, typename Install>
    void prepareRadioStartAttempt(Prepare prepare, Usable usable, Install install, RadioStartHooks hooks,
                                  std::uint64_t requestId, std::uint64_t preparationId, int attempt);
    void finishArtistRadioStart(const std::string &artistName, ArtistRadioInputs inputs);
    void finishPoolRadioStart(const PoolRadioRequest &request, PoolRadioStart start);
    // Invalidates an artist or pool start still preparing. The overload with
    // `preparationId` cancels only if that exact preparation is still active.
    void cancelRadioStartPreparation();
    void cancelRadioStartPreparation(std::uint64_t preparationId);
    void setRadioLoading(bool loading);
    void setRadioStartPreparing(bool preparing);
    // Hooked off PlayerCore::currentIndexChanged: while radio is active and
    // batching (batchSize > 1), keeps the configured number of rows queued
    // ahead of the current index so the recommendation stream stays padded.
    void maybeTopUpRadioQueue();
    const StoreGeneration m_stores;
    const bool m_demo;
    std::unique_ptr<LegacySource::ProfileLease> m_profileLease;
    std::unique_ptr<Database>          m_database;
    StorageProbe                       m_playbackStorage;
    std::unique_ptr<Database> m_operationalScrobbles;
    std::unordered_map<std::string, std::string> m_retainedScrobbles;
    std::string m_scrobbleSettingsPath;
    std::unique_ptr<PlaylistDatabase>  m_playlistDb;
    std::unique_ptr<SettingsStore>     m_state;
    std::unique_ptr<FeatureStore>      m_features;
    std::unique_ptr<ListenHistoryStore> m_listenHistory;
    std::unique_ptr<muzaiten::native::LockFile> m_bridgeDeliveryLease;
    std::shared_ptr<const muzaiten::domain::HistoryPath> m_selectedHistory;
    ScrobbleDeliveryPath m_deliveryPath;
    std::unique_ptr<ScrobbleDeliveryStore> m_delivery;
    std::string m_playingListenId, m_acceptedPlayingListenId;
    bool m_historyStorageFailed = false;
    unsigned m_pendingSelectedListens = 0;
    std::optional<std::uint64_t> m_startupListenFrontier;
    std::function<void()> m_selectedListensDrained;
    struct WaitingListen {
        muzaiten::domain::ListenCommand command;
        Track track;
        std::int64_t startedAt = 0;
        std::vector<std::string> owed;
        std::function<void()> accepted;
        bool staged = false; // the scrobble queue holds what is owed
    };
    std::deque<WaitingListen> m_waitingListens;
    std::size_t m_waitingListenBytes = 0;
    bool m_listenInFlight = false;
    bool m_listenTriedAtClose = false;
    muzaiten::native::NativeTimer m_listenRetry;
    int m_listenRetryMs = 0; // the pause before the current attempt

    struct QueuedFlagBatch {
        std::string flag;
        std::vector<TrackFlagEdit> edits;
        std::function<void(std::vector<TrackFlagEditResult>)> reply;
    };
    struct FlagBatchRun;
    std::deque<QueuedFlagBatch> m_queuedFlagBatches;
    std::unordered_set<std::string> m_inFlightFlagKinds;
    std::size_t m_activeFlagSubmits = 0;
    std::function<void()> m_flagWritesDrained;
    std::unordered_map<std::uint64_t, std::jthread> m_flagReaders;
    std::uint64_t m_nextFlagReaderId = 0;
    void pumpFlagBatches();
    void readFlagBatch(QueuedFlagBatch batch);
    // The files and recordings of one song, as one read of the library saw them.
    struct FlagCopies {
        std::vector<std::string> paths;
        std::vector<std::string> recordings; // empty unless every file has one
    };
    void submitFlagBatch(QueuedFlagBatch batch, const std::vector<FlagCopies> &copies);
    void submitFlagBatchChunk(std::shared_ptr<FlagBatchRun> run);
    void finishFlagBatchRun(const std::shared_ptr<FlagBatchRun> &run, bool ok);

    // Preferred copy choices, read one at a time on a worker so that they
    // commit in the order they were asked for.
    struct ContentPinEdit {
        std::int64_t groupId = -1;
        std::string path;
        muzaiten::native::AliveToken requester;
        std::function<void(muzaiten::domain::CoreResult<void>)> reply;
    };
    std::deque<ContentPinEdit> m_contentPinEdits;
    bool m_contentPinReading = false;
    void startNextContentPinEdit();

    std::deque<muzaiten::domain::CatalogueItem> m_pendingRatingContextRecords;
    bool m_ratingContextInFlight = false;
    std::function<void()> m_ratingContextDrained;
    void pumpRatingContextRecords();

    struct LegacyIdentityReconcileRun;
    std::atomic<bool> m_legacyIdentityIdle{true};
    bool m_legacyIdentityReconciling = false;
    bool m_legacyIdentityReconcilePending = false;
    bool m_legacyFilesCarried = false;
    int m_libraryRootsUpdateDepth = 0;
    std::atomic<bool> m_libraryRootsUpdating{false};
    std::shared_ptr<std::atomic_bool> m_legacyIdentityCancel;
    // Set once at the end of the player. Radio preparations stop reading.
    std::shared_ptr<std::atomic_bool> m_radioWorkStop = std::make_shared<std::atomic_bool>(false);
    std::optional<muzaiten::domain::DomainRequest> m_legacyIdentityRequest;
    std::jthread m_legacyIdentityWorker;
    std::function<void()> m_legacyIdentityDrained;
    void startLegacyIdentityReconciliation(int retriesLeft = 3);
    void carryLegacyFiles(std::vector<std::string> roots, std::shared_ptr<const std::vector<std::string>> rows,
        std::size_t first, std::shared_ptr<std::atomic_bool> cancel);
    void submitLegacyIdentityReconciliationChunk(std::shared_ptr<LegacyIdentityReconcileRun> run);
    void finishLegacyIdentityReconciliation();

    StoreFile legacyHistoryFile() const;
    void initializeScrobbleDelivery();
    Database &scrobbleSettings() const;
    std::string scrobbleApplicationSetting(const std::string &key) const;
    void recoverScrobbleDelivery();
    void recoverSelectedSessionListens();
    void publishSelectedSessionListen(const std::string &id, const muzaiten::domain::NativeListenAssociation &scope,
        bool recovering = false);
    void finishSelectedListen();
    std::string backfillMeta(const std::string &key) const;
    void setBackfillMeta(const std::string &key, const std::string &value);
    void publishBackfillPage(std::string account, ScrobbleBackfill::Observations rows, ScrobbleBackfill::PageReply reply);
    void recordSelectedListen(const Track &track, std::int64_t startedAt, const std::vector<std::string> &owed,
        std::function<void()> accepted);
    // Submits the oldest waiting listen. One that the History cannot take now is
    // tried again under its own ID, which the store accepts once.
    void saveWaitingListens();
    void waitingListenAttempted(muzaiten::domain::CoreResult<muzaiten::domain::NativeListenOutcome> result);
    // Listens that still wait owe nothing to these scrobblers.
    void releaseWaitingListens(const std::vector<std::string> &destinations);
    void historyFailed(const std::string &error);
    bool recordSelectedHistoryEvent(std::string kind, const muzaiten::native::Json &body);
    std::string resolveExtensionFlagRecording(const muzaiten::domain::CoreStore &core,
                                            const ServiceRoutingTable &routing,
                                            const TrackFlagEdit &edit) const;
    void armPlaybackFingerprintIfNeeded(const Track &track,
                                        const muzaiten::domain::CoreStore *openedCore = nullptr,
                                        std::string_view knownListingId = {});
    void admitPlaybackFingerprintEvidence(const std::string &mediaUri, std::uint32_t algorithm,
                                          std::uint64_t durationMs, const std::vector<std::uint8_t> &rawFingerprint);
    void clearDynamicQueueContinuation();
    void maybeTopUpDynamicQueue(int currentIndex);
    void requestQueueContinuation(bool automatic);
    void requestLocalRecommendations(const Track &seed, std::uint64_t request);
    void requestServiceRecommendations(const Track &seed, std::uint64_t request);
    muzaiten::native::Json startServiceRadioQueue(const ExtensionCatalogue::Session &session, const Track &seed,
                                                  const ExtensionRadioPage &page, const std::string &actor);
    muzaiten::native::Json beginServiceRadioStart(const ExtensionCatalogue::Session &session, const Track &seed,
                                                  const std::string &actor);
    muzaiten::native::Json cancelPendingServiceRadioStart(std::optional<std::uint64_t> id = std::nullopt);
    muzaiten::native::Json queueRadioStartJson() const;
    bool radioStartPending() const;
    void setRadioStartTimeoutMs(int timeoutMs);
    void completePendingServiceRadioStart(std::uint64_t requestId, Async::Result<ExtensionRadioPage> result);
    void failPendingServiceRadioStart(std::uint64_t requestId, bool isEmpty, const std::string &errorDetail);
    bool restorePendingRadioRollback(bool emitNotice, const std::string &noticeMessage);
    void discardPendingRadioStart(bool emitEvent, bool closeStashedCatalogue = true, bool pushBacklog = true);
    void handlePendingRadioUndoApplied(std::uint64_t opSeq);
    void startRadioAutoplay();
    void endRadioAutoplay();
    bool automaticAdvanceAllowed() const;
    bool acceptQueueRequest(std::uint64_t request) const;
    void finishQueueRequest(std::uint64_t request);
    std::vector<std::string> appendContinuation(std::vector<Track> tracks, bool generated, int insertAt = -1);
    static muzaiten::native::Json catalogueObservation(const ExtensionCatalogue::Result &result);
    int intendedAppendRow() const;
    int appendIntendedTracks(const std::vector<Track> &tracks, const std::string &actor = {});
    void requestCataloguePage(std::uint64_t request);
    void enrichExtensionTrackObservation(const Track &track);
    void syncExtensionPreferenceOnPlayback(const Track &track,
                                           const muzaiten::domain::CoreStore *openedCore = nullptr,
                                           std::string_view knownRecordingId = {});
    void updateExtensionArtwork(const std::string &subjectUri, const std::string &extensionId,
                                const std::string &connectionId, ExtensionArtworkUpdate update);
    void loadExtensionMetadataCache();
    // Saves on a worker, at most every few seconds. `force` writes before it
    // returns.
    void saveExtensionMetadataCache(bool force = false);
    void pumpExtensionQueueBackfill();

    struct CachedExtensionTrackMeta {
        std::string title;
        std::string artist;
        std::string album;
        std::string date;
        std::int64_t durationMs = 0;
        int trackNumber = 0;
        int discNumber = 0;
        std::string albumKey;
        std::string artistKey;
        std::string artworkRef;
        std::string artworkSha256;
        int artworkWidth = 0;
        int artworkHeight = 0;
        bool artworkProvisional = false;
        bool artworkRefDead = false;
        std::string listingId;
        std::string recordingId;
        std::string releaseId;
        std::int64_t updatedMs = 0;
    };
    struct CachedExtensionAlbumMeta {
        std::string title;
        std::string date;
        std::string artworkRef;
        std::string artworkSha256;
        int artworkWidth = 0;
        int artworkHeight = 0;
        bool artworkProvisional = false;
        bool artworkRefDead = false;
        std::string listingId;
        std::string recordingId;
        std::string releaseId;
        std::int64_t updatedMs = 0;
    };
    struct PendingBackfillJob {
        std::string extensionId;
        std::string connectionId;
        std::string service;
        std::string albumKey;
        std::string itemKey;
        std::string trackPath;
        std::string attemptKey;
    };

    struct DynamicQueueContinuation {
        std::uint64_t continuationId = 0;
        std::string extensionId;
        ExtensionConnectionRef connection;
        std::string destination;
        std::string search;
        std::string kind;
        std::string tail;
        std::unordered_set<std::string> finiteOccurrences;
        std::unordered_set<std::string> playNextDetours;
        std::optional<ExtensionCatalogue::Reference> detailRef;
        ExtensionCatalogue::SubjectKind detailKind = ExtensionCatalogue::SubjectKind::Playlist;
        ExtensionCatalogue::Cursor nextCursor;
        int limit = 50;
        int consecutiveEmptyPages = 0;
        bool retryManually = false;
        std::optional<ExtensionCatalogue::Result> bufferedPage;
        std::string observedId;
        std::string observedRevision;
        ExtensionCatalogue::Session observedSession;
    };
    void installDynamicQueueContinuation(DynamicQueueContinuation continuation);
    int lastFiniteOccurrenceIndex(const DynamicQueueContinuation &continuation) const;
    int finiteContinuationInsertIndex(const DynamicQueueContinuation &continuation) const;
    struct ServiceRadioContinuation {
        ExtensionCatalogue::Session session;
        std::string id;
        std::string cursor;
        std::string tail;
        bool retryManually = false;
        std::string undoActor = {};
        std::uint64_t undoOpSeq = 0;
    };
    muzaiten::native::Json installServiceRadio(std::vector<Track> tracks, std::string seedPath,
                                               const ExtensionCatalogue::Session &session,
                                               std::optional<DynamicQueueContinuation> cursor,
                                               const std::string &actor = {});
    struct AutoplayResolution {
        bool canGenerate = false;
        bool continueServiceRadio = false;
        bool continueGeneratedCatalogue = false;
        bool explicitStartRadio = false;
        int seedIndex = -1;
        std::string origin;
        std::string extensionId;
        std::string sourceName;
        std::string label;
        std::string reason;
    };
    AutoplayResolution resolveQueueAutoplay() const;
    bool isGeneratedQueueRow(const Track &track) const;
    bool isEligibleLocalAutoplaySeed(const Track &track) const;
    std::string extensionIdForTrack(const Track &track) const;
    std::string extensionDisplayName(const std::string &extensionId) const;
    std::string extensionRecommendationLabel(const std::string &extensionId) const;
    static std::optional<std::string> normalizeAutoplaySourcePreference(const std::string &raw);
    struct QueueRequest {
        std::uint64_t id;
        std::uint64_t revision;
        std::string tail;
        std::string seedOccurrenceId;
        std::string path;
        bool automatic;
        std::uint64_t intent;
        std::string preference;
        std::string origin;
        bool catalogueContinuation = false;
        std::uint64_t continuationId = 0;
        std::uint64_t transportIntent = 0;
    };
    struct PendingRadioStart;
    std::unique_ptr<PendingRadioStart> m_pendingRadioStart;
    std::uint64_t m_pendingRadioStartSerial = 0;
    std::unique_ptr<muzaiten::native::NativeTimer> m_radioStartTimer;
    int m_radioStartTimeoutMs = 15000;
    std::optional<ServiceRadioContinuation> m_serviceRadio;
    std::optional<QueueRequest> m_queueRequest;
    std::uint64_t m_queueRequestSerial = 0;
    std::uint64_t m_dynamicQueueContinuationSerial = 0;
    std::uint64_t m_playbackIntent = 0;
    std::uint64_t m_transportIntent = 0;
    bool m_appendingContinuation = false;
    std::string m_exhaustedTail;
    std::string m_exhaustedSeed;
    std::string m_exhaustedOrigin;
    std::optional<bool> m_radioAutoplay;
    ExtensionHost::CatalogueOwner m_dynamicQueueOwner;
    ExtensionHost::CatalogueOwner m_extensionBackfillOwner;
    std::string m_armedFingerprintUri;
    std::optional<Track> m_armedFingerprintTrack;
    std::optional<DynamicQueueContinuation> m_dynamicQueueContinuation;
    bool m_settingDynamicQueue = false;
    bool m_queueAutoplay = false;
    std::string m_queueAutoplaySourcePref = "auto";
    std::unordered_set<std::string> m_enrichedExtensionObservationKeys;
    std::unordered_map<std::string, std::string> m_syncedServiceFeedback;
    std::unordered_set<std::string> m_extensionsWithoutDislike;
    std::unordered_map<std::string, CachedExtensionTrackMeta> m_extensionTrackMetaCache;
    std::unordered_map<std::string, CachedExtensionAlbumMeta> m_extensionAlbumMetaCache;
    bool m_extensionMetaCacheDirty = false;
    std::int64_t m_extensionMetaLastSavedMs = 0;
    std::atomic<bool> m_extensionMetaSaving{false};
    std::jthread m_extensionMetaSaver;
    static void writeExtensionMetadataCache(const std::string &target,
        const std::unordered_map<std::string, CachedExtensionTrackMeta> &tracks,
        const std::unordered_map<std::string, CachedExtensionAlbumMeta> &albums);
    std::unordered_set<std::string> m_extensionBackfillAttempted;
    std::unordered_set<std::string> m_extensionBackfillInFlightKeys;
    std::unordered_map<std::string, int> m_extensionBackfillFailCounts;
    bool m_extensionBackfillInFlight = false;
    bool m_extensionBackfillScheduled = false;
    int m_extensionBackfillRequestsThisRev = 0;
    std::uint64_t m_extensionBackfillQueueRev = 0;
    // Declared after the stores it watches, so its connections close first and
    // a store's own close remains the one that removes the WAL.
    std::unique_ptr<WalCheckpointer>   m_walCheckpointer;
    RadioProfileStore                  m_radioProfileStore;
    std::unique_ptr<RadioSession>      m_radioSession;
    std::shared_ptr<const RadioSources::GroupPeersMap> m_radioGroupPeers;
    // The latest uncommitted provider proposal: the session as it stands after
    // the proposed picks, valid while m_radioSessionRevision is unchanged.
    struct RadioProposal {
        std::unique_ptr<RadioSession> session;
        std::vector<Track> picks;
        std::uint64_t sessionRevision = 0;
        bool markPicksAsRadio = false;
    };
    std::optional<RadioProposal>       m_radioProposal;
    PlayerCore       *m_player = nullptr;
    PlaybackBackend  *m_playback = nullptr;
    DirectDeviceResolver *m_directDevices = nullptr;
    OutputController *m_output = nullptr;
    PlaybackStateKeeper *m_playbackStateKeeper = nullptr;
    ScanService *m_scanService = nullptr;
    CoreScanStore *m_coreScanStore = nullptr;
    ImportService *m_importService = nullptr;
    RatingSyncService *m_ratingSyncService = nullptr;
    AnalysisService *m_analysisService = nullptr;
    ExtensionHost *m_extensions = nullptr;
    std::unique_ptr<ExtensionSecrets> m_bridgeSecrets;
    std::unique_ptr<ScrobbleSessions> m_scrobbleSessions;
    std::unordered_map<std::string, ScrobblePermit> m_scrobbleUploadPermits;
    std::unordered_set<std::string> m_removingScrobblers;
    ScrobbleDestinationSet m_configuredScrobblers;
    std::pair<std::string, std::string> m_lastFmAppCredentials;
    bool m_scrobbleUploadsAllowed = false;
    bool m_scrobbleVaultUnlocked = false;
    bool m_backfillCredentialPending = false;
    bool m_backfillResumePending = false;
    std::uint64_t m_backfillRequest = 0;
    std::uint64_t m_lastFmAuthAttempt = 0;
    ScrobblePermit m_lastFmAuthPermit;
    ExtensionSecretBackend m_lastFmAuthBackend = ExtensionSecretBackend::Keyring;
    HistoryWriter *m_historyWriter = nullptr;
    struct ActiveScanSnapshot {
        bool hasProgress = false;
        std::int64_t enumerated = 0;
        std::int64_t total = 0;
        std::int64_t processed = 0;
        std::int64_t remaining = 0;
        std::string phase;
        bool background = false;
    };
    ActiveScanSnapshot m_activeScanState;
    std::int64_t m_fillSessionInitialPending = 0;
    bool m_analysisRunning = false;
    bool m_shutdownStarted = false;
    PlaybackProfile m_activePlaybackProfile;
    std::string m_playbackProfileSaveError;
    ListenTracker::Policy m_scrobbleThreshold;
    ListenTracker    *m_listenTracker = nullptr;
    PlayEventRecorder *m_playEventRecorder = nullptr;
    ListenBrainzHub  *m_listenBrainzHub = nullptr;
    std::unique_ptr<NativeWorkerThread> m_lastFmWorker;
    LastFmScrobbler  *m_lastFmScrobbler = nullptr;
    std::unique_ptr<NativeWorkerThread> m_scrobbleBackfillWorker;
    ScrobbleBackfill *m_scrobbleBackfill = nullptr;
    // Runtime-thread mirror of the worker's busy state, so the IPC trigger can
    // report "already running" without a cross-thread query.
    bool              m_backfillRunning = false;
    BackfillStatus    m_backfillStatus;
    MprisService     *m_mpris = nullptr;
    IpcServer        *m_ipc = nullptr;
    RuntimeIpcV2     *m_runtimeIpcV2 = nullptr;
    std::string       m_ipcStateDir;
    muzaiten::native::Json m_libraryNotice;
    std::atomic<bool> m_startupComplete{false};
    std::vector<std::function<void(const muzaiten::native::Json &)>> m_pendingShutdownReplies;
    bool              m_ipcWired = false;
    std::string       m_ipcStoreGeneration;
    std::uint64_t     m_ipcIncarnation = 1;
    std::function<std::int64_t()> m_ipcClock;
    std::int64_t      m_ipcDedupWindowMs = 60000;
    int               m_ipcDedupMaxEntries = 256;
    int               m_ipcDedupMaxActors = 128;
    std::size_t       m_ipcDedupMaxTotalBytes = 2 * 1024 * 1024;
    std::size_t       m_ipcDedupTotalBytes = 0;
    std::uint64_t     m_ipcEffectWatermark = 0;
    bool              m_inIpcCommand = false;
    // Set while unplayable songs are skipped in one go, until the event loop
    // turns again. Each delta carries the full status, and only the last of
    // such a run is worth building. Domain and changed keys of the ones held.
    bool              m_ipcSkipRun = false;
    std::vector<std::pair<std::string, std::vector<std::string>>> m_ipcHeldDeltas;
    void              holdIpcDeltasForSkipRun();
    bool              m_inCurrentTrackChanged = false;
    std::uint64_t     m_ipcActiveCommandId = 0;
    std::string       m_ipcActiveActorId;
    std::string       m_ipcMintedPlayInstanceId;
    struct IpcRunningCommand {
        std::string payloadHash;
        std::vector<std::function<void(muzaiten::native::Json)>> repeats;
    };
    // Commands with an ID that have not been answered yet, by actor, generation and ID.
    std::unordered_map<std::string, IpcRunningCommand> m_ipcRunningCommands;
    void endIpcCommand(const std::string &runningKey, const muzaiten::native::Json *reply);
    struct IpcDedupGlobalRef {
        std::string dedupKey;
        std::uint64_t commandId = 0;
        std::int64_t recordedAtMs = 0;
    };
    struct IpcDedupEntry {
        std::uint64_t commandId = 0;
        std::string payloadHash;
        std::int64_t recordedAtMs = 0;
        std::size_t estimatedBytes = 0;
        muzaiten::native::Json reply = muzaiten::native::Json::object();
        std::list<IpcDedupGlobalRef>::iterator globalIt;
    };
    struct IpcActorDedupWindow {
        std::uint64_t evictedFloorId = 0;
        std::int64_t lastAccessMs = 0;
        std::size_t totalBytes = 0;
        std::list<std::string>::iterator lruIt;
        std::unordered_map<std::uint64_t, IpcDedupEntry> entries;
        std::deque<std::uint64_t> order;
    };
    void sweepExpiredIpcDedupEntries(std::int64_t nowMs);
    void evictIpcDedupEntry(const std::string &dedupKey, std::uint64_t commandId, bool updateFloor);
    void evictOldestIpcDedupActor();
    void enforceIpcDedupBounds(std::size_t incomingBytes);
    struct IpcTrackedPlayInstance {
        std::uint64_t commandId = 0;
        std::string actorId;
        std::string playInstanceId;
        bool durableEmitted = false;
        bool terminalEmitted = false;
    };
    struct IpcDeferredMilestone {
        std::string stage;
        std::uint64_t commandId = 0;
        std::string actorId;
        std::string playInstanceId;
        std::string supersededBy;
        std::uint64_t supersededByCommandId = 0;
        std::string reportingSessionId;
        std::string errorCode;
        std::string errorMessage;
    };
    std::unordered_map<std::string, IpcActorDedupWindow> m_ipcDedupWindows;
    std::list<std::string> m_ipcDedupActorLru;
    std::list<IpcDedupGlobalRef> m_ipcDedupGlobalEntries;
    std::unordered_map<std::string, IpcTrackedPlayInstance> m_ipcTrackedPlayInstances;
    std::vector<IpcDeferredMilestone> m_ipcDeferredMilestones;
    struct FeatureIndexJob;
    std::shared_ptr<FeatureIndexJob> m_featureIndexJob;
    bool              m_featureIndexMaintenanceTried = false;
    QueueSession *m_queueSession = nullptr;
    bool              m_quitting = false;
    bool              m_selectedSessionStarted = false;
    bool              m_resumeDone = false;
    // Track-start attribution for play events. currentIndexChanged(index,
    // userInitiated) always precedes the matching currentTrackChanged, and
    // aboutToInjectLibraryTrack precedes it for library-shuffle injections, so
    // these carry the attribution forward to the currentTrackChanged handler.
    bool              m_nextStartUserInitiated = false;
    std::string       m_injectedOccurrence;
    // Set before Previous or a direct queue-row jump. The next track start
    // finalizes the outgoing spin as navigation rather than rejection.
    bool              m_nextTransitionIsNavigation = false;
    std::string       m_currentPlayingSource;
    // Paths this radio session has handed out (batch appends + JIT provider
    // picks alike), for telemetry (source "radio") and for the explicit queue
    // refresh action to find unplayed radio rows. User queue removals prune paths from
    // this set too so later playback attribution stays aligned with the queue.
    // Cleared on startRadio/stopRadio.
    std::unordered_set<std::string> m_radioPickPaths;
    // Paths that have become current in this app session. Queue-removal
    // telemetry uses path-level granularity: if the same path was heard once,
    // later duplicate rows are not counted as unheard.
    std::unordered_set<std::string> m_queueHeardPaths;
    // Cached "radio.batchSize" setting (1 = pure JIT, matching pre-batch
    // behaviour exactly); reloaded at each startRadio, otherwise updated live by
    // setRadioBatchSize.
    int               m_radioBatchSize = 15;
    int               m_radioRefillThreshold = 5;
    // Re-entrancy / setup guard for the batch-append paths. Also held across
    // startRadio's own initial clearAll()+appendAndPlay(seed)+appendRadioBatch
    // sequence: appendAndPlay(seed) fires currentIndexChanged synchronously
    // with a 1-row queue, which would otherwise trip maybeTopUpRadioQueue and
    // double-append ahead of the deliberate initial batch.
    bool              m_radioTopUpInProgress = false;
    // radioLoading() is m_radioBatchLoading (a start or batch is generating
    // picks for the current session) or m_radioStartPreparing (an artist or
    // pool start is preparing a session that is not current yet).
    bool              m_radioLoading = false;
    bool              m_radioBatchLoading = false;
    bool              m_radioStartPreparing = false;
    std::uint64_t     m_radioRequestId = 0;
    std::uint64_t     m_radioStartPreparationId = 0;
    std::unordered_map<std::uint64_t, int> m_activeDeferredRadioDeadlines;
    // Optional test seam for deterministic RadioSession construction.
    RadioSessionFactory m_radioSessionFactory;
    // Test seams: workerHook runs on the worker thread during preparation;
    // finishedHook runs on the runtime thread before completion is handled;
    // beforeCommitHook runs on the runtime thread after live usability checks
    // and right before the installation commit boundary.
    std::function<void()> m_radioPreparationWorkerHook;
    std::function<void()> m_radioPreparationFinishedHook;
    std::function<void()> m_radioPreparationBeforeCommitHook;
    std::unordered_map<std::uint64_t, std::jthread> m_radioWorkers;
    std::uint64_t m_nextRadioWorkerId = 0;
    std::jthread m_featuresMaintenanceWorker;
    bool m_featuresMaintenanceRunning = false;
    std::shared_ptr<std::atomic_bool> m_featuresMaintenanceCancel;
    std::function<void()> m_featuresMaintenanceDrained;
    std::shared_ptr<std::atomic_bool> m_adHocAdmissionCancel = std::make_shared<std::atomic_bool>(false);
    int m_activeAdHocAdmissions = 0;
    std::function<void()> m_adHocAdmissionsDrained;
    std::uint64_t     m_radioSessionRevision = 0;
    std::uint64_t     m_radioQueueRevision = 0;
    // "Adventurous" boost state, see setRadioAdventurous's doc comment.
    bool              m_radioAdventurous = false;
    bool              m_radioShuffleSessionActive = false;
    // Bumped by every Radio shuffle sync, so only the latest preparation installs.
    std::uint64_t     m_radioShuffleSyncId = 0;
    // Restoring playback modes happens before restoring the saved queue. Keep
    // the initial anchorless pool usable, then rebuild it once the silent queue
    // presentation supplies the current library track.
    bool              m_radioShuffleAwaitingInitialTrack = false;
    bool              m_radioRestoreDone = false;
    std::string       m_radioSessionKind;
    std::vector<std::string> m_radioSessionSeedPaths;
    std::string       m_radioSessionSeedPath;
    std::string       m_radioSessionAnchorMode = "pinned";
    std::string       m_radioSessionArtistName;
    int               m_radioSessionExploration = 30;
    TrackScorer::Weights m_radioSessionWeights;
    TrackScorer::RadioSessionDecay m_radioSessionDecay = TrackScorer::defaultSessionDecay();
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_nativeConns;
    std::vector<muzaiten::native::ScopedConnection> m_mprisConns;
};
