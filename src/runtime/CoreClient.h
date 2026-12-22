#pragma once

#include "core/ScanRoot.h"
#include "runtime/CoreCommands.h"
#include "runtime/ScanService.h"
#include "runtime/ImportService.h"
#include "runtime/RatingSyncService.h"
#include "runtime/AnalysisService.h"

#include "runtime/RuntimeHost.h"
#include "extensions/CatalogueObservation.h"

#include <QPointer>
#include <chrono>
#include <functional>
#include <type_traits>
#include <utility>

class AppCore;
class CoreClient;
class LibraryWriter;
class RuntimeHost;

class BackendClient final : public QObject {
    Q_OBJECT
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
    Async::RequestId sharedEndpoints(const QString &sink, QObject *context,
                                    std::function<void(Async::Result<QVector<OutputEndpoint>>)> done);
signals:
    void stateChanged(PlaybackBackend::State state);
    void positionChanged(qint64 positionMs);
    void durationChanged(qint64 durationMs);
    void errorOccurred(QString message);
    void technicalInfoChanged(QString text);
    void outputStatusChanged();
private:
    friend class CoreClient;
    CoreClient &m_client;
};

class PlayerClient final : public QObject {
    Q_OBJECT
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
signals:
    void queueChanged(); void queueReset(); void queueTracksChanged(QVector<int> rows);
    void currentIndexChanged(int index, bool userInitiated);
    void playNextRangeChanged();
    void currentTrackChanged(Track track, bool notifyScrobbler);
    void currentTrackUpdated(Track track); void playbackCleared();
    void volumeChanged(double volume); void repeatModeChanged(RepeatMode mode);
    void shuffleModeChanged(ShuffleMode mode); void libraryShufflePercentChanged(int percent);
    void radioShufflePercentChanged(int percent); void radioActiveChanged(bool active);
    void stopAfterChanged(); void stopAfterTriggered();
    void trackUnresolvable(Track track); void trackStartSkipped(Track track, QString reason, QString code = {});
    void dsdTakeoverRequested(Track track, QString device);
private:
    friend class CoreClient;
    CoreClient &m_client;
};

