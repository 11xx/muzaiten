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
#include "native/EventLoop.h"
#include "native/Signal.h"

#include <chrono>
#include <functional>
#include <memory>
#include <thread>

class AppCore;
class CoreClient;
class PlaybackBackend;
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

class RuntimeHost final {
public:
    enum class Mode { Threaded, Inline };
    using BackendFactory = std::function<PlaybackBackend *()>;
    RuntimeHost();
    explicit RuntimeHost(Mode mode, BackendFactory backendFactory = {});
    ~RuntimeHost();

    RuntimeHost(const RuntimeHost &) = delete;
    RuntimeHost &operator=(const RuntimeHost &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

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
    muzaiten::native::Signal<muzaiten::native::Json> queueSnapshotsChanged;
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
    muzaiten::native::Signal<QString, Track, QString, QString> playerEvent;
    muzaiten::native::Signal<> extensionsChanged;
    muzaiten::native::Signal<std::shared_ptr<const ServiceRoutingTable>> serviceRoutingChanged;
    muzaiten::native::Signal<ExtensionCatalogue::Update> catalogueUpdated;
    muzaiten::native::Signal<ExtensionArtwork::RouteImage> catalogueArtworkUpdated;
    muzaiten::native::Signal<ExtensionArtwork::PlaybackImage> playbackArtworkReady;
    muzaiten::native::Signal<> servicesChanged;
    muzaiten::native::Signal<StartupStorage::Report> startupFailed;
    muzaiten::native::Signal<bool> stopped;
    muzaiten::native::Signal<PlayerSnapshot> snapshotChanged;
    muzaiten::native::Signal<CommandReply> commandFinished;
    muzaiten::native::Signal<CommandMilestone> commandMilestone;
    muzaiten::native::Signal<QString, int> notice;
    muzaiten::native::Signal<> showWindowRequested;
    muzaiten::native::Signal<quint64> releaseWindowRequested;
    muzaiten::native::Signal<> quitRequested;

private:
    friend class CoreClient;
    struct ThreadRunner;
    void startWithCatalogue(const StoreGeneration &generation, const muzaiten::domain::GenerationId *catalogue);
    void enqueue(Async::RequestId request, CoreCommand command);
    void enqueuePlaylist(muzaiten::native::AliveToken context, std::string id, muzaiten::domain::PlaylistCommand command,
        std::function<void(QString, QStringList, QString)> done);
    void enqueueWork(Async::RequestId request, muzaiten::native::AliveToken context,
                     std::function<muzaiten::native::Json(AppCore &)> work,
                     std::function<void(Async::Result<muzaiten::native::Json>)> done);
    void enqueueReadPair(
        muzaiten::native::AliveToken context,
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

    muzaiten::native::EventLoop *m_hostLoop = nullptr;
    std::shared_ptr<State> m_state;
    Mode m_mode;
    BackendFactory m_backendFactory;
    std::shared_ptr<ThreadRunner> m_runner;
    muzaiten::native::EventLoop *m_runtimeLoop = nullptr;
    std::thread::id m_runtimeTid{};
    bool m_started = false;
    bool m_ready = false;
    bool m_stopping = false;
    bool m_drained = false;
    bool m_shutdownDeadlineExceeded = false;
    quint64 m_shutdownGeneration = 0;
    muzaiten::native::AliveGuard m_alive;
};
