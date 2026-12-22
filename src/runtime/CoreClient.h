#pragma once

#include "core/ScanRoot.h"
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
#include <functional>
#include <memory>
#include <type_traits>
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
    qint64 position() const;
    qint64 duration() const;
    OutputStatus outputStatus() const;
    PlaybackBackend::DsdSupport dsdSupport() const;
    bool supportsSharedEndpoint() const;
    void pause();
    void resume();
    void stop();
    void seek(qint64 positionMs);
    void setVolume(double volume);
    void setProfile(const PlaybackProfile &profile);
    Async::RequestId sharedEndpoints(const QString &sink, muzaiten::native::AliveToken context,
                                    std::function<void(Async::Result<QVector<OutputEndpoint>>)> done);

    muzaiten::native::Signal<PlaybackBackend::State> stateChanged;
    muzaiten::native::Signal<qint64> positionChanged;
    muzaiten::native::Signal<qint64> durationChanged;
    muzaiten::native::Signal<QString> errorOccurred;
    muzaiten::native::Signal<QString> technicalInfoChanged;
    muzaiten::native::Signal<> outputStatusChanged;

private:
    friend class CoreClient;
    CoreClient &m_client;
};

class PlayerClient final {
public:
    explicit PlayerClient(CoreClient &client);
    BackendClient *backend() const;
    const QVector<Track> &queue() const;
    int queueIndex() const;
    int playNextInsertIndex() const;
    QString currentOccurrenceId() const;
    QString playNextBoundaryOccurrenceId() const;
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
    Async::RequestId playOccurrence(const QString &occurrenceId, bool notifyScrobbler = true,
                                    bool startPaused = false, bool explicitJump = false,
                                    bool userInitiated = true);
    void next(); void previous(); void togglePlayPause(); void play(); void stop();
    Async::RequestId pauseInstance(const QString &playInstanceId, bool global = false);
    Async::RequestId nextFromInstance(const QString &playInstanceId, bool global = false);
    Async::RequestId seekInstance(qint64 positionMs, const QString &playInstanceId, bool global = false);
    Async::RequestId resolveDsdTakeoverPrompt(quint64 requestId, bool accepted);
    void seekRelative(qint64 offsetMs); void setVolume(double volume);
    void setRepeatMode(RepeatMode mode); void setShuffleMode(ShuffleMode mode);
    void setLibraryShufflePercent(int percent); void setRadioShufflePercent(int percent);
    void setRadioActive(bool active);
    void appendAndPlay(const Track &track); void playTracksNext(const QVector<Track> &tracks);
    void appendTracks(const QVector<Track> &tracks); void injectTracks(const QVector<Track> &tracks);
    void insertTracksAt(int destinationRow, const QVector<Track> &tracks);
    void moveRows(const QVector<int> &rows, int destinationRow);
    Async::RequestId moveOccurrences(const QStringList &occurrenceIds, const QString &afterOccurrenceId,
                                     bool beforeStart = false);
    void removeRows(const QVector<int> &rows);
    Async::RequestId removeOccurrences(const QStringList &occurrenceIds);
    Async::RequestId refreshRadioPicksBelow(const QString &occurrenceId);
    void deduplicateQueue();
    Async::RequestId undoQueueEdit(PlayerCore::UndoPolicy policy = PlayerCore::UndoPolicy::PreserveActiveAround);
    Async::RequestId redoQueueEdit(PlayerCore::UndoPolicy policy = PlayerCore::UndoPolicy::PreserveActiveAround);
    bool canUndoQueueEdit() const;
    bool canRedoQueueEdit() const;
    void clearKeepingCurrent(); void clearAll(); void collapsePlayNext();
    void patchTracksFromMetadata(const QVector<Track> &tracks);
    void markTracksMissing(const QStringList &paths);
    void updateTrackRating(const QString &path, int rating, bool hasUserRating, const QString &recordingSubject = {},
                           const std::optional<ExtensionTrackOwnerKey> &ownerKey = std::nullopt);
    void applyRatingSync(const QString &path, int rating);
    void resetQueue(const QVector<Track> &tracks, int index = -1, int boundary = -1);
    Async::RequestId replaceQueueAbsolute(const QVector<Track> &tracks, int index = -1, int boundary = -1);
    Async::RequestId replaceQueueDerived(const QVector<Track> &tracks,
                                         Async::Revision expectedQueueRevision,
                                         std::optional<Async::Revision> expectedPlaylistRevision = std::nullopt,
                                         int index = -1, int boundary = -1);
    Async::RequestId applyPlaylistDiff(const QVector<Track> &tracks,
                                       Async::Revision expectedQueueRevision,
                                       Async::Revision expectedPlaylistRevision,
                                       const QString &revisionLabel = {});
    Async::RequestId restorePlaylistRevision(const QVector<Track> &tracks,
                                             Async::Revision expectedPlaylistRevision,
                                             const QString &revisionLabel = {});
    void replaceAndPlay(const QVector<Track> &tracks, int index = 0,
                        bool notifyScrobbler = true, bool startPaused = false,
                        bool explicitJump = false, bool userInitiated = true);
    void presentTrack(const Track &track); void prepareNext();
    void armStopAfterMinutes(int minutes); void armStopAfterDuration(std::chrono::milliseconds duration);
    void armStopAfterCompletions(int count); void cancelStopAfter();
    void resolveDsdTakeover(bool accepted); void setPendingDsdResumePosition(qint64 positionMs);

