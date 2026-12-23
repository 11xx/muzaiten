#pragma once

#include "app/StoreGeneration.h"

#include "app/RadioPreparation.h"
#include "core/ScanRoot.h"
#include "core/Track.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Signal.h"
#include "domain/DomainCoordinator.h"
#include "domain/PortableCommands.h"
#include "extensions/ExtensionCatalogue.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ServiceRouting.h"
#include "playback/PlaybackTypes.h"
#include "reco/RadioProfile.h"
#include "reco/TrackScorer.h"
#include "runtime/PlaybackSources.h"
#include "scrobble/ListenTracker.h"
#include "scrobble/ScrobbleBackfill.h"
#include "scrobble/ScrobbleDestination.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "scrobble/ScrobbleSessions.h"

#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>
#include <functional>
#include <chrono>
#include <cstddef>
#include <deque>
#include <expected>
#include <list>
#include <memory>
#include <optional>
#include <thread>
#include <unordered_map>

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
    struct BackfillStatus {
        QString service;          // ListenHistoryStore::ListenBrainz/LastFm, empty when never run
        bool running = false;
        int processed = 0;
        int inserted = 0;          // rows stored by the current/most recent run
        int storedTotal = 0;       // cumulative imported rows in the DB (ListenBrainz)
        qint64 reachedTs = 0;      // ListenBrainz cursor reached; 0 for Last.fm/unknown
        qint64 totalListens = 0;   // ListenBrainz listen-count total; 0 when unknown/Last.fm
        QString lastMessage;       // outcome of the most recent finished/failed run
    };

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
    void endLibraryRootsUpdate(std::optional<QVector<ScanRoot>> updated = std::nullopt);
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
    void markStartupComplete() { m_startupComplete.store(true, std::memory_order_release); }
    void completeShutdownReplies(bool clean);
    QString ipcStoreGeneration() const;
    void setIpcStoreGeneration(QString generation);
    quint64 ipcIncarnation() const { return m_ipcIncarnation; }
    void bumpIpcIncarnation();
    void setIpcClock(std::function<qint64()> clock);
    struct IpcDedupStats {
        int trackedActors = 0;
        int totalEntries = 0;
        qsizetype totalBytes = 0;
        int maxActors = 0;
        qsizetype maxTotalBytes = 0;
    };
    void setIpcDedupPolicy(qint64 windowMs, int maxEntriesPerActor);
    void setIpcDedupBounds(int maxActors, qsizetype maxTotalBytes);
    IpcDedupStats ipcDedupStats() const;
    quint64 ipcEffectWatermark() const { return m_ipcEffectWatermark; }
    muzaiten::native::Json ipcDiagnosticStatus() const;
    // Resolves the direct output card by identity for playback and output policy.
    DirectDeviceResolver *directDevices() const { return m_directDevices; }
    const PlaybackProfile &activePlaybackProfile() const { return m_activePlaybackProfile; }
    void setActivePlaybackProfile(const PlaybackProfile &profile) { m_activePlaybackProfile = profile; }
    bool saveActivePlaybackProfile(const PlaybackProfile &profile);
    QString playbackProfileSaveError() const { return m_playbackProfileSaveError; }
    QStringList storageWarnings() const { return m_storageWarnings; }

    ListenBrainzHub       *listenBrainzHub() const;
    LastFmScrobbler       *lastFmScrobbler() const;

    // The configured scrobbling destinations, read from the library settings.
    ScrobbleDestinationSet scrobbleDestinations() const;
    // Removes custom token rows whose destination id is absent from a parseable
    // destinations document.
    void sweepOrphanScrobbleTokens();
    void setScrobbleDestinations(const ScrobbleDestinationSet &destinations);
    void saveScrobbleDestination(const ScrobbleDestination &destination, bool newDestination);
    void removeScrobbleDestination(const QString &id);
    void reconfigureScrobblers();
    void setScrobbleOffline(bool offline);
    ExtensionSecrets &scrobbleSecrets() const;
    using ScrobbleCredentialReply = std::function<void(ScrobbleSessions::Status)>;
    void scrobbleCredentialStatus(const QString &id, ScrobbleCredentialReply reply);
    void adoptScrobbleCredential(const QString &id, ExtensionSecretBackend backend, ScrobbleSessions::Done done);
    void storeScrobbleCredential(const QString &id, ExtensionSecretBackend backend, ScrobbleSessions::Value value,
                                 ScrobbleSessions::Done done);
    void disconnectScrobbleCredential(const QString &id, ScrobbleSessions::Done done);
    void retryScrobbleCredential(const QString &id);
    void testScrobbleCredential(const QString &id, quint64 requestId, const QString &apiRoot);
    QPair<QString, QString> resolvedLastFmCredentials() const;
    void startLastFmAuthentication(ExtensionSecretBackend backend);
    void startLastFmAuthentication(const QString &key, const QString &secret, ExtensionSecretBackend backend);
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
    bool startRadio(const QStringList &seedPaths, bool preserveQueueHistory = false);
    bool startRadio(const QString &seedPath);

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
    bool startArtistRadio(const QString &artistName, RadioStartHooks hooks = {});
    // Start a session biased by a saved taste seed. TooLarge: the seed fits the
    // exchange bound as saved but not once this library's genre aliases are
    // applied, so its session copy could not be stored; nothing changes.
    // Unavailable here means the seed itself is missing; an empty candidate
    // pool is reported through hooks.finished.
    enum class TasteRadioStart { Started, Unavailable, TooLarge };
    TasteRadioStart startTasteRadio(const QString &name, RadioStartHooks hooks = {});
    QString activeTasteSeedName() const;
    // Start a seedless, radio-backed library mix. Returns false when the mode
    // is unknown; a mix whose filtering cannot produce playable candidates
    // finishes Unavailable.
    bool startMix(const QString &mode, RadioStartHooks hooks = {});
    // End the session: deactivates radio, discards a start still preparing,
    // and tears down the provider/session. Queue contents stay as they are.
    void stopRadio();
    // Replace only unplayed radio picks below queueRow. Manual queue entries and
    // every row at or above the anchor are preserved. Returns true when a refresh
    // was started.
    bool refreshRadioPicksBelow(int queueRow);
    QString radioPickReason(const QString &path) const;
    QHash<QString, QString> radioPickReasonsForPaths(const QSet<QString> &paths) const;
    bool trackFlag(const QString &trackPath, const QString &flag) const;
    void editGenreSettings(muzaiten::domain::GenreSettingsEdit edit, muzaiten::native::AliveToken requester,
        std::function<void(muzaiten::domain::CoreResult<QString>)> reply);
    void editContentGroupPin(qint64 groupId, const QString &path, muzaiten::native::AliveToken requester,
        std::function<void(muzaiten::domain::CoreResult<void>)> reply);

    struct LocalFileAdmissionItem {
        QString path;
        std::optional<Track> track;
        QString error;
    };
    struct LocalFileAdmissionResult {
        QVector<LocalFileAdmissionItem> items;
        QString error;
    };
    using LocalFileAdmissionReply = std::function<void(LocalFileAdmissionResult)>;
    void admitLocalFiles(muzaiten::native::AliveToken requester, QStringList paths, LocalFileAdmissionReply reply,
        std::function<bool()> cancelled = {});
    void admitExtensionTracks(muzaiten::native::AliveToken requester, QVector<Track> tracks, LocalFileAdmissionReply reply,
        std::function<bool()> cancelled = {});
    struct TrackFlagEdit {
        QString path;
        bool on = false;
        std::optional<ExtensionTrackOwnerKey> ownerKey = std::nullopt;
        QString recordingId = {};
        QString extensionListingId = {};
        QString queueOccurrenceId = {};
    };
    struct TrackFlagEditResult {
        QString path;
        bool ok = false;
        QStringList changedPaths;
    };
    bool setTrackFlagForSong(const Track &track, const QString &flag, bool on, QStringList *changedPaths = nullptr);
    bool setTrackFlagForSong(const QString &trackPath, const QString &flag, bool on, QStringList *changedPaths = nullptr);
    void setTrackFlagForSongAsync(const QString &trackPath, const QString &flag, bool on,
                                  std::function<void(bool, QStringList)> reply);
    void setTrackFlagsForSongsAsync(const QString &flag, const QVector<TrackFlagEdit> &edits,
                                    std::function<void(QVector<TrackFlagEditResult>)> reply);
    std::optional<muzaiten::domain::CorePath> selectedCorePath() const;
    int forgetTrackBehaviorForSong(const QString &trackPath, bool includeImportedListens);
    bool recordRatingEvent(const Track &track,
                           bool hadOldUserRating,
                           int oldUserRating0To100,
                           int oldEffectiveRating0To100,
                           int newRating0To100,
                           const QString &sourceSurface, const QString &annotation = {});
    void recordUserQueueRemovals(const QVector<int> &rows);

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
    QString radioAnchorMode() const;
    void setRadioAnchorMode(const QString &mode);
    // The "Adventurous (this session)" boost: while a session is active, toggles
    // the LIVE session exploration between 85 and the persisted value; with no
    // session active it arms the next startRadio to begin at 85 (one-shot --
    // consumed and reset by startRadio). Reset on stopRadio too.
    bool radioAdventurous() const;
    void setRadioAdventurous(bool on);

    enum class QueuePlacement { Append, Next, Play, Replace };
    enum class PlayItemClass { Item, Collection };
    enum class PlayIntent { Default, Append, Replace };
    static std::optional<PlayIntent> parsePlayIntent(const QString &value);
    QString queuePlayItemsMode() const;
    QString queuePlayCollectionsMode() const;
    muzaiten::native::Json queuePlayConfigJson() const;
    QueuePlacement resolvePlayPlacement(PlayItemClass itemClass, PlayIntent intent, bool singleTrack) const;

    QString databasePath() const;
    void submitCatalogueAction(ExtensionCatalogue::ActionSelection selection, muzaiten::native::Json input,
                               std::function<void(muzaiten::native::Json)> reply,
                               PlayIntent intent = PlayIntent::Default);
    void submitDirectCatalogueAction(ExtensionCatalogue::DirectActionSelection selection,
                                     std::function<void(muzaiten::native::Json)> reply, QString observedRevision = {},
                                     PlayIntent intent = PlayIntent::Default);
    void requestMoreDynamicQueueTracks();
    bool dynamicQueueHasMore() const;
    bool dynamicQueueLoading() const;
    bool dynamicQueueIsGenerated() const;
    bool queueAutoplay() const { return m_radioAutoplay.value_or(m_queueAutoplay); }
    bool queueCanGenerate() const;
    QString queueContinuationKind() const;
    QString queueAutoplaySource() const;
    QString queueAutoplaySourceId() const;
    QString queueAutoplayPreference() const { return m_queueAutoplaySourcePref; }
    QString queueAutoplayLabel() const;
    QString queueAutoplayReason() const;
    muzaiten::native::Json queueAutoplaySourcesJson() const;
    QString queueAutoplayRun() const;
    int queueGeneratedStartIndex() const;
    void setQueueAutoplay(bool enabled);
    bool setQueueAutoplaySource(const QString &source, QString *error = nullptr);
    struct CachedArtworkHint {
        QString artworkRef;
        QString artworkSha256;
        QString extensionId;
        QString connectionId;
        QString listingId;
        QString recordingId;
        QString releaseId;
        bool isPublic = false;
        bool provisional = false;
        int width = 0;
        int height = 0;
        QString albumKey;
    };

    struct CachedCoreIds {
        QString listingId;
        QString recordingId;
        QString releaseId;
        bool empty() const { return listingId.isEmpty() && recordingId.isEmpty() && releaseId.isEmpty(); }
    };

    void hydrateExtensionTracks(QVector<Track> &tracks, bool fresherLive = false, bool patchLiveQueue = true,
                                std::shared_ptr<const ServiceRoutingTable> routingOverride = {});
    void rehydrateLiveQueueExtensionTracks(std::shared_ptr<const ServiceRoutingTable> routingOverride = {});
    static bool isAdmittedCoreTrack(const Track &track);
    void rememberExtensionTrackMetadata(const Track &track, bool fresherLive = true);
    void rememberExtensionTrackMetadata(const QVector<Track> &tracks,
                                        muzaiten::domain::CoreStore *openedCore = nullptr,
                                        bool patchLiveQueue = true,
                                        bool fresherLive = true);
    std::optional<CachedArtworkHint> lookupCachedExtensionArtwork(
        const QString &mediaUri, const QString &connectionId,
        bool *blockedByPinOut = nullptr) const;
    std::optional<CachedCoreIds> lookupCachedExtensionCoreIds(
        const QString &mediaUri, const QString &connectionId) const;
    void rememberExtensionArtworkSha256(const QString &subjectUri, const QString &extensionId,
                                        const QString &connectionId, const QString &artworkRef,
                                        const QString &sha256Hex);
    void markExtensionTrackArtworkRefDead(const QString &subjectUri,
                                          const QString &extensionId,
                                          const QString &connectionId,
                                          const QString &deadRef);
    void healExtensionTrackArtworkRef(const QString &subjectUri,
                                      const QString &extensionId,
                                      const QString &connectionId,
                                      const QString &newRef,
                                      const QString &newSha256Hex,
                                      bool newProvisional,
                                      const QString &requestedRef,
                                      bool publicScope);
    void clearExtensionArtworkCacheHints();
    void scheduleExtensionQueueBackfill(int delayMs = 250);
    void propagatePreferenceToExtension(const Track &track, const QString &recordingSubject,
                                        const QString &preference, bool playbackCheckOnly = false);
    const StoreGeneration &stores() const { return m_stores; }
    QString playlistDatabasePath() const;
    QString featuresPath() const;
    QString listenHistoryPath() const;
    // The front command next to the app binary, else on PATH; empty when neither exists.
    static QString featuresBinary();
    // True while the launch's background `muzaiten features indexes` run holds
    // the feature store's writer lock.
    bool featureIndexMaintenanceRunning() const;
    bool scrobbleOffline() const;
    ListenTracker::Policy scrobbleThreshold() const;
    void persistScrobbleThreshold(ListenTracker::Policy policy, muzaiten::native::AliveToken context,
                                  std::function<void(bool, QString)> done);
    bool isQuitting() const;


    // Shared start path for the scrobbler backfill, used by both the IPC
    // handler and the Scrobblers menu. Returns "started" | "already-running" |
    // "missing-credentials" | "unknown-service". Starting ListenBrainz clears
    // any stale canceled flag so a later interruption can auto-resume again.
    bool canResumeListenBrainzBackfill() const;
    QString startBackfill(const QString &service);
    // Explicit cancel: the ONLY thing that stops eager auto-resume. Marks the
    // ListenBrainz canceled flag (via the runtime store, so it survives
    // even if the app quits before the worker acknowledges) then asks the
    // worker to abort.
    void cancelBackfill();
    // Clear a service's completed/synced marker so the next import re-walks full
    // history (recovers listens added behind an already-imported range). Returns
    // "reset" | "already-running" | "history-unavailable" | "unknown-service".
    // Refuses while any backfill is running so it can't race the live cursor.
    QString resetBackfill(const QString &service);
    BackfillStatus backfillStatus() const { return m_backfillStatus; }

    const std::vector<RadioProfile> &radioProfiles() const;
    const RadioProfile &activeRadioProfile() const;
    bool selectRadioProfile(const QString &name);
    bool previewActiveRadioProfile(const RadioProfile &profile);
    bool commitActiveRadioProfilePreview();
    bool restoreActiveRadioProfile(const RadioProfile &profile);
    bool undoRadioProfile();
    bool redoRadioProfile();
    bool canUndoRadioProfile() const;
    bool canRedoRadioProfile() const;
    bool createRadioProfile(const QString &name, bool duplicateActive);
    bool renameActiveRadioProfile(const QString &name);
    bool deleteActiveRadioProfile();
    bool resetActiveRadioProfile();
    bool importRadioProfile(const RadioProfile &profile, bool replace, QString *error);

    muzaiten::native::Signal<QString, int> notice;
    muzaiten::native::Signal<> showWindowRequested;
    muzaiten::native::Signal<quint64> releaseWindowRequested;
    muzaiten::native::Signal<> quitRequested;
    muzaiten::native::Signal<> radioWorkersIdle;
    // Emitted on every backfill progress/finished/failed update, so the
    // Scrobblers menu (which stays open while browsing) can refresh live.
    muzaiten::native::Signal<QString> scrobbleCredentialsChanged;
    muzaiten::native::Signal<QString, ScrobbleRemovalStatus> scrobbleRemovalChanged;
    muzaiten::native::Signal<QString> lastFmAuthenticationSucceeded;
    muzaiten::native::Signal<QString> lastFmAuthenticationFailed;
    muzaiten::native::Signal<QString> lastFmAuthenticationUrlReady;
    muzaiten::native::Signal<> backfillStatusChanged;
    // A destination switched itself off after repeated delivery failures.
    muzaiten::native::Signal<QString, QString> scrobbleDestinationDisabled;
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
    void resumeScrobblers(const Track &track, qint64 elapsedMs, bool playing);
    // Save an output chosen in a mixer as the profile's shared output. Lives
    // here, with playback, so the choice is kept with or without a window.
    void saveAdoptedSharedEndpoint(const QString &name, const QString &label);