class CoreClient final : public QObject {
    Q_OBJECT
public:
    explicit CoreClient(RuntimeHost &host, QObject *parent = nullptr);
    CoreClient(RuntimeHost &host, QString actorId, QObject *parent = nullptr);
    QString actorId() const { return m_actorId; }
    void setActorId(QString actorId) { m_actorId = std::move(actorId); }
    muzaiten::ClientAccessTier accessTier() const { return m_accessTier; }
    void setAccessTier(muzaiten::ClientAccessTier tier) { m_accessTier = tier; }
    bool isStateSubscribed() const { return m_stateSubscribed; }
    void setStateSubscribed(bool subscribed) { m_stateSubscribed = subscribed; }
    void setAutoStampGeneration(bool enabled) { m_autoStampGeneration = enabled; }
    PlayerClient *player() const { return m_player; }
    BackendClient *backend() const { return m_backend; }
    const QJsonObject &queueSnapshots() const { return m_queueSnapshots; }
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
    Async::RequestId query(QObject *context, std::function<QJsonObject(AppCore &)> work,
                           std::function<void(Async::Result<QJsonObject>)> done);
    template <typename Work, typename Done>
    Async::RequestId queryValue(QObject *context, Work work, Done done)
    {
        using T = std::invoke_result_t<Work, AppCore &>;
        static_assert(!std::is_void_v<T> && !std::is_reference_v<T> && !std::is_pointer_v<T>);
        auto value = std::make_shared<std::optional<T>>();
        return query(context,
            [value, work = std::move(work)](AppCore &core) mutable {
                value->emplace(std::invoke(work, core));
                return QJsonObject{};
            },
            [value, done = std::move(done)](Async::Result<QJsonObject> result) mutable {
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
    // runs on context's thread and is dropped when context is destroyed.
    Async::RequestId post(std::function<void(AppCore &)> work);
    Async::RequestId barrier(QObject *context, std::function<void()> done);
    void importPortable(QObject *context, muzaiten::domain::ImportPortable command,
        std::function<void(QJsonObject)> done);
    void matchPortable(QObject *context, muzaiten::domain::PortableMatch match,
        std::function<void(QJsonObject)> done);
    void exportPortable(QObject *context, muzaiten::domain::ExportPortable command,
        std::function<void(QJsonObject)> done);
    void editGenreSettings(QObject *context, muzaiten::domain::GenreSettingsEdit edit,
        std::function<void(QString)> done);
    void editContentGroupPin(QObject *context, qint64 groupId, const QString &path,
        std::function<void(Async::Result<bool>)> done);
    void submitPlaylist(QObject *context, muzaiten::domain::PlaylistCommand command,
        std::function<void(QString, QStringList, QString)> done);
    void readPair(
        QObject *context,
        std::function<muzaiten::domain::CoreResult<void>(const muzaiten::domain::PairedRead &,
                                                         const std::function<bool()> &)> scan,
        std::function<void(Async::Result<muzaiten::domain::PairedCut>)> done);
    void admitLocalFiles(QObject *context, QStringList paths,
        std::function<void(AppCore::LocalFileAdmissionResult)> done,
        std::shared_ptr<const std::atomic_bool> cancelled = {});
    void admitExtensionTracks(QObject *context, QVector<Track> tracks,
        std::function<void(AppCore::LocalFileAdmissionResult)> done,
        std::shared_ptr<const std::atomic_bool> cancelled = {});
    void beginLibraryRootsUpdate(QObject *context, std::function<void(bool)> done);
    void endLibraryRootsUpdate(std::optional<QVector<ScanRoot>> updated = std::nullopt);
    void updateLibraryRoots(LibraryWriter &writer, QVector<ScanRoot> existing, QVector<ScanRoot> updated,
        bool fenceCore, QObject *uiContext, std::function<void(Async::Result<bool>)> uiDone = {});
    void openCatalogue(QString route, quint64 serial, QString extension, QString destination);
    void queryCatalogue(QString route, quint64 serial, ExtensionCatalogue::Query query,
                        const QString &accountPin = {});
    void admitCatalogue(QObject &requester, ExtensionCatalogue::AdmissionRequest request,
                        ExtensionCatalogue::AdmissionReply reply);
    void requestCatalogueArtwork(ExtensionArtwork::RouteRequest request);
    void requestPlaybackArtwork(QString handle, std::optional<ExtensionArtwork::CachedRendition> cached);
    void closeCatalogueDetail(QString route);
    void closeCatalogue(QString route);
    void submitDirectCatalogueAction(QObject *context, ExtensionCatalogue::DirectActionSelection selection,
                                     std::function<void(QJsonObject)> reply);
    void approveExtensionUpdate(QObject *context, QString id, QStringList optionalGrants,
                                std::function<void(bool, QString)> done);
    void listExtensionAccounts(QObject *context, QString id,
                               std::function<void(Async::Result<QVector<ExtensionAccountEntry>>)> done);
    void switchExtensionAccount(QObject *context, QString id, QString accountId, QString label, QString handle,
                                std::function<void(Async::Result<QJsonObject>)> done);
    void showWindow(); void releaseWindow(); void quit();
signals:
    void scrobbleCredentialsChanged(QString id);
    void scrobbleRemovalChanged(QString id, ScrobbleRemovalStatus status);
    void lastFmAuthenticationUrlReady(QString url);
    void lastFmAuthenticationSucceeded(QString username);
    void lastFmAuthenticationFailed(QString message);
    void scrobbleTokenValidated(QString destinationId, quint64 requestId, ScrobbleTestResult result);
    void scrobbleBacklogProcessed(QString destinationId, int sentCount, int skippedCount, int remainingCount);
    void scrobbleSubmissionFailed(QString destinationId, QString message);
    void scrobbleDestinationDisabled(QString destinationId, QString message);
    void scanProgress(ScanProgress value);
    void scanFinished(ScanOutcome value);
    void localCatalogueChanged();
    void recoveryFolderChanged();
    void scanBusyChanged(bool busy);
    void libraryChanged();
    void playlistsChanged();
    void queueSnapshotsChanged();
    void tracksCommitted(QVector<Track> tracks);
    void tracksMarkedMissing(QStringList paths);
    void importMpdProgress(int imported, int total);
    void importMpdFinished(int imported, QString error, bool canceled);
    void importPlaylistsCreated(QVector<Playlist> playlists);
    void importPlaylistItemsAppended(qint64 playlistId, QVector<PlaylistItem> items);
    void importPlaylistFinished(qint64 playlistId);
    void importDropFinished(bool interrupted, const QString &error);
    void ratingChanged(QString path, int effectiveRating, bool hasUserRating);
    void ratingQueueChanged();
    void ratingProgress(int checked, int total);
    void ratingFinished(RatingTagSyncSummary summary, QString error);
    void albumRatingChanged();
    void coreRatingsChanged();
    void analysisStatusChanged(AnalysisStatus status);
    void analysisFinished(QJsonObject result, QString error, bool canceled);
    void semanticStatusFinished(quint64 generation, QJsonObject semantic, QString error);
    void semanticModelProgress(QJsonObject progress);
    void semanticModelFinished(QString error);
    void backfillStatusChanged();
    void featureIndexMaintenanceFinished();
    void ready(); void environmentReady(RuntimeEnvironment environment);
    void extensionsChanged(); void servicesChanged();
    void serviceRoutingChanged(std::shared_ptr<const ServiceRoutingTable> routing);
    void catalogueUpdated(ExtensionCatalogue::Update update);
    void catalogueArtworkUpdated(ExtensionArtwork::RouteImage update);
    void playbackArtworkReady(ExtensionArtwork::PlaybackImage image);
    void playbackArtworkChanged();
    void snapshotChanged(PlayerSnapshot snapshot);
    void commandFinished(CommandReply reply);
    void commandMilestone(CommandMilestone milestone);
    void playbackIntentChanged();
    void notice(QString message, int timeoutMs);
    void radioLoadingChanged(bool loading);
    void dynamicQueueStateChanged(bool hasMore, bool loading);
    void queueAutoplayChanged(bool enabled);
    void showWindowRequested(); void releaseWindowRequested(quint64 showGeneration); void quitRequested();
private:
    void sendCatalogue(QString route, quint64 serial, std::function<void(ExtensionHost &)> work);
    void acceptSnapshot(PlayerSnapshot snapshot);
    void acceptScrobbleRemoval(const QString &id, ScrobbleRemovalStatus status);
    QPointer<RuntimeHost> m_host;
    QString m_actorId;
    muzaiten::ClientAccessTier m_accessTier = muzaiten::ClientAccessTier::Interactive;
    bool m_stateSubscribed = true;
    bool m_autoStampGeneration = true;
    PlayerClient *m_player;
    BackendClient *m_backend;
    PlayerSnapshot m_snapshot;
    QJsonObject m_queueSnapshots;
    bool m_queueSnapshotsLoaded = false;
    bool m_queueSnapshotsRequested = false;
    bool m_queueSnapshotsRequestPending = false;
    QHash<QString, ScrobbleRemovalStatus> m_scrobbleRemovals;
    RuntimeEnvironment m_environment;
    std::shared_ptr<const ServiceRoutingTable> m_serviceRouting = ServiceRoutingTable::empty();
    Async::RequestId m_nextRequest = 0;
    bool m_ready = false;
};