    muzaiten::native::Signal<> queueChanged;
    muzaiten::native::Signal<> queueReset;
    muzaiten::native::Signal<QVector<int>> queueTracksChanged;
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
    muzaiten::native::Signal<Track, QString, QString> trackStartSkipped;
    muzaiten::native::Signal<Track, QString> dsdTakeoverRequested;

private:
    friend class CoreClient;
    CoreClient &m_client;
};

class CoreClient final {
public:
    explicit CoreClient(RuntimeHost &host);
    CoreClient(RuntimeHost &host, QString actorId);
    ~CoreClient();

    CoreClient(const CoreClient &) = delete;
    CoreClient &operator=(const CoreClient &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    QString actorId() const { return m_actorId; }
    void setActorId(QString actorId) { m_actorId = std::move(actorId); }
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
    QString scrobbleApplicationSetting(const QString &key) const;
    QString retainedLastFmApplicationSetting(const QString &key) const;
    LastFmApplicationFallback lastFmApplicationFallback(const QString &key) const;
    QPair<QString, QString> lastFmApplicationCredentials() const;
    void removeScrobbleDestination(const QString &id, LibraryWriter &writer);
    const QHash<QString, ScrobbleRemovalStatus> &scrobbleRemovals() const { return m_scrobbleRemovals; }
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
        std::function<void(QString)> done);
    void editContentGroupPin(muzaiten::native::AliveToken context, qint64 groupId, const QString &path,
        std::function<void(Async::Result<bool>)> done);
    void submitPlaylist(muzaiten::native::AliveToken context, muzaiten::domain::PlaylistCommand command,
        std::function<void(QString, QStringList, QString)> done);
    void readPair(
        muzaiten::native::AliveToken context,
        std::function<muzaiten::domain::CoreResult<void>(const muzaiten::domain::PairedRead &,
                                                         const std::function<bool()> &)> scan,
        std::function<void(Async::Result<muzaiten::domain::PairedCut>)> done);
    void admitLocalFiles(muzaiten::native::AliveToken context, QStringList paths,
        std::function<void(AppCore::LocalFileAdmissionResult)> done,
        std::shared_ptr<const std::atomic_bool> cancelled = {});
    void admitExtensionTracks(muzaiten::native::AliveToken context, QVector<Track> tracks,
        std::function<void(AppCore::LocalFileAdmissionResult)> done,
        std::shared_ptr<const std::atomic_bool> cancelled = {});
    void beginLibraryRootsUpdate(muzaiten::native::AliveToken context, std::function<void(bool)> done);
    void endLibraryRootsUpdate(std::optional<QVector<ScanRoot>> updated = std::nullopt);
    void updateLibraryRoots(LibraryWriter &writer, QVector<ScanRoot> existing, QVector<ScanRoot> updated,
        bool fenceCore, muzaiten::native::AliveToken uiContext, std::function<void(Async::Result<bool>)> uiDone = {});
    void openCatalogue(QString route, quint64 serial, QString extension, QString destination);
    void queryCatalogue(QString route, quint64 serial, ExtensionCatalogue::Query query,
                        const QString &accountPin = {});
    void admitCatalogue(muzaiten::native::AliveToken requester, ExtensionCatalogue::AdmissionRequest request,
                        ExtensionCatalogue::AdmissionReply reply);
    void requestCatalogueArtwork(ExtensionArtwork::RouteRequest request);
    void requestPlaybackArtwork(QString handle, std::optional<ExtensionArtwork::CachedRendition> cached);
    void closeCatalogueDetail(QString route);
    void closeCatalogue(QString route);
    void submitDirectCatalogueAction(muzaiten::native::AliveToken context, ExtensionCatalogue::DirectActionSelection selection,
                                     std::function<void(muzaiten::native::Json)> reply);
    void approveExtensionUpdate(muzaiten::native::AliveToken context, QString id, QStringList optionalGrants,
                                std::function<void(bool, QString)> done);
    void listExtensionAccounts(muzaiten::native::AliveToken context, QString id,
                               std::function<void(Async::Result<QVector<ExtensionAccountEntry>>)> done);
    void switchExtensionAccount(muzaiten::native::AliveToken context, QString id, QString accountId, QString label, QString handle,
                                std::function<void(Async::Result<muzaiten::native::Json>)> done);
    void showWindow(); void releaseWindow(); void quit();

