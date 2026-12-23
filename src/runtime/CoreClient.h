#pragma once

#include "app/AppCore.h"
#include "core/ScanRoot.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "runtime/CoreCommands.h"
#include "runtime/ScanService.h"
#include "runtime/ImportService.h"
#include "runtime/RatingSyncService.h"
#include "runtime/AnalysisService.h"

#include "runtime/RuntimeHost.h"
#include "extensions/CatalogueObservation.h"
#include "native/EventLoop.h"
#include "native/Signal.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

class AppCore;
class CoreClient;
class LibraryWriter;
class RuntimeHost;

class BackendClient final {
public:
    explicit BackendClient(CoreClient &client);
    PlaybackBackend::State state() const;
    bool hasSource() const;
    std::int64_t position() const;
    std::int64_t duration() const;
    OutputStatus outputStatus() const;
    PlaybackBackend::DsdSupport dsdSupport() const;
    bool supportsSharedEndpoint() const;
    void pause();
    void resume();
    void stop();
    void seek(std::int64_t positionMs);
    void setVolume(double volume);
    void setProfile(const PlaybackProfile &profile);
    Async::RequestId sharedEndpoints(const std::string &sink, muzaiten::native::AliveToken context,
                                    std::function<void(Async::Result<std::vector<OutputEndpoint>>)> done);

    muzaiten::native::Signal<PlaybackBackend::State> stateChanged;
    muzaiten::native::Signal<std::int64_t> positionChanged;
    muzaiten::native::Signal<std::int64_t> durationChanged;
    muzaiten::native::Signal<std::string> errorOccurred;
    muzaiten::native::Signal<std::string> technicalInfoChanged;
    muzaiten::native::Signal<> outputStatusChanged;

private:
    friend class CoreClient;
    CoreClient &m_client;
};

class PlayerClient final {
public:
    explicit PlayerClient(CoreClient &client);
    BackendClient *backend() const;
    const std::vector<Track> &queue() const;
    int queueIndex() const;
    int playNextInsertIndex() const;
    std::string currentOccurrenceId() const;
    std::string playNextBoundaryOccurrenceId() const;
    muzaiten::PlayInstanceId playInstanceId() const;
    muzaiten::PlayInstanceState playInstanceState() const;
    muzaiten::TimebaseSnapshot timebase() const;
    std::optional<muzaiten::RuntimePrompt> activePrompt() const;
    Async::Revision playlistRevision() const;
    Async::Revision playlistDiffRevision() const;
    const Track &currentTrack() const;
    double volume() const;
    RepeatMode repeatMode() const;
    ShuffleMode shuffleMode() const;
    int libraryShufflePercent() const;
    int radioShufflePercent() const;
    bool radioActive() const;
    PlayerCore::StopAfterStatus stopAfterStatus() const;
    std::optional<PlayerCore::DsdTakeoverRequest> pendingDsdTakeoverRequest() const;
    RowRef rowRef(int row) const;
    void playAt(int index, bool notifyScrobbler = true, bool startPaused = false,
                bool explicitJump = false, bool userInitiated = true);
    Async::RequestId playAt(RowRef row, bool notifyScrobbler = true, bool startPaused = false,
                            bool explicitJump = false, bool userInitiated = true);
    Async::RequestId playOccurrence(const std::string &occurrenceId, bool notifyScrobbler = true,
                                    bool startPaused = false, bool explicitJump = false,
                                    bool userInitiated = true);
    void next(); void previous(); void togglePlayPause(); void play(); void stop();
    Async::RequestId pauseInstance(const std::string &playInstanceId, bool global = false);
    Async::RequestId nextFromInstance(const std::string &playInstanceId, bool global = false);
    Async::RequestId seekInstance(std::int64_t positionMs, const std::string &playInstanceId, bool global = false);
    Async::RequestId resolveDsdTakeoverPrompt(std::uint64_t requestId, bool accepted);
    void seekRelative(std::int64_t offsetMs); void setVolume(double volume);
    void setRepeatMode(RepeatMode mode); void setShuffleMode(ShuffleMode mode);
    void setLibraryShufflePercent(int percent); void setRadioShufflePercent(int percent);
    void setRadioActive(bool active);
    void appendAndPlay(const Track &track); void playTracksNext(const std::vector<Track> &tracks);
    void appendTracks(const std::vector<Track> &tracks); void injectTracks(const std::vector<Track> &tracks);
    void insertTracksAt(int destinationRow, const std::vector<Track> &tracks);
    void moveRows(const std::vector<int> &rows, int destinationRow);
    Async::RequestId moveOccurrences(const std::vector<std::string> &occurrenceIds, const std::string &afterOccurrenceId,
                                     bool beforeStart = false);
    void removeRows(const std::vector<int> &rows);
    Async::RequestId removeOccurrences(const std::vector<std::string> &occurrenceIds);
    Async::RequestId refreshRadioPicksBelow(const std::string &occurrenceId);
    void deduplicateQueue();
    Async::RequestId undoQueueEdit(PlayerCore::UndoPolicy policy = PlayerCore::UndoPolicy::PreserveActiveAround);
    Async::RequestId redoQueueEdit(PlayerCore::UndoPolicy policy = PlayerCore::UndoPolicy::PreserveActiveAround);
    bool canUndoQueueEdit() const;
    bool canRedoQueueEdit() const;
    void clearKeepingCurrent(); void clearAll(); void collapsePlayNext();
    void patchTracksFromMetadata(const std::vector<Track> &tracks);
    void markTracksMissing(const std::vector<std::string> &paths);
    void updateTrackRating(const std::string &path, int rating, bool hasUserRating, const std::string &recordingSubject = {},
                           const std::optional<ExtensionTrackOwnerKey> &ownerKey = std::nullopt);
    void applyRatingSync(const std::string &path, int rating);
    void resetQueue(const std::vector<Track> &tracks, int index = -1, int boundary = -1);
    Async::RequestId replaceQueueAbsolute(const std::vector<Track> &tracks, int index = -1, int boundary = -1);
    Async::RequestId replaceQueueDerived(const std::vector<Track> &tracks,
                                         Async::Revision expectedQueueRevision,
                                         std::optional<Async::Revision> expectedPlaylistRevision = std::nullopt,
                                         int index = -1, int boundary = -1);
    Async::RequestId applyPlaylistDiff(const std::vector<Track> &tracks,
                                       Async::Revision expectedQueueRevision,
                                       Async::Revision expectedPlaylistRevision,
                                       const std::string &revisionLabel = {});
    Async::RequestId restorePlaylistRevision(const std::vector<Track> &tracks,
                                             Async::Revision expectedPlaylistRevision,
                                             const std::string &revisionLabel = {});
    void replaceAndPlay(const std::vector<Track> &tracks, int index = 0,
                        bool notifyScrobbler = true, bool startPaused = false,
                        bool explicitJump = false, bool userInitiated = true);
    void presentTrack(const Track &track); void prepareNext();
    void armStopAfterMinutes(int minutes); void armStopAfterDuration(std::chrono::milliseconds duration);
    void armStopAfterCompletions(int count); void cancelStopAfter();
    void resolveDsdTakeover(bool accepted); void setPendingDsdResumePosition(std::int64_t positionMs);