private:
    friend class RuntimeHost;
    struct NativeWorkerThread;
    std::thread::id m_ownerTid = std::this_thread::get_id();
    muzaiten::native::EventLoop *m_loop = nullptr;
    std::unique_ptr<muzaiten::domain::DomainCoordinator> m_catalogueOwner;
    std::unique_ptr<RecoveryFolder> m_recoveryFolder;

    QStringList m_storageWarnings;
    // Counts the frontend shows the runtime has accepted; a release reports the
    // count at its own start so the frontend can drop one that predates its
    // latest show.
    quint64 m_frontendShowGeneration = 0;
    // ~20s after construction, eagerly resume an interrupted ListenBrainz
    // import if one is pending (see startBackfill's cancel-vs-interrupt rule).
    void maybeAutoResumeListenBrainzBackfill();
    // Once per launch: when the feature store lacks an index and no analysis
    // run is active, adds it with `muzaiten features indexes` in the background.
    void maintainFeatureIndexes();
    void finishFeatureIndexMaintenance(const QString &failure);
    void setupMprisWiring();
    void configureScrobbleDestination(const ScrobbleDestination &destination, bool preserveSameRouteInFlight = false);
    void retireScrobbleInFlight(const QString &id);
    ScrobblePermit scrobbleUploadPermit(const QString &id);
    void invalidateScrobbleUploadPermit(const QString &id);
    void invalidateAllScrobbleUploadPermits();
    void invalidateScrobbleDestination(const QString &id);
    void restoreScrobblePermit(const QString &id);
    void finishScrobbleCredentialChange(const QString &id, bool preserveSameRouteInFlight);
    QString startListenBrainzBackfill(bool manual);
    void setupScrobbleWiring();
    bool publishExternalControls();
    bool setupIpcHandler();
    void restoreQueueSession();
    void restoreSavedPlayback();
    void restorePlaybackModes();
    void updateMprisCapabilities();
    void updateRecoveryBulkActivity();
    void notifyScrobblersTrackStarted(const Track &track);
    muzaiten::native::Json submitQueueTracks(const QVector<Track> &tracks, QueuePlacement placement, bool play = false,
                                             int replaceStartIndex = 0, const QString &actorId = {});
    QVector<Track> portableTracks(const QString &kind, const QString &id) const;
    Track ipcPathTrack(const RadioSources &sources, const QString &path) const;
    QString queuePrecondition(const muzaiten::native::Json &args) const;
    struct ExtensionAdmission {
        Track track;
        std::optional<ExtensionTrackOwnerKey> owner;
        std::optional<muzaiten::domain::AdmitObservation> command;
    };
    std::expected<ExtensionAdmission, QString> prepareExtensionAdmission(Track track);
    void patchAdmittedExtensionTrack(const ExtensionAdmission &admission);
    using AnnotationReply = std::function<void(muzaiten::native::Json)>;
    void editPortableAnnotation(const Track &track, QString recording, const QString &preference,
                                int rating, AnnotationReply reply, std::optional<muzaiten::QueueRevision::Fence> queueRevision = {});
    muzaiten::native::Json handlePortableIpc(const QString &command, const muzaiten::native::Json &args);
    std::shared_ptr<muzaiten::native::ScopedTempDir> m_portableTransfer;
    std::weak_ptr<muzaiten::native::ScopedTempDir> m_portableActive;
    quint64 m_portableRequester = 0;
    muzaiten::native::ScopedConnection m_portableDisconnectConn;
    int m_portableAncestors = 0;
    muzaiten::native::Json handleIpcCommand(const QString &command, const muzaiten::native::Json &args);
    muzaiten::native::Json dispatchIpcCommand(const QString &command, const muzaiten::native::Json &args,
                                              const QString &effectiveActor, quint64 effectiveCommandId);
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
    QHash<QString, QString> corePreferencesForTracks(const std::vector<Track> &tracks, int offset = 0, int end = -1) const;
    void publishIpcCoveringDelta(const QString &domain, const QStringList &changedKeys,
                                 const QString &actorId = {}, quint64 commandId = 0);
    void publishIpcMilestone(const QString &stage, quint64 commandId, const QString &actorId,
                             quint64 watermark, const QString &playInstanceId,
                             const QString &supersededBy = {}, quint64 supersededByCommandId = 0,
                             const QString &reportingSessionId = {},
                             const QString &errorCode = {}, const QString &errorMessage = {});
    qint64 ipcNowMs() const;
    // Build the scrobbler-backfill match index from the library DB (folded
    // artist+title and recording MBID -> track path).
    ScrobbleBackfill::LibraryIndex buildLibraryIndex() const;
    QStringList pathsForSongKeyOfTrack(const QString &trackPath) const;
    // Radio's reads over this core's own (runtime-thread) stores.
    RadioSources radioSources() const;
    // What a start preparation's worker opens for itself.
    RadioStorePaths radioStorePaths() const;
    // The library's content revision, compared against a preparation's snapshot.
    qint64 liveLibraryRevision() const;
    // A preparation whose snapshot the library has moved past is prepared
    // again, at most kRadioPreparationRetries times: during a scan the library
    // moves on every completion, and an unbounded retry would never start.
    // The last preparation installs even when outdated; each finish checks
    // what it queues at once (seeds, artist representative, opening picks)
    // against the live library, and the pool's picks are resolved live later.
    static constexpr int kRadioPreparationRetries = 1;
    static constexpr int kRadioArtistRestoreRevalidations = 2;
    bool radioPreparationOutdated(qint64 snapshotRevision, int attempt) const;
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
    bool startPoolRadio(const QString &kind, const TasteProfile *taste = nullptr, const QString &name = {},
                        RadioStartHooks hooks = {});
    void saveRadioSessionState();
    void clearRadioSessionState();
    // Resumes the saved session once its rebuild, prepared on a worker,
    // finishes; a start or Stop in the meantime wins and the rebuild is dropped.
    void maybeRestoreRadioSession();
    void prepareRestoredRadioSession(const RestoredRadioRequest &request, quint64 requestId,
                                     int attempt, int artistRevalidations = 0);
    void finishRestoredRadioSession(const RestoredRadioRequest &request, RestoredRadio restored);
    void reconcileRadioPendingState();
    // Maintains the ambient, anchorless radio provider used only by
    // ShuffleMode::Radio. Explicit Start Radio owns m_radioSession while
    // PlayerCore::radioActive() is true and takes precedence. The session is
    // prepared on a worker and replaces the previous one when it finishes,
    // unless a later sync, a mode change or an explicit session came first.
    void syncRadioShuffleSession();
    void prepareRadioShuffleSession(const std::string &currentPath, quint64 syncId, int attempt);
    void finishRadioShuffleSession(ShuffleRadioInputs inputs);

    // Generates up to `count` fresh picks from a snapshot of the rolling
    // context on a worker, resolves the chosen paths on the runtime thread, then
    // queues them via PlayerCore::injectTracks. Stale snapshots are discarded.
    void appendRadioBatch(int count, bool automatic = false);

    // Runs prepare(RadioSources) on a worker over RadioWorkerStores, then
    // finish(RadioPrepared<Result>) on the runtime thread.
    template <typename Result, typename Prepare, typename Finish>
    void prepareRadioOnWorker(Prepare prepare, Finish finish);
    void startRadioWork(std::function<void()> work, std::function<void()> finished);
    // Seeded starts are fenced by m_radioRequestId alone, as their queue is
    // already replaced; artist and pool starts also by m_radioStartPreparationId,
    // since they leave the current radio alone until they succeed.
    void prepareSeededRadioStart(const std::vector<std::string> &seedPaths, quint64 requestId, int attempt);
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
                                  quint64 requestId, quint64 preparationId, int attempt);
    void finishArtistRadioStart(const QString &artistName, ArtistRadioInputs inputs);
    void finishPoolRadioStart(const PoolRadioRequest &request, PoolRadioStart start);
    // Invalidates an artist or pool start still preparing. The overload with
    // `preparationId` cancels only if that exact preparation is still active.
    void cancelRadioStartPreparation();
    void cancelRadioStartPreparation(quint64 preparationId);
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
    std::unique_ptr<Database> m_operationalScrobbles;
    QHash<QString, QString> m_retainedScrobbles;
    QString m_scrobbleSettingsPath;
    std::unique_ptr<PlaylistDatabase>  m_playlistDb;
    std::unique_ptr<SettingsStore>     m_state;
    std::unique_ptr<FeatureStore>      m_features;
    std::unique_ptr<ListenHistoryStore> m_listenHistory;
    std::unique_ptr<muzaiten::native::LockFile> m_bridgeDeliveryLease;
    std::shared_ptr<const muzaiten::domain::HistoryPath> m_selectedHistory;
    ScrobbleDeliveryPath m_deliveryPath;
    std::unique_ptr<ScrobbleDeliveryStore> m_delivery;
    QString m_playingListenId, m_acceptedPlayingListenId;
    bool m_historyStorageFailed = false;
    unsigned m_pendingSelectedListens = 0;
    std::optional<std::uint64_t> m_startupListenFrontier;
    std::function<void()> m_selectedListensDrained;

    struct QueuedFlagBatch {
        QString flag;
        QVector<TrackFlagEdit> edits;
        std::function<void(QVector<TrackFlagEditResult>)> reply;
    };
    struct FlagBatchRun;
    std::deque<QueuedFlagBatch> m_queuedFlagBatches;
    QSet<QString> m_inFlightFlagKinds;
    std::size_t m_activeFlagSubmits = 0;
    std::function<void()> m_flagWritesDrained;
    void pumpFlagBatches();
    void submitFlagBatchChunk(std::shared_ptr<FlagBatchRun> run);
    void finishFlagBatchRun(const std::shared_ptr<FlagBatchRun> &run, bool ok);

    std::deque<muzaiten::domain::CatalogueItem> m_pendingRatingContextRecords;
    bool m_ratingContextInFlight = false;
    std::function<void()> m_ratingContextDrained;
    void pumpRatingContextRecords();

    struct LegacyIdentityReconcileRun;
    std::atomic<bool> m_legacyIdentityIdle{true};
    bool m_legacyIdentityReconciling = false;
    bool m_legacyIdentityReconcilePending = false;
    int m_libraryRootsUpdateDepth = 0;
    std::atomic<bool> m_libraryRootsUpdating{false};
    std::shared_ptr<std::atomic_bool> m_legacyIdentityCancel;
    std::optional<muzaiten::domain::DomainRequest> m_legacyIdentityRequest;
    std::jthread m_legacyIdentityWorker;
    std::function<void()> m_legacyIdentityDrained;
    void startLegacyIdentityReconciliation(int retriesLeft = 3);
    void submitLegacyIdentityReconciliationChunk(std::shared_ptr<LegacyIdentityReconcileRun> run);
    void finishLegacyIdentityReconciliation();

    StoreFile legacyHistoryFile() const;
    void initializeScrobbleDelivery();
    Database &scrobbleSettings() const;
    QString scrobbleApplicationSetting(const QString &key) const;
    void recoverScrobbleDelivery();
    void recoverSelectedSessionListens();
    void publishSelectedSessionListen(const QString &id, const muzaiten::domain::NativeListenAssociation &scope,
        bool recovering = false);
    void finishSelectedListen();
    QString backfillMeta(const QString &key) const;
    void setBackfillMeta(const QString &key, const QString &value);
    void publishBackfillPage(std::string account, ScrobbleBackfill::Observations rows, ScrobbleBackfill::PageReply reply);
    void recordSelectedListen(const Track &track, qint64 startedAt, const QStringList &owed,
        std::function<void()> accepted);
    void historyFailed(const QString &error);
    bool recordSelectedHistoryEvent(std::string kind, const muzaiten::native::Json &body);
    std::string resolveExtensionFlagRecording(const muzaiten::domain::CoreStore &core,
                                            const ServiceRoutingTable &routing,
                                            const TrackFlagEdit &edit) const;
    void armPlaybackFingerprintIfNeeded(const Track &track,
                                        const muzaiten::domain::CoreStore *openedCore = nullptr,
                                        std::string_view knownListingId = {});
    void admitPlaybackFingerprintEvidence(const QString &mediaUri, quint32 algorithm,
                                          quint64 durationMs, const QByteArray &rawFingerprint);
    void clearDynamicQueueContinuation();
    void maybeTopUpDynamicQueue(int currentIndex);
    void requestQueueContinuation(bool automatic);
    void requestLocalRecommendations(const Track &seed, quint64 request);
    void requestServiceRecommendations(const Track &seed, quint64 request);
    muzaiten::native::Json startServiceRadioQueue(const ExtensionCatalogue::Session &session, const Track &seed,
                                                  const ExtensionRadioPage &page, const QString &actor);
    void startRadioAutoplay();
    void endRadioAutoplay();
    bool automaticAdvanceAllowed() const;
    bool acceptQueueRequest(quint64 request) const;
    void finishQueueRequest(quint64 request);
    QStringList appendContinuation(QVector<Track> tracks, bool generated, int insertAt = -1);
    static muzaiten::native::Json catalogueObservation(const ExtensionCatalogue::Result &result);
    int intendedAppendRow() const;
    int appendIntendedTracks(const QVector<Track> &tracks, const QString &actor = {});
    void requestCataloguePage(quint64 request);
    void enrichExtensionTrackObservation(const Track &track);
    void syncExtensionPreferenceOnPlayback(const Track &track,
                                           const muzaiten::domain::CoreStore *openedCore = nullptr,
                                           std::string_view knownRecordingId = {});
    void updateExtensionArtwork(const QString &subjectUri, const QString &extensionId,
                                const QString &connectionId, ExtensionArtworkUpdate update);
    void loadExtensionMetadataCache();
    void saveExtensionMetadataCache(bool force = false);
    void pumpExtensionQueueBackfill();

    struct CachedExtensionTrackMeta {
        QString title;
        QString artist;
        QString album;
        QString date;
        qint64 durationMs = 0;
        int trackNumber = 0;
        int discNumber = 0;
        QString albumKey;
        QString artistKey;
        QString artworkRef;
        QString artworkSha256;
        int artworkWidth = 0;
        int artworkHeight = 0;
        bool artworkProvisional = false;
        bool artworkRefDead = false;
        QString listingId;
        QString recordingId;
        QString releaseId;
        qint64 updatedMs = 0;
    };
    struct CachedExtensionAlbumMeta {
        QString title;
        QString date;
        QString artworkRef;
        QString artworkSha256;
        int artworkWidth = 0;
        int artworkHeight = 0;
        bool artworkProvisional = false;
        bool artworkRefDead = false;
        QString listingId;
        QString recordingId;
        QString releaseId;
        qint64 updatedMs = 0;
    };
    struct PendingBackfillJob {
        QString extensionId;
        QString connectionId;
        QString service;
        QString albumKey;
        QString itemKey;
        QString trackPath;
        QString attemptKey;
    };

    struct DynamicQueueContinuation {
        quint64 continuationId = 0;
        QString extensionId;
        ExtensionConnectionRef connection;
        QString destination;
        QString search;
        QString kind;
        QString tail;
        QSet<QString> finiteOccurrences;
        QSet<QString> playNextDetours;
        std::optional<ExtensionCatalogue::Reference> detailRef;
        ExtensionCatalogue::SubjectKind detailKind = ExtensionCatalogue::SubjectKind::Playlist;
        ExtensionCatalogue::Cursor nextCursor;
        int limit = 50;
        int consecutiveEmptyPages = 0;
        bool retryManually = false;
        std::optional<ExtensionCatalogue::Result> bufferedPage;
        QString observedId;
        QString observedRevision;
        ExtensionCatalogue::Session observedSession;
    };
    void installDynamicQueueContinuation(DynamicQueueContinuation continuation);
    int lastFiniteOccurrenceIndex(const DynamicQueueContinuation &continuation) const;
    int finiteContinuationInsertIndex(const DynamicQueueContinuation &continuation) const;
    struct ServiceRadioContinuation {
        ExtensionCatalogue::Session session;
        QString id;
        QString cursor;
        QString tail;
        bool retryManually = false;
    };
    muzaiten::native::Json installServiceRadio(QVector<Track> tracks, QString seedPath,
                                               const ExtensionCatalogue::Session &session,
                                               std::optional<DynamicQueueContinuation> cursor,
                                               const QString &actor = {});
    struct AutoplayResolution {
        bool canGenerate = false;
        bool continueServiceRadio = false;
        bool continueGeneratedCatalogue = false;
        bool explicitStartRadio = false;
        int seedIndex = -1;
        QString origin;
        QString extensionId;
        QString sourceName;
        QString label;
        QString reason;
    };
    AutoplayResolution resolveQueueAutoplay() const;
    bool isGeneratedQueueRow(const Track &track) const;
    bool isEligibleLocalAutoplaySeed(const Track &track) const;
    QString extensionIdForTrack(const Track &track) const;
    QString extensionDisplayName(const QString &extensionId) const;
    QString extensionRecommendationLabel(const QString &extensionId) const;
    static std::optional<QString> normalizeAutoplaySourcePreference(const QString &raw);
    struct QueueRequest {
        quint64 id;
        quint64 revision;
        QString tail;
        QString seedOccurrenceId;
        QString path;
        bool automatic;
        quint64 intent;
        QString preference;
        QString origin;
        bool catalogueContinuation = false;
        quint64 continuationId = 0;
        quint64 transportIntent = 0;
    };
    std::optional<ServiceRadioContinuation> m_serviceRadio;
    std::optional<QueueRequest> m_queueRequest;
    quint64 m_queueRequestSerial = 0;
    quint64 m_dynamicQueueContinuationSerial = 0;
    quint64 m_playbackIntent = 0;
    quint64 m_transportIntent = 0;
    bool m_appendingContinuation = false;
    QString m_exhaustedTail;
    QString m_exhaustedSeed;
    QString m_exhaustedOrigin;
    std::optional<bool> m_radioAutoplay;
    ExtensionHost::CatalogueOwner m_dynamicQueueOwner;
    ExtensionHost::CatalogueOwner m_extensionBackfillOwner;
    QString m_armedFingerprintUri;
    std::optional<Track> m_armedFingerprintTrack;
    std::optional<DynamicQueueContinuation> m_dynamicQueueContinuation;
    bool m_settingDynamicQueue = false;
    bool m_queueAutoplay = false;
    QString m_queueAutoplaySourcePref = QStringLiteral("auto");
    QSet<QString> m_enrichedExtensionObservationKeys;
    QHash<QString, QString> m_syncedServiceFeedback;
    QSet<QString> m_extensionsWithoutDislike;
    QHash<QString, CachedExtensionTrackMeta> m_extensionTrackMetaCache;
    QHash<QString, CachedExtensionAlbumMeta> m_extensionAlbumMetaCache;
    bool m_extensionMetaCacheDirty = false;
    qint64 m_extensionMetaLastSavedMs = 0;
    QSet<QString> m_extensionBackfillAttempted;
    QSet<QString> m_extensionBackfillInFlightKeys;
    QHash<QString, int> m_extensionBackfillFailCounts;
    bool m_extensionBackfillInFlight = false;
    bool m_extensionBackfillScheduled = false;
    int m_extensionBackfillRequestsThisRev = 0;
    quint64 m_extensionBackfillQueueRev = 0;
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
        quint64 sessionRevision = 0;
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
    QHash<QString, ScrobblePermit> m_scrobbleUploadPermits;
    QSet<QString> m_removingScrobblers;
    ScrobbleDestinationSet m_configuredScrobblers;
    QPair<QString, QString> m_lastFmAppCredentials;
    bool m_scrobbleUploadsAllowed = false;
    bool m_scrobbleVaultUnlocked = false;
    bool m_backfillCredentialPending = false;
    bool m_backfillResumePending = false;
    quint64 m_backfillRequest = 0;
    quint64 m_lastFmAuthAttempt = 0;
    ScrobblePermit m_lastFmAuthPermit;
    ExtensionSecretBackend m_lastFmAuthBackend = ExtensionSecretBackend::Keyring;
    HistoryWriter *m_historyWriter = nullptr;
    struct ActiveScanSnapshot {
        bool hasProgress = false;
        qint64 enumerated = 0;
        qint64 total = 0;
        qint64 processed = 0;
        qint64 remaining = 0;
        QString phase;
        bool background = false;
    };
    ActiveScanSnapshot m_activeScanState;
    qint64 m_fillSessionInitialPending = 0;
    bool m_analysisRunning = false;
    bool m_shutdownStarted = false;
    PlaybackProfile m_activePlaybackProfile;
    QString m_playbackProfileSaveError;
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
    QString           m_ipcStateDir;
    std::atomic<bool> m_startupComplete{false};
    QVector<std::function<void(const muzaiten::native::Json &)>> m_pendingShutdownReplies;
    bool              m_ipcWired = false;
    QString           m_ipcStoreGeneration;
    quint64           m_ipcIncarnation = 1;
    std::function<qint64()> m_ipcClock;
    qint64            m_ipcDedupWindowMs = 60000;
    int               m_ipcDedupMaxEntries = 256;
    int               m_ipcDedupMaxActors = 128;
    qsizetype         m_ipcDedupMaxTotalBytes = 2 * 1024 * 1024;
    qsizetype         m_ipcDedupTotalBytes = 0;
    quint64           m_ipcEffectWatermark = 0;
    bool              m_inIpcCommand = false;
    bool              m_inCurrentTrackChanged = false;
    quint64           m_ipcActiveCommandId = 0;
    QString           m_ipcActiveActorId;
    QString           m_ipcMintedPlayInstanceId;
    std::function<muzaiten::native::Json(muzaiten::native::Json)> m_ipcDeferredFinalizer;
    struct IpcDedupGlobalRef {
        QString dedupKey;
        quint64 commandId = 0;
        qint64 recordedAtMs = 0;
    };
    struct IpcDedupEntry {
        quint64 commandId = 0;
        QByteArray payloadHash;
        qint64 recordedAtMs = 0;
        qsizetype estimatedBytes = 0;
        muzaiten::native::Json reply = muzaiten::native::Json::object();
        std::list<IpcDedupGlobalRef>::iterator globalIt;
    };
    struct IpcActorDedupWindow {
        quint64 evictedFloorId = 0;
        qint64 lastAccessMs = 0;
        qsizetype totalBytes = 0;
        std::list<QString>::iterator lruIt;
        QHash<quint64, IpcDedupEntry> entries;
        std::deque<quint64> order;
    };
    void sweepExpiredIpcDedupEntries(qint64 nowMs);
    void evictIpcDedupEntry(const QString &dedupKey, quint64 commandId, bool updateFloor);
    void evictOldestIpcDedupActor();
    void enforceIpcDedupBounds(qsizetype incomingBytes);
    struct IpcTrackedPlayInstance {
        quint64 commandId = 0;
        QString actorId;
        QString playInstanceId;
        bool durableEmitted = false;
        bool terminalEmitted = false;
    };
    struct IpcDeferredMilestone {
        QString stage;
        quint64 commandId = 0;
        QString actorId;
        QString playInstanceId;
        QString supersededBy;
        quint64 supersededByCommandId = 0;
        QString reportingSessionId;
        QString errorCode;
        QString errorMessage;
    };
    QHash<QString, IpcActorDedupWindow> m_ipcDedupWindows;
    std::list<QString> m_ipcDedupActorLru;
    std::list<IpcDedupGlobalRef> m_ipcDedupGlobalEntries;
    QHash<QString, IpcTrackedPlayInstance> m_ipcTrackedPlayInstances;
    QVector<IpcDeferredMilestone> m_ipcDeferredMilestones;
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
    QString           m_injectedOccurrence;
    // Set before Previous or a direct queue-row jump. The next track start
    // finalizes the outgoing spin as navigation rather than rejection.
    bool              m_nextTransitionIsNavigation = false;
    QString           m_currentPlayingSource;
    // Paths this radio session has handed out (batch appends + JIT provider
    // picks alike), for telemetry (source "radio") and for the explicit queue
    // refresh action to find unplayed radio rows. User queue removals prune paths from
    // this set too so later playback attribution stays aligned with the queue.
    // Cleared on startRadio/stopRadio.
    QSet<QString>     m_radioPickPaths;
    // Paths that have become current in this app session. Queue-removal
    // telemetry uses path-level granularity: if the same path was heard once,
    // later duplicate rows are not counted as unheard.
    QSet<QString>     m_queueHeardPaths;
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
    quint64           m_radioRequestId = 0;
    quint64           m_radioStartPreparationId = 0;
    std::unordered_map<quint64, int> m_activeDeferredRadioDeadlines;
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
    quint64           m_radioSessionRevision = 0;
    quint64           m_radioQueueRevision = 0;
    // "Adventurous" boost state -- see setRadioAdventurous's doc comment.
    bool              m_radioAdventurous = false;
    bool              m_radioShuffleSessionActive = false;
    // Bumped by every Radio shuffle sync, so only the latest preparation installs.
    quint64           m_radioShuffleSyncId = 0;
    // Restoring playback modes happens before restoring the saved queue. Keep
    // the initial anchorless pool usable, then rebuild it once the silent queue
    // presentation supplies the current library track.
    bool              m_radioShuffleAwaitingInitialTrack = false;
    bool              m_radioRestoreDone = false;
    QString           m_radioSessionKind;
    QStringList       m_radioSessionSeedPaths;
    QString           m_radioSessionSeedPath;
    QString           m_radioSessionAnchorMode = QStringLiteral("pinned");
    QString           m_radioSessionArtistName;
    int               m_radioSessionExploration = 30;
    TrackScorer::Weights m_radioSessionWeights;
    TrackScorer::RadioSessionDecay m_radioSessionDecay = TrackScorer::defaultSessionDecay();
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_nativeConns;
    std::vector<muzaiten::native::ScopedConnection> m_mprisConns;
};