    muzaiten::native::Signal<QString> scrobbleCredentialsChanged;
    muzaiten::native::Signal<QString, ScrobbleRemovalStatus> scrobbleRemovalChanged;
    muzaiten::native::Signal<QString> lastFmAuthenticationUrlReady;
    muzaiten::native::Signal<QString> lastFmAuthenticationSucceeded;
    muzaiten::native::Signal<QString> lastFmAuthenticationFailed;
    muzaiten::native::Signal<QString, quint64, ScrobbleTestResult> scrobbleTokenValidated;
    muzaiten::native::Signal<QString, int, int, int> scrobbleBacklogProcessed;
    muzaiten::native::Signal<QString, QString> scrobbleSubmissionFailed;
    muzaiten::native::Signal<QString, QString> scrobbleDestinationDisabled;
    muzaiten::native::Signal<ScanProgress> scanProgress;
    muzaiten::native::Signal<ScanOutcome> scanFinished;
    muzaiten::native::Signal<> localCatalogueChanged;
    muzaiten::native::Signal<> recoveryFolderChanged;
    muzaiten::native::Signal<bool> scanBusyChanged;
    muzaiten::native::Signal<> libraryChanged;
    muzaiten::native::Signal<> playlistsChanged;
    muzaiten::native::Signal<> queueSnapshotsChanged;
    muzaiten::native::Signal<QVector<Track>> tracksCommitted;
    muzaiten::native::Signal<QStringList> tracksMarkedMissing;
    muzaiten::native::Signal<int, int> importMpdProgress;
    muzaiten::native::Signal<int, QString, bool> importMpdFinished;
    muzaiten::native::Signal<QVector<Playlist>> importPlaylistsCreated;
    muzaiten::native::Signal<qint64, QVector<PlaylistItem>> importPlaylistItemsAppended;
    muzaiten::native::Signal<qint64> importPlaylistFinished;
    muzaiten::native::Signal<bool, const QString &> importDropFinished;
    muzaiten::native::Signal<QString, int, bool> ratingChanged;
    muzaiten::native::Signal<> ratingQueueChanged;
    muzaiten::native::Signal<int, int> ratingProgress;
    muzaiten::native::Signal<RatingTagSyncSummary, QString> ratingFinished;
    muzaiten::native::Signal<> albumRatingChanged;
    muzaiten::native::Signal<> coreRatingsChanged;
    muzaiten::native::Signal<AnalysisStatus> analysisStatusChanged;
    muzaiten::native::Signal<muzaiten::native::Json, QString, bool> analysisFinished;
    muzaiten::native::Signal<quint64, muzaiten::native::Json, QString> semanticStatusFinished;
    muzaiten::native::Signal<muzaiten::native::Json> semanticModelProgress;
    muzaiten::native::Signal<QString> semanticModelFinished;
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
    muzaiten::native::Signal<QString, int> notice;
    muzaiten::native::Signal<bool> radioLoadingChanged;
    muzaiten::native::Signal<bool, bool> dynamicQueueStateChanged;
    muzaiten::native::Signal<bool> queueAutoplayChanged;
    muzaiten::native::Signal<> showWindowRequested;
    muzaiten::native::Signal<quint64> releaseWindowRequested;
    muzaiten::native::Signal<> quitRequested;

private:
    bool hasHost() const noexcept { return m_host != nullptr && m_hostAlive.alive(); }
    void sendCatalogue(QString route, quint64 serial, std::function<void(ExtensionHost &)> work);
    void acceptSnapshot(PlayerSnapshot snapshot);
    void acceptScrobbleRemoval(const QString &id, ScrobbleRemovalStatus status);

    muzaiten::native::EventLoop *m_loop = nullptr;
    RuntimeHost *m_host = nullptr;
    muzaiten::native::AliveToken m_hostAlive;
    QString m_actorId;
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
    QHash<QString, ScrobbleRemovalStatus> m_scrobbleRemovals;
    RuntimeEnvironment m_environment;
    std::shared_ptr<const ServiceRoutingTable> m_serviceRouting = ServiceRoutingTable::empty();
    Async::RequestId m_nextRequest = 0;
    bool m_ready = false;
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_hostConns;
};
