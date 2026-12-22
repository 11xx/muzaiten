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
#include "native/Json.h"
#include "native/LruCache.h"
#include "search/SearchWorker.h"

#include <QHash>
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
    static muzaiten::native::Json v2Capabilities();
    static QString artworkKeyForTrack(const Track &track);
    static QString artworkTokenForAlbum(const QString &representativeDir, const QString &representativePath,
                                        const QString &selectionKey);
    static muzaiten::native::Json trackToJson(const Track &track, int index = -1, const TrackJsonContext *ctx = nullptr);

    void addTrackNavigation(muzaiten::native::Json &json, const Track &track) const;
    void addQueueTrackIndicators(muzaiten::native::Json &json, const Track &track, int row,
                                 int current, int playNextEnd) const;
    void wireSignals();
    void onCoreCatalogueBound();
    void notifyExtensionArtworkBound(const QString &uri, const QString &owner);
    void beginShutdown(std::function<void()> done);

    // Returns std::nullopt when `command` is not handled by the v2 surface.
    // Returns an empty Json object when the reply was deferred via IpcServer.
    std::optional<muzaiten::native::Json> dispatch(const QString &command, const muzaiten::native::Json &args,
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
        QVector<muzaiten::native::Json> readyQueue;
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
            void finish(const muzaiten::native::Json &result) {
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

    muzaiten::native::Json buildArtworkMissReply(const QString &missStatus,
                                                 bool isCurrentTrack, const QString &currentTrackIdentity);
    muzaiten::native::Json buildArtworkStoreReply(const muzaiten::artwork::ResolveResult &res,
                                                  const QString &delivery,
                                                  bool isCurrentTrack, const QString &currentTrackIdentity,
                                                  QString *cacheKeyOut = nullptr,
                                                  QString *pathOut = nullptr);
    muzaiten::native::Json buildArtworkStatusJson(const muzaiten::artwork::StoreStatus &st) const;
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
    void onArtworkSyncJobCompleted(const Flight &flight, const muzaiten::native::Json &resultItem);
    void enqueueArtworkReadyItem(quint64 clientId, muzaiten::native::Json item);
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
    muzaiten::native::Json requestCataloguePage(const muzaiten::native::Json &args, ExtensionCatalogue::Query query);
    muzaiten::native::Json serializeCatalogueResult(const QString &routeId, quint64 serial,
                                                    const ExtensionCatalogue::Result &res) const;
    void onClientDisconnected(quint64 clientId);
    void onClientOutboundDrained(quint64 clientId);
    static bool pathOverlapsProfile(const QString &candidatePath, const AppPaths::Profile &profile);
    void closeAllCatalogueRoutes();
    void cancelClientSignIns(quint64 clientId);
    void cancelAllSignIns();
    void pruneClosedCatalogueErrors(qint64 nowMs);
    muzaiten::native::Json closedCatalogueRouteError(const QString &routeId);
    muzaiten::native::Json extensionVaultStatusJson() const;

    void publishDomainEvent(const QString &domain, const QStringList &changedKeys,
                            const muzaiten::native::Json &extra = muzaiten::native::Json::object());

    // Command family handlers.
    muzaiten::native::Json handleLibraryArtists(const muzaiten::native::Json &args);
    muzaiten::native::Json handleLibraryAlbums(const muzaiten::native::Json &args);
    muzaiten::native::Json handleLibraryTracks(const muzaiten::native::Json &args);
    muzaiten::native::Json handleLibraryTrackDetails(const muzaiten::native::Json &args);
    muzaiten::native::Json handleLibraryRootsList();
    muzaiten::native::Json handleLibraryRootsAdd(const muzaiten::native::Json &args);
    muzaiten::native::Json handleLibraryRootsRemove(const muzaiten::native::Json &args);
    muzaiten::native::Json handleLibraryLinkRootsList();
    muzaiten::native::Json handleLibraryLinkRootsApply(const muzaiten::native::Json &args);
    muzaiten::native::Json handleMpdSource(const muzaiten::native::Json &args);
    muzaiten::native::Json handleRemoveMissing();
    muzaiten::native::Json handleLibraryScanConfig(const muzaiten::native::Json &args);
    muzaiten::native::Json handleLibraryScanStart(const muzaiten::native::Json &args);
    muzaiten::native::Json handleLibraryScanStatus();
    muzaiten::native::Json handleLibraryScanCancel();
    muzaiten::native::Json handleLibraryScanResume();
    muzaiten::native::Json handleLibraryScanDiscard();

    muzaiten::native::Json handleSearchQuery(const muzaiten::native::Json &args, bool legacyShape);
    muzaiten::native::Json handleSearchStatus();
    muzaiten::native::Json handleSearchRebuild();

    muzaiten::native::Json handleArtworkResolve(const muzaiten::native::Json &args);
    muzaiten::native::Json handleArtworkSync(const muzaiten::native::Json &args);
    muzaiten::native::Json handleArtworkCacheStatus();
    muzaiten::native::Json handleArtworkCacheSetBudget(const muzaiten::native::Json &args);
    muzaiten::native::Json handleArtworkCacheClear();

    muzaiten::native::Json handleDebugTelemetryStatus();
    muzaiten::native::Json handleDebugTelemetrySet(const muzaiten::native::Json &args);
    muzaiten::native::Json handleDebugTelemetryClientState(const muzaiten::native::Json &args);
    muzaiten::native::Json handleDebugTelemetryExplainArtwork(const muzaiten::native::Json &args);

    muzaiten::native::Json handleQueuePlayNext(const muzaiten::native::Json &args, const QString &effectiveActor);
    muzaiten::native::Json handleQueueDeduplicate(const QString &effectiveActor);
    muzaiten::native::Json handleQueueCollapsePlayNext();
    muzaiten::native::Json handleQueueSetAutoplay(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueueSetAutoplaySource(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueuePlayConfig(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueueSetLiveMirror(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueueLoadMore(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueuePlaylistDiff(const muzaiten::native::Json &args, const QString &actor = {}, bool edit = false);
    muzaiten::native::Json handleObservedDiff(const muzaiten::native::Json &args, const QString &actor = {});
    muzaiten::native::Json queueRemoteDestinations(const QVector<Track> &tracks) const;
    muzaiten::native::Json writableRemoteDestinations() const;
    struct RemoteReview;
    std::shared_ptr<RemoteReview> m_remoteReview;
    std::weak_ptr<void> m_remoteRequest;
    muzaiten::native::Json handleQueuePlaylistRemote(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueuePlaylistSync(const muzaiten::native::Json &args, const QString &effectiveActor);
    muzaiten::native::Json handleStopAfterStatus();
    muzaiten::native::Json handleStopAfterSet(const muzaiten::native::Json &args);
    muzaiten::native::Json handleShufflePercent(const muzaiten::native::Json &args);

    muzaiten::native::Json handlePlaybackSpectrum(const muzaiten::native::Json &args);
    muzaiten::native::Json handleAudioProfileStatus();
    muzaiten::native::Json handleAudioProfileSet(const muzaiten::native::Json &args);
    muzaiten::native::Json handleAudioDeviceTakeover(const muzaiten::native::Json &args);
    muzaiten::native::Json handleAudioDeviceRelease(const muzaiten::native::Json &args);
    muzaiten::native::Json handlePlaybackResumeStatus();
    muzaiten::native::Json handlePlaybackResumeApply(const muzaiten::native::Json &args);

    bool shouldAutoObservePlaylist(const ExtensionCatalogue::Result &result,
                                   const muzaiten::native::Json &payload) const;
    muzaiten::native::Json observeCatalogueResult(const muzaiten::native::Json &result, QString *errorOut = nullptr);
    muzaiten::native::Json handleObservedPlaylists(const muzaiten::native::Json &args, const QString &actor);
    muzaiten::native::Json handlePlaylistsList(const muzaiten::native::Json &args);
    muzaiten::native::Json handlePlaylistTracks(const muzaiten::native::Json &args);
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
    static bool parsePlaylistAddInputs(const muzaiten::native::Json &args, QVector<PlaylistTrackInput> &out, QString &errorOut);
    ResolvedPlaylistExtensionCandidate buildExtensionPlaylistCandidate(const PlaylistTrackInput &input) const;
    void resolveCorePlaylistInputs(QVector<PlaylistTrackInput> inputs,
        std::function<void(QVector<Track>, std::optional<std::uint64_t>, bool admittedExtension)> done,
        std::function<void(muzaiten::native::Json)> reject);
    bool resolveLegacyPlaylistInputs(const QVector<PlaylistTrackInput> &inputs, bool strictLocalFiles,
        QVector<Track> &out, QString &errorOut) const;
    muzaiten::native::Json enrichObservedAddArgs(const muzaiten::native::Json &args) const;

    void readPlaylistAlbums(const muzaiten::native::Json &args, bool create,
        std::function<void(const QVector<Track> &, std::optional<std::uint64_t>)> apply,
        IpcServer::Reply reject);
    muzaiten::native::Json handlePlaylistCreate(const muzaiten::native::Json &args);
    muzaiten::native::Json handlePlaylistRename(const muzaiten::native::Json &args);
    muzaiten::native::Json handlePlaylistDelete(const muzaiten::native::Json &args);
    muzaiten::native::Json handlePlaylistEdit(const QString &command, const muzaiten::native::Json &args, const QString &actor);
    muzaiten::native::Json handlePlaylistPlayOrEnqueue(const muzaiten::native::Json &args, bool play, const QString &effectiveActor);
    muzaiten::native::Json handlePlaylistImportFile(const muzaiten::native::Json &args);

    struct PlaylistImportPreview {
        QString token;
        QString name;
        QString comment;
        bool exactOnly = false;
        QVector<PlaylistItem> items;
        muzaiten::native::Json rows = muzaiten::native::Json::array();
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
    void commitPlaylistImport(PlaylistImportPreview preview, const muzaiten::native::Json &overrides, IpcServer::Reply reply);
    muzaiten::native::Json handleQueueSnapshotsList();
    muzaiten::native::Json handleQueueSnapshotTracks(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueueSnapshotRestore(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueueSnapshotSaveAs(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueueSnapshotsRemove(const muzaiten::native::Json &args);

    muzaiten::native::Json handleFilesRoots();
    muzaiten::native::Json handleFilesList(const muzaiten::native::Json &args);
    muzaiten::native::Json handleFilesImportDirectory(const muzaiten::native::Json &args);

    muzaiten::native::Json handleHistoryList(const muzaiten::native::Json &args);
    muzaiten::native::Json handleHistoryStats();
    void uploadScrobbleBacklog(const QStringList &ids);
    muzaiten::native::Json handleHistoryScrobbleSelected(const muzaiten::native::Json &args);
    muzaiten::native::Json handleHistoryForgetBehavior(const muzaiten::native::Json &args);
    muzaiten::native::Json handleScrobblersStatus();
    muzaiten::native::Json handleScrobblersSetOffline(const muzaiten::native::Json &args);
    muzaiten::native::Json handleScrobblersSetThreshold(const muzaiten::native::Json &args);
    muzaiten::native::Json handleScrobblerCredentialAction(const muzaiten::native::Json &args);
    muzaiten::native::Json handleScrobblerRetryPending(const muzaiten::native::Json &args);
    muzaiten::native::Json handleScrobblerClearBacklog(const muzaiten::native::Json &args);
    muzaiten::native::Json handleScrobblerSetEnabled(const muzaiten::native::Json &args);
    muzaiten::native::Json handleScrobblerAdd(const muzaiten::native::Json &args);
    muzaiten::native::Json handleScrobblerRemove(const muzaiten::native::Json &args);
    muzaiten::native::Json handleScrobblerCredentialsSet(const muzaiten::native::Json &args);
    muzaiten::native::Json handleScrobblerTest(const muzaiten::native::Json &args);
    muzaiten::native::Json handleScrobblerLastFmAuthBegin(const muzaiten::native::Json &args);
    muzaiten::native::Json handleScrobblerBackfillStart(const muzaiten::native::Json &args);
    muzaiten::native::Json handleScrobblerBackfillCancel();
    muzaiten::native::Json handleScrobblerBackfillReset(const muzaiten::native::Json &args);

    muzaiten::native::Json handleRatingTagsSync(const muzaiten::native::Json &args);
    muzaiten::native::Json handleRatingReview(const muzaiten::native::Json &args, bool resolve);
    muzaiten::native::Json handlePersonalAnnotation(const muzaiten::native::Json &args, bool resolve, bool clearRating = false);
    muzaiten::native::Json handleDuplicateCopies(const muzaiten::native::Json &args, bool edit);
    muzaiten::native::Json handleRateAlbum(const muzaiten::native::Json &args);
    muzaiten::native::Json handleTrackFlagsGet(const muzaiten::native::Json &args);
    muzaiten::native::Json handleTrackFlagsSet(const muzaiten::native::Json &args);

    muzaiten::native::Json handleExtensionCatalogueOpen(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionCatalogueBrowse(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionCatalogueSearch(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionCatalogueDetail(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionCatalogueClose(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionCatalogueAction(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionCatalogueDirectAction(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionAccountsList(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionAccountSwitch(const muzaiten::native::Json &args);

    muzaiten::native::Json handleExtensionManagementOptions(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionCapabilityGrant(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionSettingsGet(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionSettingsSet(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionCredentialsCopy(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionSignInBegin(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionSignInView(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionSignInAnswer(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionSignInLaunch(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionSignInCancel(const muzaiten::native::Json &args);

    muzaiten::native::Json handleExtensionVaultStatus();
    muzaiten::native::Json handleExtensionVaultSelectBackend(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionVaultOpen(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionVaultLock();

    const Track *navigationTrack(const muzaiten::native::Json &args) const;
    muzaiten::native::Json handleTrackEntityDetail(const muzaiten::native::Json &args);
    muzaiten::native::Json handleExtensionRadioStart(const muzaiten::native::Json &args, const QString &actor);
    muzaiten::native::Json handleRadioStatus();
    muzaiten::native::Json handleRadioToggle(const muzaiten::native::Json &args);
    muzaiten::native::Json handleRadioRefresh(const muzaiten::native::Json &args);
    muzaiten::native::Json handleRadioConfigSet(const muzaiten::native::Json &args);
    muzaiten::native::Json handleRadioProfileEdit(const muzaiten::native::Json &args);
    muzaiten::native::Json handleRadioProfileExchange(const muzaiten::native::Json &args);
    muzaiten::native::Json handleRadioProfilesList();
    muzaiten::native::Json handleRadioProfileSelect(const muzaiten::native::Json &args);
    muzaiten::native::Json handleRadioProfileUndo();
    muzaiten::native::Json handleRadioProfileRedo();
    muzaiten::native::Json handleTasteProfileStatus();
    muzaiten::native::Json handleTasteProfileExclude(const muzaiten::native::Json &args);
    muzaiten::native::Json handleRankingConfigGet();
    muzaiten::native::Json handleRankingConfigSet(const muzaiten::native::Json &args);
    muzaiten::native::Json handleGenreCurationStatus();
    muzaiten::native::Json handleGenreCurationSet(const muzaiten::native::Json &args);

    QString m_mpdNotice;
    QString m_semanticModelNotice;
    quint64 m_semanticStatusSerial = 0;
    muzaiten::native::Json handleSemanticProvider(const muzaiten::native::Json &args, bool download);
    muzaiten::native::Json handleAnalysisSemanticConfig(const muzaiten::native::Json &args);
    muzaiten::native::Json handleAnalysisStatus();
    muzaiten::native::Json handleAnalysisStart(const muzaiten::native::Json &args);
    muzaiten::native::Json handleAnalysisCancel();
    muzaiten::native::Json handleSemanticSearchStatus();
    muzaiten::native::Json handleSemanticSearchQuery(const muzaiten::native::Json &args);

    muzaiten::native::Json handleCheckpointsList(const muzaiten::native::Json &args);
    muzaiten::native::Json handleCheckpointRestore(const muzaiten::native::Json &args);
    muzaiten::native::Json handleRecoveryFolderSet(const muzaiten::native::Json &args);
    muzaiten::native::Json handleLegacyAdoptionStatus();
    muzaiten::native::Json handleLegacyAdoptionRun(const muzaiten::native::Json &args);
    muzaiten::native::Json handleUiLegacySettingsExport();

    muzaiten::native::Json radioStatusJson() const;
    muzaiten::native::Json backfillStatusJson() const;
    muzaiten::native::Json stopAfterStatusJson() const;
    muzaiten::native::Json rankingConfigJson() const;
    muzaiten::native::Json audioProfileJson(const QVector<AudioDeviceControl::DeviceState> &directDevices) const;
    muzaiten::native::Json serializeScrobbleDestination(const ScrobbleDestination &d, int queuedCount, int sentCount,
                                                        bool offline) const;
    QString scrobbleDestinationKind(const ScrobbleDestination &d) const;
    QString scrobbleDestinationUsername(const ScrobbleDestination &d) const;
    muzaiten::native::Json collectExclusionsJson() const;
    void replyWithLibraryRoots(IpcServer::Reply reply);
    void replyWithGenreCurationStatus(IpcServer::Reply reply);
    void replyWithCheckpointsList(const QString &folderOverride, IpcServer::Reply reply);
    muzaiten::native::Json serializeTrack(const Track &track, int index = -1) const;
    bool parseTracksOrPathsArg(const muzaiten::native::Json &args, QVector<Track> &out, QString &errOut) const;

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
