#pragma once

#include "app/StartupStorage.h"
#include "app/StoreFile.h"
#include "domain/DomainCommands.h"
#include "scrobble/ScrobbleDeliveryStore.h"
#include "runtime/CoreCommands.h"
#include "runtime/ScanService.h"
#include "runtime/ImportService.h"
#include "runtime/RatingSyncService.h"
#include "runtime/AnalysisService.h"
#include "extensions/ExtensionArtwork.h"
#include "extensions/ServiceRouting.h"


#include <QPointer>
#include <chrono>
#include <functional>
#include <memory>

class AppCore;
class CoreClient;
class PlaybackBackend;
class QThread;
class SnapshotPublisher;
class SettingsMirror;
namespace muzaiten::domain { class GenerationId; class CorePath; class HistoryPath; struct PlaylistCommand; class PairedRead; struct PairedCut; }

struct RetainedLastFmApplicationConfig {
    QString apiKey;
    QString sharedSecret;
};

struct RuntimeEnvironment {
    std::shared_ptr<SettingsMirror> stateSettings;
    std::shared_ptr<SettingsMirror> librarySettings;
    std::shared_ptr<SettingsMirror> scrobbleSettings;
    RetainedLastFmApplicationConfig retainedLastFmApplication;
    StoreFile libraryPath, playlistPath, historyPath, settingsPath;
    QString featuresPath, artworkPath;
    QStringList storageWarnings;
    bool isolatedRatings = false;
    std::shared_ptr<const muzaiten::domain::CorePath> localCatalogue = {};
    std::shared_ptr<const muzaiten::domain::HistoryPath> selectedHistory = {};
    ScrobbleDeliveryPath scrobbleDelivery = {};
    std::shared_ptr<const ServiceRoutingTable> serviceRouting = ServiceRoutingTable::empty();
    QString storeGeneration;
};
Q_DECLARE_METATYPE(RuntimeEnvironment)

class RuntimeHost final : public QObject {
    Q_OBJECT
public:
    enum class Mode { Threaded, Inline };
    using BackendFactory = std::function<PlaybackBackend *()>;
    explicit RuntimeHost(QObject *parent = nullptr);
    RuntimeHost(Mode mode, BackendFactory backendFactory = {}, QObject *parent = nullptr);
    ~RuntimeHost() override;
    void start(const StoreGeneration &generation);
    // Compose an explicitly initialized catalogue owner for an isolated profile.
    void start(const StoreGeneration &generation, const muzaiten::domain::GenerationId &catalogue);
    void shutdown(std::chrono::milliseconds budget = std::chrono::milliseconds(5000));
    // Owning-thread setup and inspection for Inline tests only.
    AppCore *inlineRuntime() const;
    SnapshotPublisher *inlinePublisher() const;
    QString storeGeneration() const;
    void setStoreGeneration(QString generation);
    quint64 incarnation() const;
    void bumpIncarnation();
    void setClock(std::function<qint64()> clock);
    void setDedupPolicy(qint64 windowMs, int maxEntriesPerActor);
    CommandAdmission admitCommand(Async::RequestId request, CoreCommand command);
    bool pollPromptDeadlines();
    bool isReady() const { return m_ready; }
    bool isStopping() const { return m_stopping; }
    bool isDrained() const { return m_drained; }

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
    void queueSnapshotsChanged(QJsonObject snapshots);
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
    void ready();
    void environmentReady(RuntimeEnvironment environment);
    void playerEvent(QString event, Track track, QString detail, QString code = {});
    void extensionsChanged();
    void serviceRoutingChanged(std::shared_ptr<const ServiceRoutingTable> routing);
    void catalogueUpdated(ExtensionCatalogue::Update update);
    void catalogueArtworkUpdated(ExtensionArtwork::RouteImage update);
    void playbackArtworkReady(ExtensionArtwork::PlaybackImage image);
    void servicesChanged();
    void startupFailed(StartupStorage::Report report);
    void stopped(bool clean);
    void snapshotChanged(PlayerSnapshot snapshot);
    void commandFinished(CommandReply reply);
    void commandMilestone(CommandMilestone milestone);
    void notice(QString message, int timeoutMs);
    void showWindowRequested();
    void releaseWindowRequested(quint64 showGeneration);
    void quitRequested();

private:
    friend class CoreClient;
    void startWithCatalogue(const StoreGeneration &generation, const muzaiten::domain::GenerationId *catalogue);
    void enqueue(Async::RequestId request, CoreCommand command);
    void enqueuePlaylist(QObject *context, std::string id, muzaiten::domain::PlaylistCommand command,
        std::function<void(QString, QStringList, QString)> done);
    void enqueueWork(Async::RequestId request, QObject *context,
                     std::function<QJsonObject(AppCore &)> work,
                     std::function<void(Async::Result<QJsonObject>)> done);
    void enqueueReadPair(
        QObject *context,
        std::function<muzaiten::domain::CoreResult<void>(const muzaiten::domain::PairedRead &,
                                                         const std::function<bool()> &)> scan,
        std::function<void(Async::Result<muzaiten::domain::PairedCut>)> done);
    struct State;
    struct ExecutionOutcome {
        CommandReply reply;
        muzaiten::PlayInstanceId mintedPlayInstanceId;
        Async::Revision effectWatermark = 0;
        QVector<CommandMilestone> deferredMilestones;
    };
    static CommandReply executeCommand(AppCore &core, SnapshotPublisher &publisher,
                                       State &hostState, Async::RequestId request,
                                       const CoreCommand &command);
    static ExecutionOutcome executeCommandWithMilestones(AppCore &core, SnapshotPublisher &publisher,
                                                         State &hostState, Async::RequestId request,
                                                         const CoreCommand &command);
    std::shared_ptr<State> m_state;
    Mode m_mode;
    BackendFactory m_backendFactory;
    QPointer<QThread> m_thread;
    QPointer<QObject> m_dispatcher;
    bool m_started = false;
    bool m_ready = false;
    bool m_stopping = false;
    bool m_drained = false;
    bool m_shutdownDeadlineExceeded = false;
    quint64 m_shutdownGeneration = 0;
};
