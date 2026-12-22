#pragma once

#include "artwork/ArtworkStore.h"
#include "core/Playlist.h"
#include "core/RuntimeIdentity.h"
#include "core/Track.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ExtensionArtwork.h"
#include "extensions/ExtensionCatalogue.h"
#include "ipc/IpcServer.h"
#include "playback/AudioDeviceControl.h"
#include "runtime/ArtworkTelemetry.h"
#include "runtime/ScanService.h"
#include "scrobble/ScrobbleDestination.h"
#include "native/LruCache.h"
#include "search/SearchWorker.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QPair>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace muzaiten::artwork { class ArtworkSignerClient; }
namespace muzaiten::domain { class CorePath; class CoreStore; }

class ServiceRoutingTable;
class AppCore;
class LibraryReader;

// Hosts the runtime IPC v2 command surface, resident headless subsystems
// (LibraryReader, SearchWorker, ArtworkCache), and per-client extension
// catalogue routes on the AppCore runtime thread.
class RuntimeIpcV2 final {
    friend class RuntimeIpcV2Test;

public:
    struct TrackJsonContext {
        const QSet<QString> *radioPickPaths = nullptr;
        const QSet<QString> *neverRadioPaths = nullptr;
        const QSet<QString> *noLearnPaths = nullptr;
        const QHash<QString, QString> *preferences = nullptr;
        const QSet<QString> *generatedOccurrenceIds = nullptr;
        const AppCore *core = nullptr;
    };

    explicit RuntimeIpcV2(AppCore &core);
    ~RuntimeIpcV2();