    muzaiten::native::Signal<> queueChanged;
    muzaiten::native::Signal<> queueReset;
    muzaiten::native::Signal<std::vector<int>> queueTracksChanged;
    muzaiten::native::Signal<int, bool> currentIndexChanged;
    muzaiten::native::Signal<> playNextRangeChanged;
    muzaiten::native::Signal<Track, bool> currentTrackChanged;
    muzaiten::native::Signal<Track> currentTrackUpdated;
    muzaiten::native::Signal<> playbackCleared;
    muzaiten::native::Signal<double> volumeChanged;
    muzaiten::native::Signal<RepeatMode> repeatModeChanged;
    muzaiten::native::Signal<ShuffleMode> shuffleModeChanged;
    muzaiten::native::Signal<int> libraryShufflePercentChanged;
    muzaiten::native::Signal<int> radioShufflePercentChanged;
    muzaiten::native::Signal<bool> radioActiveChanged;
    muzaiten::native::Signal<> stopAfterChanged;
    muzaiten::native::Signal<> stopAfterTriggered;
    muzaiten::native::Signal<Track> trackUnresolvable;
    muzaiten::native::Signal<Track, std::string, std::string> trackStartSkipped;
    muzaiten::native::Signal<Track, std::string> dsdTakeoverRequested;

private:
    friend class CoreClient;
    CoreClient &m_client;
};

class CoreClient final {
public:
    explicit CoreClient(RuntimeHost &host);
    CoreClient(RuntimeHost &host, std::string actorId);
    ~CoreClient();