    RuntimeIpcV2(const RuntimeIpcV2 &) = delete;
    RuntimeIpcV2 &operator=(const RuntimeIpcV2 &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    static constexpr int kProtocolVersion = 2;
    static QJsonArray v2Capabilities();
    static QString artworkKeyForTrack(const Track &track);
    static QString artworkTokenForAlbum(const QString &representativeDir, const QString &representativePath,
                                        const QString &selectionKey);
    static QJsonObject trackToJson(const Track &track, int index = -1, const TrackJsonContext *ctx = nullptr);

    void addTrackNavigation(QJsonObject &json, const Track &track) const;
    void addQueueTrackIndicators(QJsonObject &json, const Track &track, int row,
                                 int current, int playNextEnd) const;
    void wireSignals();
    void onCoreCatalogueBound();
    void notifyExtensionArtworkBound(const QString &uri, const QString &owner);
    void beginShutdown(std::function<void()> done);

    // Returns std::nullopt when `command` is not handled by the v2 surface.
    // Returns an empty QJsonObject when the reply was deferred via IpcServer.
    std::optional<QJsonObject> dispatch(const QString &command, const QJsonObject &args,
                                        const QString &effectiveActor, quint64 effectiveCommandId);

    void notifyRatingChanged(const QString &path, int effectiveRating, const QString &recordingSubject = {},
                             const QString &extensionConnectionId = {});
    void notifyCoreRatingsChanged();
    void notifyLibraryChanged();
    void notifyPlaylistsChanged();
    void notifyCurrentTrackChanged(const Track &track);
    void notifyCurrentTrackUpdated(const Track &track);
    void notifyDurationChanged(qint64 durationMs);

    QString currentArtworkKey() const;
    QString currentArtworkPath() const;
    QString telemetrySessionId() const { return m_telemetry.sessionId(); }
    bool debugTelemetryEnabled() const { return m_telemetry.enabled(); }
    bool isIdleMemoryTrimTimerActiveForTest() const;
    std::optional<Track> findCachedExtensionTrack(const QString &uri, const QString &connectionId = {}) const;
    QVector<Track> findCachedExtensionTracks(const QString &uri, const QString &connectionId = {}) const;

private:
    enum class SearchIndexState { Cold, Loading, Ready, Refreshing, Error };

    struct PendingSearchRequest {
        quint64 queryId = 0;
        QString query;
        bool fuzzy = false;
        int offset = 0;
        int limit = 100;
        bool includeSpans = true;
        bool legacyShape = false;
        IpcServer::Reply reply;
    };

    // Requests sharing a subject version may deliver different rendition tiers.
    // A replacement invalidates every outstanding callback for the prior version.
    struct ArtworkVersion {
        QString ref;
        QString sha;
        bool provisional = false;
        bool current = true;
        int publishedTier = 0;
        struct Descriptor {
            QString ref, sha;
            bool provisional;
        };
        std::optional<Descriptor> withdrawn = {};
    };

    struct ArtworkFlight {
        muzaiten::artwork::JobId storeJobId = 0;
        Async::RequestId extTrackRequestId = 0;
        std::string ingestDedupKey;
        bool wanted = true;
    };
    using Flight = std::shared_ptr<ArtworkFlight>;
    using Version = std::shared_ptr<ArtworkVersion>;

    struct PendingExtensionArtworkRequest {
        QString extensionId;
        QString connectionId;
        QString artworkRef;
        QString sha256;
        QString routeId;
        QString artworkHandle;
        quint64 catalogueSerial = 0;
        bool catalogueDetail = false;
        int tier = 256;
        bool allowNowPlaying1024 = false;
        muzaiten::artwork::Priority priority = muzaiten::artwork::Priority::Viewport;
        QString negativeCacheKey;
        QString delivery;
        bool forceCheck = false;
        bool isCurrentTrack = false;
        QString currentTrackIdentity;
        IpcServer::Reply reply;
        quint64 syncClientId = 0;
        QString syncKey;
        QString recordingId;
        QString releaseId;
        QString listingId;
        QString corePaletteHex;
        QString corePlaceholderHex;
        QString subjectUri;
        QString mediaItem;
        QString subjectConnectionId;
        bool subjectProvisional = false;
        bool isAccountAvatar = false;
        Flight flight = {};
        Version version = {};
        quint64 epoch = 0;
        QString transport = {};
        QString requestedRef = {};
        bool requestedProvisional = false;
        std::string evidenceDigest = {};
    };

    struct ArtworkSyncItem {
        qint64 generation = -1;
        Version version;
        QString transport;
        QString key;
        QString source;
        bool isCurrentTrack = false;
        QString currentTrackIdentity;
        muzaiten::artwork::Priority priority = muzaiten::artwork::Priority::Viewport;
        int tier = 256;
        bool allowNowPlaying1024 = false;
        bool resident = false;
        bool forceCheck = false;
        QString contentId;
        QString directory;
        QString filePath;
        QString mediaUri;
        QString extensionId;
        QString connectionId;
        QString artworkRef;
        QString sha256;
        QString subjectUri;
        QString mediaItem;
        QString subjectConnectionId;
        bool subjectProvisional = false;
        bool isAccountAvatar = false;
        bool metaCacheFilled = false;
        bool metaCacheBlockedByPin = false;
        QString routeId;
        QString artworkHandle;
        quint64 catalogueSerial = 0;
        bool catalogueDetail = false;
        QString recordingId;
        QString releaseId;
        QString listingId;
        bool preferRelease = true;
        bool isCoreFallbackLocal = false;
        QString corePaletteHex;
        QString corePlaceholderHex;
        QString coreContentId;
        QString negativeCacheKey;
        std::string storeDedupKey;
    };

    using ArtworkSubject = QPair<QString, QString>;
    struct ArtworkSubjectHash {
        std::size_t operator()(const ArtworkSubject &s) const noexcept
        {
            const std::size_t h1 = std::hash<QString>{}(s.first);
            const std::size_t h2 = std::hash<QString>{}(s.second);
            return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
        }
    };
    struct ArtworkEvidenceSource {
        quint64 original = 0;
        std::string digest;
        QString ref;
        bool declaredPublic = false;
    };
    struct ArtworkSignJob {
        enum class Origin : std::uint8_t {
            LocalSidecar = 0,
            LocalEmbedded = 1,
            Extension = 2,
        };
        Origin origin = Origin::LocalSidecar;
        std::shared_ptr<const muzaiten::domain::CorePath> corePath;
        std::string expectedSha256Hex;
        std::string dedupKey;
        quint64 epoch = 0;
        quint64 generation = 0;
        ArtworkSubject subject;
        std::shared_ptr<const ServiceRoutingTable> routing;
        bool declaredPublic = false;
        std::optional<ScanReadWitness> sourceWitness;
        std::optional<ScanReadWitness> audioWitness;
        std::string localSourcePath;
        std::string audioFilePath;
        std::vector<std::uint8_t> rawBytes;
        std::string extensionId;
        std::string connectionId;
        std::string artworkRef;
        std::string listingId;
        std::string recordingId;
        std::string releaseId;
    };

    struct PendingArtworkObservation {
        muzaiten::domain::AdmitArtworkObservation observation;
        QString dedupKey;
        bool singleRetry = false;
        std::shared_ptr<const ArtworkSignJob> proof;
    };

    struct CoreArtworkLookup {
        bool resolved = false;
        muzaiten::artwork::ProbeResult warmHit;
        bool warmHitIsExtension = false;
        QString fallbackLocalPath;
        QString paletteHex;
        QString placeholderHex;
        QString contentId;
    };

    struct DesiredArtworkEntry {
        ArtworkSyncItem item;
        qint64 firstSeenMs = 0;
        bool admitted = false;
        bool completed = false;
        Flight flight;
        qint64 demandUs = 0;
        qint64 admissionUs = 0;
        qint64 dispatchUs = 0;
        bool sameDemand(const ArtworkSyncItem &next) const;
    };

    struct ClientArtworkSyncState {
        quint64 clientId = 0;
        qint64 lastSyncAtMs = 0;
        qint64 reportedIdleMs = 0;
        QHash<QString, DesiredArtworkEntry> desired;
        QHash<QString, QByteArray> localDirectories;
        QStringList rank;
        quint64 lastTurn = 0;
        QVector<QJsonObject> readyQueue;
        bool readyQueueBackpressured = false;
    };

    struct ClientTelemetryRowState {
        int index = -1;
        QString artKey;
        QString mediaUri;
        QString clientStatus;
        QString clientFallbackKind;
        bool retryFrozen = false;
        bool skippedEmptyRef = false;
    };

    struct ClientTelemetryState {
        quint64 clientId = 0;
        bool reporting = false;
        QString view;
        qint64 updatedMs = 0;
        QVector<ClientTelemetryRowState> rows;
    };

    struct CatalogueRouteState {
        struct PendingQuery {
            quint64 serial = 0;
            ExtensionCatalogue::Query query;
            QString accountPin;
            QVector<IpcServer::Reply> replies;
            bool queued = false;
            bool detail() const { return std::holds_alternative<ExtensionCatalogue::Detail>(query); }
            void finish(const QJsonObject &result) {
                for (auto &reply : replies) if (reply) reply(result);
            }
        };

        QString routeId;
        quint64 clientId = 0;
        QString extensionId;
        QString destination;
        quint64 nextSerial = 1;
        quint64 initialSerial = 1;
        bool initialConsumed = false;
        bool opening = true;
        std::optional<ExtensionCatalogue::Update> cachedInitialUpdate;
        std::optional<ExtensionCatalogue::Session> lastSession;
        quint64 lastPageSerial = 0;
        quint64 lastDetailSerial = 0;
        Async::RequestId lastPageRequestId = 0;
        Async::RequestId lastDetailRequestId = 0;
        std::optional<ExtensionCatalogue::Result> lastPageResult;
        std::optional<ExtensionCatalogue::Result> lastDetailResult;
        ExtensionCatalogue::Query pageQuery;
        ExtensionCatalogue::Detail detailQuery{};
        QString observedRevision;
        QVector<PendingQuery> pending;
        struct CatalogueArtworkMeta {
            QString subjectUri;
            QString mediaItem;
            QString subjectConnectionId;
            bool subjectProvisional = false;
        };
        QHash<QString, CatalogueArtworkMeta> pageArtworkMeta;
        QHash<QString, CatalogueArtworkMeta> detailArtworkMeta;
        void rebuildArtworkMeta(bool detail);
        void supersede(bool detailOnly);
        const ExtensionCatalogue::Artwork *artwork(const QString &handle, bool detail) const;
        const ExtensionCatalogue::Item *artworkItem(const QString &handle, bool detail) const;
        CatalogueArtworkMeta artworkMeta(const QString &handle, bool detail) const;
    };

    LibraryReader *ensureLibraryReader();
    Search::SearchWorker *ensureSearchWorker();
    void refreshSearchRanking();
    muzaiten::artwork::ArtworkStore *ensureArtworkStore();

    QString searchIndexStateName() const;
    void dispatchOrQueueSearch(PendingSearchRequest req);
    void executeSearchRequest(PendingSearchRequest req);
    void flushPendingSearchRequests();

    QJsonObject buildArtworkMissReply(const QString &missStatus,
                                      bool isCurrentTrack, const QString &currentTrackIdentity);
    QJsonObject buildArtworkStoreReply(const muzaiten::artwork::ResolveResult &res,
                                       const QString &delivery,
                                       bool isCurrentTrack, const QString &currentTrackIdentity,
                                       QString *cacheKeyOut = nullptr,
                                       QString *pathOut = nullptr);
    QJsonObject buildArtworkStatusJson(const muzaiten::artwork::StoreStatus &st) const;
    bool localArtworkMissCurrent(const QString &key, const QString &directory, const QString &file) const;
    void rememberLocalArtworkMiss(const QString &key);
    void rememberExtensionArtworkMiss(const QString &key);
    void publishArtworkUpdatedEvent(const QString &cacheKey, const QString &path, bool invalidated,
                                    const QString &contentId = {}, int tier = 0);
    void resolveExtensionArtworkViaCatalogueOrHelper(PendingExtensionArtworkRequest req);
    bool refreshCatalogueArtwork(PendingExtensionArtworkRequest &req);
    void pumpQueuedCatalogueArtwork();
    void onCatalogueArtworkUpdated(ExtensionArtwork::RouteImage update);
    void failCatalogueArtworkForRoute(const QString &routeId);
    Async::RequestId resolveExtensionArtworkViaHelper(PendingExtensionArtworkRequest req);
    void ingestExtensionArtworkBytes(PendingExtensionArtworkRequest req,
                                     std::vector<std::uint8_t> encodedBytes,
                                     const QString &verifiedSha256Hex);
    void trackLegacyArtworkDedupKey(const std::string &dedupKey);
    void releaseLegacyArtworkDedupKey(const std::string &dedupKey);
    Version artworkVersion(const QString &extension, const QString &owner, const QString &subject,
                           const QString &ref, const QString &sha, bool provisional, bool force);
    QString artworkTransport(const QString &extension) const;
    bool artworkConsumerCurrent(quint64 clientId, const ArtworkSyncItem &item) const;
    bool checkArtworkRequest(PendingExtensionArtworkRequest &req);
    void reconcileAllArtworkSyncQueues(const QVector<Flight> &droppedJobs);
    void invalidateArtworkSync();
    void markArtworkDispatch(const Flight &flight);
    void pumpArtworkSyncAdmissions();
    void admitArtworkSyncEntry(quint64 clientId, DesiredArtworkEntry &entry);
    void onArtworkSyncJobCompleted(const Flight &flight, const QJsonObject &resultItem);
    void enqueueArtworkReadyItem(quint64 clientId, QJsonObject item);
    void flushArtworkReadyQueues();
    bool hasPendingOrActiveHighPriorityArtworkSync() const;
    void syncArtworkSyncDwellTimer(qint64 delayMs);
    void cleanupClientArtworkSync(quint64 clientId);
    muzaiten::domain::CoreStore *ensureArtworkSyncCoreReader();
    void resetArtworkSyncCoreReader();

    CoreArtworkLookup resolveArtworkViaCore(muzaiten::domain::CoreStore *coreReader,
                                            const QString &recordingId,
                                            const QString &releaseId,
                                            bool preferRelease,
                                            int tier,
                                            bool allowNowPlaying1024,
                                            bool hintsOnly = false,
                                            bool allowLowerTierFallback = false);
    CoreArtworkLookup resolveArtworkViaCoreReadOnly(muzaiten::domain::CoreStore *coreReader,
                                                    const muzaiten::artwork::ArtworkStore *store,
                                                    const QString &recordingId,
                                                    const QString &releaseId,
                                                    bool preferRelease,
                                                    int tier,
                                                    bool allowNowPlaying1024,
                                                    bool allowLowerTierFallback = true) const;
    bool isLibraryScanActive() const;
    quint64 retainArtworkOriginal(const PendingExtensionArtworkRequest &req, const std::vector<std::uint8_t> &bytes);
    void acceptExtensionArtwork(const PendingExtensionArtworkRequest &req, const std::string &digest, quint64 original);
    void reconcileExtensionArtwork(const QString &uri, const QString &owner, const std::string &digest);
    void recoverArtworkOriginal(const ArtworkSyncItem &item, const muzaiten::artwork::ProbeResult &probe);
    void reconcileLocalArtwork(const QString &directory, const QString &path, const std::string &digest,
                               int tier, const muzaiten::artwork::ResolveResult *source = nullptr);
    void resetArtworkEvidence();
    bool artworkProofCurrent(const PendingArtworkObservation &pending);
    void enqueuePostDeliveryArtworkSigning(ArtworkSignJob job);
    void artworkSignWorkerLoop(muzaiten::native::EventLoop *ownerLoop, muzaiten::native::AliveToken guard);
    void releaseArtworkSignKey(const QString &dedupKey, bool markAccepted = false);
    void onSignedArtworkObservationReady(muzaiten::domain::AdmitArtworkObservation obs,
                                         QString dedupKey = {},
                                         std::shared_ptr<const ArtworkSignJob> proof = {});
    void maybeFlushSignedArtworkObservations();
    void flushSignedArtworkObservationsNow();
    void shutdownArtworkSigning();

    void onCatalogueUpdated(const ExtensionCatalogue::Update &update);
    QJsonObject requestCataloguePage(const QJsonObject &args, ExtensionCatalogue::Query query);
    QJsonObject serializeCatalogueResult(const QString &routeId, quint64 serial,
                                         const ExtensionCatalogue::Result &res) const;
    void onClientDisconnected(quint64 clientId);
    void onClientOutboundDrained(quint64 clientId);
    static bool pathOverlapsProfile(const QString &candidatePath, const AppPaths::Profile &profile);
    void closeAllCatalogueRoutes();
    void cancelClientSignIns(quint64 clientId);
    void cancelAllSignIns();
    void pruneClosedCatalogueErrors(qint64 nowMs);
    QJsonObject closedCatalogueRouteError(const QString &routeId);
    QJsonObject extensionVaultStatusJson() const;

    void publishDomainEvent(const QString &domain, const QStringList &changedKeys,
                            const QJsonObject &extra = {});

    // Command family handlers.
    QJsonObject handleLibraryArtists(const QJsonObject &args);
    QJsonObject handleLibraryAlbums(const QJsonObject &args);
    QJsonObject handleLibraryTracks(const QJsonObject &args);
    QJsonObject handleLibraryTrackDetails(const QJsonObject &args);
    QJsonObject handleLibraryRootsList();
    QJsonObject handleLibraryRootsAdd(const QJsonObject &args);
    QJsonObject handleLibraryRootsRemove(const QJsonObject &args);
    QJsonObject handleLibraryLinkRootsList();
    QJsonObject handleLibraryLinkRootsApply(const QJsonObject &args);
    QJsonObject handleMpdSource(const QJsonObject &args);
    QJsonObject handleRemoveMissing();
    QJsonObject handleLibraryScanConfig(const QJsonObject &args);
    QJsonObject handleLibraryScanStart(const QJsonObject &args);
    QJsonObject handleLibraryScanStatus();
    QJsonObject handleLibraryScanCancel();
    QJsonObject handleLibraryScanResume();
    QJsonObject handleLibraryScanDiscard();

    QJsonObject handleSearchQuery(const QJsonObject &args, bool legacyShape);
    QJsonObject handleSearchStatus();
    QJsonObject handleSearchRebuild();

    QJsonObject handleArtworkResolve(const QJsonObject &args);
    QJsonObject handleArtworkSync(const QJsonObject &args);
    QJsonObject handleArtworkCacheStatus();
    QJsonObject handleArtworkCacheSetBudget(const QJsonObject &args);
    QJsonObject handleArtworkCacheClear();

    QJsonObject handleDebugTelemetryStatus();
    QJsonObject handleDebugTelemetrySet(const QJsonObject &args);
    QJsonObject handleDebugTelemetryClientState(const QJsonObject &args);
    QJsonObject handleDebugTelemetryExplainArtwork(const QJsonObject &args);

    QJsonObject handleQueuePlayNext(const QJsonObject &args, const QString &effectiveActor);
    QJsonObject handleQueueDeduplicate(const QString &effectiveActor);
    QJsonObject handleQueueCollapsePlayNext();
    QJsonObject handleQueueSetAutoplay(const QJsonObject &args);
    QJsonObject handleQueueSetAutoplaySource(const QJsonObject &args);
    QJsonObject handleQueuePlayConfig(const QJsonObject &args);
    QJsonObject handleQueueSetLiveMirror(const QJsonObject &args);
    QJsonObject handleQueueLoadMore(const QJsonObject &args);
    QJsonObject handleQueuePlaylistDiff(const QJsonObject &args, const QString &actor = {}, bool edit = false);
    QJsonObject handleObservedDiff(const QJsonObject &args, const QString &actor = {});
    QJsonArray queueRemoteDestinations(const QVector<Track> &tracks) const;
    QJsonArray writableRemoteDestinations() const;
    struct RemoteReview;
    std::shared_ptr<RemoteReview> m_remoteReview;
    std::weak_ptr<void> m_remoteRequest;
    QJsonObject handleQueuePlaylistRemote(const QJsonObject &args);
    QJsonObject handleQueuePlaylistSync(const QJsonObject &args, const QString &effectiveActor);
    QJsonObject handleStopAfterStatus();
    QJsonObject handleStopAfterSet(const QJsonObject &args);
    QJsonObject handleShufflePercent(const QJsonObject &args);

    QJsonObject handlePlaybackSpectrum(const QJsonObject &args);
    QJsonObject handleAudioProfileStatus();
    QJsonObject handleAudioProfileSet(const QJsonObject &args);
    QJsonObject handleAudioDeviceTakeover(const QJsonObject &args);
    QJsonObject handleAudioDeviceRelease(const QJsonObject &args);
    QJsonObject handlePlaybackResumeStatus();
    QJsonObject handlePlaybackResumeApply(const QJsonObject &args);

    bool shouldAutoObservePlaylist(const ExtensionCatalogue::Result &result,
                                   const QJsonObject &payload) const;
    QJsonObject observeCatalogueResult(const QJsonObject &result, QString *errorOut = nullptr);
    QJsonObject handleObservedPlaylists(const QJsonObject &args, const QString &actor);
    QJsonObject handlePlaylistsList(const QJsonObject &args);
    QJsonObject handlePlaylistTracks(const QJsonObject &args);
    struct PlaylistTrackInput {
        QString path;
        QString extensionConnectionId;
        QString recordingId;
        QString listingId;
        QString title;
        QString artist;
        QString album;
        qint64 durationMs = 0;
        QString catalogueRouteId;
        quint64 catalogueSerial = 0;
        std::optional<qsizetype> catalogueRow;
        bool hasCatalogueCoords = false;
        bool catalogueDetail = false;
        bool isExtension = false;
    };
    struct ResolvedPlaylistExtensionCandidate {
        Track track;
        std::optional<ExtensionCatalogue::ObservationSelection> catalogueSelection;
    };
    static bool parsePlaylistAddInputs(const QJsonObject &args, QVector<PlaylistTrackInput> &out, QString &errorOut);
    ResolvedPlaylistExtensionCandidate buildExtensionPlaylistCandidate(const PlaylistTrackInput &input) const;
    void resolveCorePlaylistInputs(QVector<PlaylistTrackInput> inputs,
        std::function<void(QVector<Track>, std::optional<std::uint64_t>, bool admittedExtension)> done,
        std::function<void(QJsonObject)> reject);
    bool resolveLegacyPlaylistInputs(const QVector<PlaylistTrackInput> &inputs, bool strictLocalFiles,
        QVector<Track> &out, QString &errorOut) const;
    QJsonObject enrichObservedAddArgs(const QJsonObject &args) const;

    void readPlaylistAlbums(const QJsonObject &args, bool create,
        std::function<void(const QVector<Track> &, std::optional<std::uint64_t>)> apply,
        IpcServer::Reply reject);
    QJsonObject handlePlaylistCreate(const QJsonObject &args);
    QJsonObject handlePlaylistRename(const QJsonObject &args);
    QJsonObject handlePlaylistDelete(const QJsonObject &args);
    QJsonObject handlePlaylistEdit(const QString &command, const QJsonObject &args, const QString &actor);
    QJsonObject handlePlaylistPlayOrEnqueue(const QJsonObject &args, bool play, const QString &effectiveActor);
    QJsonObject handlePlaylistImportFile(const QJsonObject &args);

    struct PlaylistImportPreview {
        QString token;
        QString name;
        QString comment;
        bool exactOnly = false;
        QVector<PlaylistItem> items;
        QJsonArray rows;
    };
    struct PlaylistUndoState {
        Playlist playlist;
        QVector<PlaylistItem> items;
    };
    struct PlaylistUndoEntry {
        PlaylistUndoState before, after;
    };
    struct PlaylistUndoHistory {
        QVector<PlaylistUndoEntry> undo, redo;
    };
    QHash<quint64, PlaylistImportPreview> m_playlistImportPreviews;
    QHash<QPair<QString, QString>, PlaylistUndoHistory> m_playlistHistory;
    QSet<QString> m_playlistEditsPending;
    void commitPlaylistImport(PlaylistImportPreview preview, const QJsonArray &overrides, IpcServer::Reply reply);
    QJsonObject handleQueueSnapshotsList();
    QJsonObject handleQueueSnapshotTracks(const QJsonObject &args);
    QJsonObject handleQueueSnapshotRestore(const QJsonObject &args);
    QJsonObject handleQueueSnapshotSaveAs(const QJsonObject &args);
    QJsonObject handleQueueSnapshotsRemove(const QJsonObject &args);

    QJsonObject handleFilesRoots();
    QJsonObject handleFilesList(const QJsonObject &args);
    QJsonObject handleFilesImportDirectory(const QJsonObject &args);

    QJsonObject handleHistoryList(const QJsonObject &args);
    QJsonObject handleHistoryStats();
    void uploadScrobbleBacklog(const QStringList &ids);
    QJsonObject handleHistoryScrobbleSelected(const QJsonObject &args);
    QJsonObject handleHistoryForgetBehavior(const QJsonObject &args);
    QJsonObject handleScrobblersStatus();
    QJsonObject handleScrobblersSetOffline(const QJsonObject &args);
    QJsonObject handleScrobblersSetThreshold(const QJsonObject &args);
    QJsonObject handleScrobblerCredentialAction(const QJsonObject &args);
    QJsonObject handleScrobblerRetryPending(const QJsonObject &args);
    QJsonObject handleScrobblerClearBacklog(const QJsonObject &args);
    QJsonObject handleScrobblerSetEnabled(const QJsonObject &args);
    QJsonObject handleScrobblerAdd(const QJsonObject &args);
    QJsonObject handleScrobblerRemove(const QJsonObject &args);
    QJsonObject handleScrobblerCredentialsSet(const QJsonObject &args);
    QJsonObject handleScrobblerTest(const QJsonObject &args);
    QJsonObject handleScrobblerLastFmAuthBegin(const QJsonObject &args);
    QJsonObject handleScrobblerBackfillStart(const QJsonObject &args);
    QJsonObject handleScrobblerBackfillCancel();
    QJsonObject handleScrobblerBackfillReset(const QJsonObject &args);

    QJsonObject handleRatingTagsSync(const QJsonObject &args);
    QJsonObject handleRatingReview(const QJsonObject &args, bool resolve);
    QJsonObject handlePersonalAnnotation(const QJsonObject &args, bool resolve, bool clearRating = false);
    QJsonObject handleDuplicateCopies(const QJsonObject &args, bool edit);
    QJsonObject handleRateAlbum(const QJsonObject &args);
    QJsonObject handleTrackFlagsGet(const QJsonObject &args);
    QJsonObject handleTrackFlagsSet(const QJsonObject &args);

    QJsonObject handleExtensionCatalogueOpen(const QJsonObject &args);
    QJsonObject handleExtensionCatalogueBrowse(const QJsonObject &args);
    QJsonObject handleExtensionCatalogueSearch(const QJsonObject &args);
    QJsonObject handleExtensionCatalogueDetail(const QJsonObject &args);
    QJsonObject handleExtensionCatalogueClose(const QJsonObject &args);
    QJsonObject handleExtensionCatalogueAction(const QJsonObject &args);
    QJsonObject handleExtensionCatalogueDirectAction(const QJsonObject &args);
    QJsonObject handleExtensionAccountsList(const QJsonObject &args);
    QJsonObject handleExtensionAccountSwitch(const QJsonObject &args);

    QJsonObject handleExtensionManagementOptions(const QJsonObject &args);
    QJsonObject handleExtensionCapabilityGrant(const QJsonObject &args);
    QJsonObject handleExtensionSettingsGet(const QJsonObject &args);
    QJsonObject handleExtensionSettingsSet(const QJsonObject &args);
    QJsonObject handleExtensionCredentialsCopy(const QJsonObject &args);
    QJsonObject handleExtensionSignInBegin(const QJsonObject &args);
    QJsonObject handleExtensionSignInView(const QJsonObject &args);
    QJsonObject handleExtensionSignInAnswer(const QJsonObject &args);
    QJsonObject handleExtensionSignInLaunch(const QJsonObject &args);
    QJsonObject handleExtensionSignInCancel(const QJsonObject &args);

    QJsonObject handleExtensionVaultStatus();
    QJsonObject handleExtensionVaultSelectBackend(const QJsonObject &args);
    QJsonObject handleExtensionVaultOpen(const QJsonObject &args);
    QJsonObject handleExtensionVaultLock();

    const Track *navigationTrack(const QJsonObject &args) const;
    QJsonObject handleTrackEntityDetail(const QJsonObject &args);
    QJsonObject handleExtensionRadioStart(const QJsonObject &args, const QString &actor);
    QJsonObject handleRadioStatus();
    QJsonObject handleRadioToggle(const QJsonObject &args);
    QJsonObject handleRadioRefresh(const QJsonObject &args);
    QJsonObject handleRadioConfigSet(const QJsonObject &args);
    QJsonObject handleRadioProfileEdit(const QJsonObject &args);
    QJsonObject handleRadioProfileExchange(const QJsonObject &args);
    QJsonObject handleRadioProfilesList();
    QJsonObject handleRadioProfileSelect(const QJsonObject &args);
    QJsonObject handleRadioProfileUndo();
    QJsonObject handleRadioProfileRedo();
    QJsonObject handleTasteProfileStatus();
    QJsonObject handleTasteProfileExclude(const QJsonObject &args);
    QJsonObject handleRankingConfigGet();
    QJsonObject handleRankingConfigSet(const QJsonObject &args);
    QJsonObject handleGenreCurationStatus();
    QJsonObject handleGenreCurationSet(const QJsonObject &args);

    QString m_mpdNotice;
    QString m_semanticModelNotice;
    quint64 m_semanticStatusSerial = 0;
    QJsonObject handleSemanticProvider(const QJsonObject &args, bool download);
    QJsonObject handleAnalysisSemanticConfig(const QJsonObject &args);
    QJsonObject handleAnalysisStatus();
    QJsonObject handleAnalysisStart(const QJsonObject &args);
    QJsonObject handleAnalysisCancel();
    QJsonObject handleSemanticSearchStatus();
    QJsonObject handleSemanticSearchQuery(const QJsonObject &args);

    QJsonObject handleCheckpointsList(const QJsonObject &args);
    QJsonObject handleCheckpointRestore(const QJsonObject &args);
    QJsonObject handleRecoveryFolderSet(const QJsonObject &args);
    QJsonObject handleLegacyAdoptionStatus();
    QJsonObject handleLegacyAdoptionRun(const QJsonObject &args);
    QJsonObject handleUiLegacySettingsExport();

    QJsonObject radioStatusJson() const;
    QJsonObject backfillStatusJson() const;
    QJsonObject stopAfterStatusJson() const;
    QJsonObject rankingConfigJson() const;
    QJsonObject audioProfileJson(const QVector<AudioDeviceControl::DeviceState> &directDevices) const;
    QJsonObject serializeScrobbleDestination(const ScrobbleDestination &d, int queuedCount, int sentCount,
                                             bool offline) const;
    QString scrobbleDestinationKind(const ScrobbleDestination &d) const;
    QString scrobbleDestinationUsername(const ScrobbleDestination &d) const;
    QJsonArray collectExclusionsJson() const;
    void replyWithLibraryRoots(IpcServer::Reply reply);
    void replyWithGenreCurationStatus(IpcServer::Reply reply);
    void replyWithCheckpointsList(const QString &folderOverride, IpcServer::Reply reply);
    QJsonObject serializeTrack(const Track &track, int index = -1) const;
    bool parseTracksOrPathsArg(const QJsonObject &args, QVector<Track> &out, QString &errOut) const;

    AppCore &m_core;
    muzaiten::native::EventLoop *m_loop = nullptr;
    bool m_signalsWired = false;
    bool m_shuttingDown = false;

    enum class LibraryReadKind : int { Artists = 0, Albums = 1, Tracks = 2, TrackSource = 3 };
    struct LibraryReadSlot {
        std::shared_ptr<muzaiten::native::AliveGuard> guard;
        Async::Revision revision = 0;
    };
    std::pair<muzaiten::native::AliveToken, Async::Revision> acquireLibraryReadSlot(LibraryReadKind kind);
    void flushLibraryChanged();
    void scheduleIdleMemoryTrim();
    void performIdleMemoryTrim();

    // Headless LibraryReader (lazy).
    std::unique_ptr<LibraryReader> m_libraryReader;
    quint64 m_libraryRevision = 1;
    quint64 m_playlistsRevision = 1;
    muzaiten::native::NativeTimer m_libraryChangedTimer;
    muzaiten::native::NativeTimer m_idleMemoryTrimTimer;
    bool m_libraryChangedPending = false;
    bool m_deferredSearchRebuildAfterScan = false;
    QHash<QPair<quint64, int>, LibraryReadSlot> m_libraryReadSlots;

    // Resident SearchWorker (lazy).
    struct SearchRunner {
        muzaiten::native::EventLoop loop;
        std::unique_ptr<Search::SearchWorker> worker;
        std::jthread thread;
        std::function<void()> onExit;
    };
    std::shared_ptr<SearchRunner> m_searchRunner;
    Search::SearchWorker *m_searchWorker = nullptr;
    SearchIndexState m_searchState = SearchIndexState::Cold;
    int m_indexedTracks = 0;
    QString m_searchLastError;
    quint64 m_nextSearchQueryId = 1;
    QVector<PendingSearchRequest> m_pendingSearchQueries;

    // Pure Qt-free C++20 ArtworkStore (lazy).
    void deliverLocalArtworkChanges();
    void removeLocalArtworkWatch();
    std::unique_ptr<muzaiten::artwork::ArtworkStore> m_artworkStore;
    int m_localArtworkFd = -1;
    quint64 m_artworkGeneration = 1;
    quint64 m_nextArtworkToken = 1;
    quint64 m_artworkTurn = 0;
    bool m_pumpingArtwork = false;
    QHash<QStringList, std::weak_ptr<ArtworkVersion>> m_artworkVersions;
    QHash<quint64, PendingExtensionArtworkRequest> m_activeCatalogueArtwork;
    QVector<PendingExtensionArtworkRequest> m_queuedCatalogueArtwork;
    QString m_currentArtworkTrackIdentity;
    QString m_currentArtworkKey;
    QString m_currentArtworkPath;
    QSet<QString> m_localArtworkMisses;
    QSet<QString> m_extensionArtworkMisses;
    QHash<QString, int> m_legacyArtworkDedupCounts;
    QHash<quint64, ClientArtworkSyncState> m_artworkSyncClients;
    muzaiten::runtime::ArtworkTelemetry m_telemetry;
    QHash<quint64, ClientTelemetryState> m_clientTelemetryStates;
    muzaiten::native::NativeTimer m_artworkSyncDwellTimer;
    muzaiten::native::NativeTimer m_artworkReadyCoalesceTimer;
    bool m_flushingArtworkReadyQueues = false;
    std::optional<muzaiten::domain::CoreStore> m_artworkSyncCoreReader;
    QString m_artworkSyncCoreFilePath;
    std::string m_artworkSyncCoreGeneration;

    // Bounded low-priority post-delivery artwork signing & batched Core crystallization.
    static constexpr std::size_t kMaxArtworkSignQueue = 256;
    static constexpr std::size_t kMaxArtworkSignBytes = 32 * 1024 * 1024;
    std::size_t m_artworkSignQueuedBytes = 0;
    quint64 m_artworkEvidenceEpoch = 1;
    quint64 m_nextArtworkOriginal = 0;
    muzaiten::native::LruCache<quint64, std::vector<std::uint8_t>> m_artworkOriginals{kMaxArtworkSignBytes};
    muzaiten::native::LruCache<ArtworkSubject, ArtworkEvidenceSource, ArtworkSubjectHash> m_artworkEvidenceSources{1024};
    muzaiten::native::LruCache<ArtworkSubject, std::string, ArtworkSubjectHash> m_originalRecoveryAttempts{512};
    muzaiten::native::LruCache<QString, qint64> m_deferredArtworkSigns{1024};
    muzaiten::native::LruCache<QString, ArtworkSignJob> m_localArtworkSources{1024};
    QSet<QString> m_localArtworkEvidenceLookups;
    static constexpr int kArtworkObservationFlushDelayMs = 250;
    static constexpr std::size_t kArtworkObservationImmediateThreshold = 32;
    mutable std::mutex m_artworkSignMutex;
    std::condition_variable m_artworkSignCv;
    std::deque<ArtworkSignJob> m_artworkSignQueue;
    bool m_artworkSignStopping = false;
    std::thread m_artworkSignWorker;
    std::shared_ptr<muzaiten::artwork::ArtworkSignerClient> m_artworkSigner;
    QSet<QString> m_inFlightArtworkSignKeys;
    QSet<QString> m_submittedArtworkSignKeys;
    std::deque<PendingArtworkObservation> m_pendingArtworkObservations;
    muzaiten::native::NativeTimer m_artworkObservationFlushTimer;
    bool m_artworkObservationSubmitInFlight = false;
    bool m_artworkScanHoldbackOverride = false;
    std::string m_artworkSignerBinOverride;

    // Last observed scan state for library-scan-status.
    std::optional<ScanProgress> m_lastScanProgress;
    std::optional<ScanOutcome> m_lastScanOutcome;

    // Last published playback timebase/duration for deduplicating playback deltas.
    std::optional<muzaiten::TimebaseSnapshot> m_lastPublishedTimebase;
    qint64 m_lastPublishedDurationMs = -1;

    // Per-client open extension catalogue routes.
    struct ClosedCatalogueRouteError {
        Async::Error error;
        qint64 closedAtMs = 0;
    };
    QHash<QString, CatalogueRouteState> m_catalogueRoutes;
    QString m_openingCatalogueRoute;
    std::optional<Async::Error> m_openingCatalogueError;
    QHash<QString, ClosedCatalogueRouteError> m_closedCatalogueErrors;

    // Per-client extension sign-in owners keyed by (clientId, extensionId).
    QHash<QPair<quint64, QString>, QString> m_clientSignInOwners;

    // Scrobbler runtime error/test tracking (non-secret status strings only).
    QHash<QString, QString> m_scrobbleLastErrors;
    QHash<QString, QString> m_scrobbleHealth;
    QHash<QString, QString> m_scrobbleLastTestStatus;
    quint64 m_nextScrobbleTestId = 1;
    std::function<void()> m_supersedeLastFmAuth;

    // Semantic label for the active stop-after mode ("off", "current", "count",
    // "album", "end", "minutes").
    QString m_stopAfterModeLabel = QStringLiteral("off");

    // Monotonic notice sequence and playback-failure deduplication state.
    quint64 m_nextNoticeId = 0;
    QString m_lastPublishedStallReason;
    QString m_lastPublishedStalledOccurrence;
    QString m_lastPublishedFailedInstanceId;
    QString m_lastPublishedFailedMessage;
    muzaiten::native::ScopedConnection m_ipcDisconnectedConn;
    muzaiten::native::ScopedConnection m_ipcOutboundDrainedConn;
    std::vector<muzaiten::native::ScopedConnection> m_nativeConns;
    muzaiten::native::AliveGuard m_alive;
};