    CoreClient(const CoreClient &) = delete;
    CoreClient &operator=(const CoreClient &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    std::string actorId() const { return m_actorId; }
    void setActorId(std::string actorId) { m_actorId = std::move(actorId); }
    muzaiten::ClientAccessTier accessTier() const { return m_accessTier; }
    void setAccessTier(muzaiten::ClientAccessTier tier) { m_accessTier = tier; }
    bool isStateSubscribed() const { return m_stateSubscribed; }
    void setStateSubscribed(bool subscribed) { m_stateSubscribed = subscribed; }
    void setAutoStampGeneration(bool enabled) { m_autoStampGeneration = enabled; }
    PlayerClient *player() const { return m_player.get(); }
    BackendClient *backend() const { return m_backend.get(); }
    const muzaiten::native::Json &queueSnapshots() const { return m_queueSnapshots; }
    bool queueSnapshotsLoaded() const { return m_queueSnapshotsLoaded; }
    void requestQueueSnapshots();
    const PlayerSnapshot &snapshot() const { return m_snapshot; }
    const RuntimeEnvironment &environment() const { return m_environment; }
    std::shared_ptr<const ServiceRoutingTable> serviceRouting() const
    {
        return m_serviceRouting ? m_serviceRouting : ServiceRoutingTable::empty();
    }
    bool isReady() const { return m_ready; }
    bool radioLoading() const { return m_snapshot.radioLoading; }
    bool dynamicQueueHasMore() const { return m_snapshot.dynamicQueueHasMore; }
    bool dynamicQueueLoading() const { return m_snapshot.dynamicQueueLoading; }
    bool dynamicQueueIsGenerated() const { return m_snapshot.dynamicQueueIsGenerated; }
    bool queueAutoplay() const { return m_snapshot.queueAutoplay; }
    PlaybackProfile activePlaybackProfile() const { return m_snapshot.playbackProfile; }
    enum class LastFmApplicationFallback {
        None,
        RetainedProfile,
        Environment,
        BuiltInDefault,
    };
    ScrobbleDestinationSet scrobbleDestinations() const;
    std::string scrobbleApplicationSetting(const std::string &key) const;
    std::string retainedLastFmApplicationSetting(const std::string &key) const;
    LastFmApplicationFallback lastFmApplicationFallback(const std::string &key) const;
    std::pair<std::string, std::string> lastFmApplicationCredentials() const;
    void removeScrobbleDestination(const std::string &id, LibraryWriter &writer);
    const std::unordered_map<std::string, ScrobbleRemovalStatus> &scrobbleRemovals() const { return m_scrobbleRemovals; }
    AppCore::BackfillStatus backfillStatus() const { return m_snapshot.backfill; }
    bool scrobbleOffline() const { return m_snapshot.scrobbleOffline; }
    CommandAdmission submit(CoreCommand command);
    Async::RequestId post(CoreCommand command);
    Async::RequestId query(muzaiten::native::AliveToken context, std::function<muzaiten::native::Json(AppCore &)> work,
                           std::function<void(Async::Result<muzaiten::native::Json>)> done);
    template <typename Work, typename Done>
    Async::RequestId queryValue(muzaiten::native::AliveToken context, Work work, Done done)
    {
        using T = std::invoke_result_t<Work, AppCore &>;
        static_assert(!std::is_void_v<T> && !std::is_reference_v<T> && !std::is_pointer_v<T>);
        auto value = std::make_shared<std::optional<T>>();
        return query(std::move(context),
            [value, work = std::move(work)](AppCore &core) mutable {
                value->emplace(std::invoke(work, core));
                return muzaiten::native::Json::object();
            },
            [value, done = std::move(done)](Async::Result<muzaiten::native::Json> result) mutable {
                Async::Result<T> typed;
                typed.request = result.request;
                typed.revision = result.revision;
                typed.status = result.status;
                typed.error = std::move(result.error);
                if (result.ok()) typed.value = std::move(*value);
                std::invoke(done, std::move(typed));
            });
    }
    // Work runs on the runtime and captures owned arguments only. Completion
    // runs on the client loop and is dropped when context expires.
    Async::RequestId post(std::function<void(AppCore &)> work);
    Async::RequestId barrier(muzaiten::native::AliveToken context, std::function<void()> done);
    void importPortable(muzaiten::native::AliveToken context, muzaiten::domain::ImportPortable command,
        std::function<void(muzaiten::native::Json)> done);
    void matchPortable(muzaiten::native::AliveToken context, muzaiten::domain::PortableMatch match,
        std::function<void(muzaiten::native::Json)> done);
    void exportPortable(muzaiten::native::AliveToken context, muzaiten::domain::ExportPortable command,
        std::function<void(muzaiten::native::Json)> done);
    void editGenreSettings(muzaiten::native::AliveToken context, muzaiten::domain::GenreSettingsEdit edit,
        std::function<void(std::string)> done);
    void editContentGroupPin(muzaiten::native::AliveToken context, std::int64_t groupId, const std::string &path,
        std::function<void(Async::Result<bool>)> done);
    void submitPlaylist(muzaiten::native::AliveToken context, muzaiten::domain::PlaylistCommand command,
        std::function<void(std::string, std::vector<std::string>, std::string)> done);
    void readPair(
        muzaiten::native::AliveToken context,
        std::function<muzaiten::domain::CoreResult<void>(const muzaiten::domain::PairedRead &,
                                                         const std::function<bool()> &)> scan,
        std::function<void(Async::Result<muzaiten::domain::PairedCut>)> done);
    void admitLocalFiles(muzaiten::native::AliveToken context, std::vector<std::string> paths,
        std::function<void(AppCore::LocalFileAdmissionResult)> done,
        std::shared_ptr<const std::atomic_bool> cancelled = {});
    void admitExtensionTracks(muzaiten::native::AliveToken context, std::vector<Track> tracks,
        std::function<void(AppCore::LocalFileAdmissionResult)> done,
        std::shared_ptr<const std::atomic_bool> cancelled = {});
    void beginLibraryRootsUpdate(muzaiten::native::AliveToken context, std::function<void(bool)> done);
    void endLibraryRootsUpdate(std::optional<std::vector<ScanRoot>> updated = std::nullopt);
    void updateLibraryRoots(LibraryWriter &writer, std::vector<ScanRoot> existing, std::vector<ScanRoot> updated,
        bool fenceCore, muzaiten::native::AliveToken uiContext, std::function<void(Async::Result<bool>)> uiDone = {});
    void openCatalogue(std::string route, std::uint64_t serial, std::string extension, std::string destination);
    void queryCatalogue(std::string route, std::uint64_t serial, ExtensionCatalogue::Query query,
                        const std::string &accountPin = {});
    void admitCatalogue(muzaiten::native::AliveToken requester, ExtensionCatalogue::AdmissionRequest request,
                        ExtensionCatalogue::AdmissionReply reply);
    void requestCatalogueArtwork(ExtensionArtwork::RouteRequest request);
    void requestPlaybackArtwork(std::string handle, std::optional<ExtensionArtwork::CachedRendition> cached);
    void closeCatalogueDetail(std::string route);
    void closeCatalogue(std::string route);
    void submitDirectCatalogueAction(muzaiten::native::AliveToken context, ExtensionCatalogue::DirectActionSelection selection,
                                     std::function<void(muzaiten::native::Json)> reply);
    void approveExtensionUpdate(muzaiten::native::AliveToken context, std::string id, std::vector<std::string> optionalGrants,
                                std::function<void(bool, std::string)> done);
    void listExtensionAccounts(muzaiten::native::AliveToken context, std::string id,
                               std::function<void(Async::Result<std::vector<ExtensionAccountEntry>>)> done);
    void switchExtensionAccount(muzaiten::native::AliveToken context, std::string id, std::string accountId, std::string label, std::string handle,
                                std::function<void(Async::Result<muzaiten::native::Json>)> done);
    void showWindow(); void releaseWindow(); void quit();

    muzaiten::native::Signal<std::string> scrobbleCredentialsChanged;
    muzaiten::native::Signal<std::string, ScrobbleRemovalStatus> scrobbleRemovalChanged;
    muzaiten::native::Signal<std::string> lastFmAuthenticationUrlReady;
    muzaiten::native::Signal<std::string> lastFmAuthenticationSucceeded;
    muzaiten::native::Signal<std::string> lastFmAuthenticationFailed;
    muzaiten::native::Signal<std::string, std::uint64_t, ScrobbleTestResult> scrobbleTokenValidated;
    muzaiten::native::Signal<std::string, int, int, int> scrobbleBacklogProcessed;
    muzaiten::native::Signal<std::string, std::string> scrobbleSubmissionFailed;
    muzaiten::native::Signal<std::string, std::string> scrobbleDestinationDisabled;
    muzaiten::native::Signal<ScanProgress> scanProgress;
    muzaiten::native::Signal<ScanOutcome> scanFinished;
    muzaiten::native::Signal<> localCatalogueChanged;
    muzaiten::native::Signal<> recoveryFolderChanged;
    muzaiten::native::Signal<bool> scanBusyChanged;
    muzaiten::native::Signal<> libraryChanged;
    muzaiten::native::Signal<> playlistsChanged;
    muzaiten::native::Signal<> queueSnapshotsChanged;
    muzaiten::native::Signal<std::vector<Track>> tracksCommitted;
    muzaiten::native::Signal<std::vector<std::string>> tracksMarkedMissing;
    muzaiten::native::Signal<int, int> importMpdProgress;
    muzaiten::native::Signal<int, std::string, bool> importMpdFinished;
    muzaiten::native::Signal<std::vector<Playlist>> importPlaylistsCreated;
    muzaiten::native::Signal<std::int64_t, std::vector<PlaylistItem>> importPlaylistItemsAppended;
    muzaiten::native::Signal<std::int64_t> importPlaylistFinished;
    muzaiten::native::Signal<bool, const std::string &> importDropFinished;
    muzaiten::native::Signal<std::string, int, bool> ratingChanged;
    muzaiten::native::Signal<> ratingQueueChanged;
    muzaiten::native::Signal<int, int> ratingProgress;
    muzaiten::native::Signal<RatingTagSyncSummary, std::string> ratingFinished;
    muzaiten::native::Signal<> albumRatingChanged;
    muzaiten::native::Signal<> coreRatingsChanged;
    muzaiten::native::Signal<AnalysisStatus> analysisStatusChanged;
    muzaiten::native::Signal<muzaiten::native::Json, std::string, bool> analysisFinished;
    muzaiten::native::Signal<std::uint64_t, muzaiten::native::Json, std::string> semanticStatusFinished;
    muzaiten::native::Signal<muzaiten::native::Json> semanticModelProgress;
    muzaiten::native::Signal<std::string> semanticModelFinished;
    muzaiten::native::Signal<> backfillStatusChanged;
    muzaiten::native::Signal<> featureIndexMaintenanceFinished;
    muzaiten::native::Signal<> ready;
    muzaiten::native::Signal<RuntimeEnvironment> environmentReady;
    muzaiten::native::Signal<> extensionsChanged;
    muzaiten::native::Signal<> servicesChanged;
    muzaiten::native::Signal<std::shared_ptr<const ServiceRoutingTable>> serviceRoutingChanged;
    muzaiten::native::Signal<ExtensionCatalogue::Update> catalogueUpdated;
    muzaiten::native::Signal<ExtensionArtwork::RouteImage> catalogueArtworkUpdated;
    muzaiten::native::Signal<ExtensionArtwork::PlaybackImage> playbackArtworkReady;
    muzaiten::native::Signal<> playbackArtworkChanged;
    muzaiten::native::Signal<PlayerSnapshot> snapshotChanged;
    muzaiten::native::Signal<CommandReply> commandFinished;
    muzaiten::native::Signal<CommandMilestone> commandMilestone;
    muzaiten::native::Signal<> playbackIntentChanged;
    muzaiten::native::Signal<std::string, int> notice;
    muzaiten::native::Signal<bool> radioLoadingChanged;
    muzaiten::native::Signal<bool, bool> dynamicQueueStateChanged;
    muzaiten::native::Signal<bool> queueAutoplayChanged;
    muzaiten::native::Signal<> showWindowRequested;
    muzaiten::native::Signal<std::uint64_t> releaseWindowRequested;
    muzaiten::native::Signal<> quitRequested;

private:
    bool hasHost() const noexcept { return m_host != nullptr && m_hostAlive.alive(); }
    void sendCatalogue(std::string route, std::uint64_t serial, std::function<void(ExtensionHost &)> work);
    void acceptSnapshot(PlayerSnapshot snapshot);
    void acceptScrobbleRemoval(const std::string &id, ScrobbleRemovalStatus status);

    muzaiten::native::EventLoop *m_loop = nullptr;
    RuntimeHost *m_host = nullptr;
    muzaiten::native::AliveToken m_hostAlive;
    std::string m_actorId;
    muzaiten::ClientAccessTier m_accessTier = muzaiten::ClientAccessTier::Interactive;
    bool m_stateSubscribed = true;
    bool m_autoStampGeneration = true;
    std::unique_ptr<PlayerClient> m_player;
    std::unique_ptr<BackendClient> m_backend;
    PlayerSnapshot m_snapshot;
    muzaiten::native::Json m_queueSnapshots = muzaiten::native::Json::object();
    bool m_queueSnapshotsLoaded = false;
    bool m_queueSnapshotsRequested = false;
    bool m_queueSnapshotsRequestPending = false;
    std::unordered_map<std::string, ScrobbleRemovalStatus> m_scrobbleRemovals;
    RuntimeEnvironment m_environment;
    std::shared_ptr<const ServiceRoutingTable> m_serviceRouting = ServiceRoutingTable::empty();
    Async::RequestId m_nextRequest = 0;
    bool m_ready = false;
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_hostConns;
};
