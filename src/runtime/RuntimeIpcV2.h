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
#include "native/Json.h"
#include "native/LruCache.h"
#include "playback/AudioDeviceControl.h"
#include "runtime/ArtworkTelemetry.h"
#include "runtime/ScanService.h"
#include "scrobble/ScrobbleDestination.h"
#include "search/SearchWorker.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace muzaiten::artwork { class ArtworkSignerClient; }
namespace muzaiten::domain { class CorePath; class CoreStore; }

class ServiceRoutingTable;
class AppCore;
class LibraryReader;
struct FilesListing;
struct FilesListingRequest;
using FilesListingPtr = std::shared_ptr<const FilesListing>;
template <class Result> class StorageWorker;

// Hosts the runtime IPC v2 command surface, resident headless subsystems
// (LibraryReader, SearchWorker, ArtworkCache), and per-client extension
// catalogue routes on the AppCore runtime thread.
class RuntimeIpcV2 final {
    friend class RuntimeIpcV2Test;

public:
    struct TrackJsonContext {
        const std::unordered_set<std::string> *radioPickPaths = nullptr;
        const std::unordered_set<std::string> *neverRadioPaths = nullptr;
        const std::unordered_set<std::string> *noLearnPaths = nullptr;
        const std::unordered_map<std::string, std::string> *preferences = nullptr;
        const std::unordered_set<std::string> *generatedOccurrenceIds = nullptr;
        const AppCore *core = nullptr;
    };

    explicit RuntimeIpcV2(AppCore &core);
    ~RuntimeIpcV2();

    RuntimeIpcV2(const RuntimeIpcV2 &) = delete;
    RuntimeIpcV2 &operator=(const RuntimeIpcV2 &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    static constexpr int kProtocolVersion = 2;
    static muzaiten::native::Json v2Capabilities();
    static std::string artworkKeyForTrack(const Track &track);
    static std::string artworkTokenForAlbum(const std::string &representativeDir, const std::string &representativePath,
                                            const std::string &selectionKey);
    static muzaiten::native::Json trackToJson(const Track &track, int index = -1, const TrackJsonContext *ctx = nullptr);

    void addTrackNavigation(muzaiten::native::Json &json, const Track &track) const;
    void addQueueTrackIndicators(muzaiten::native::Json &json, const Track &track, int row,
                                 int current, int playNextEnd) const;
    void wireSignals();
    void onCoreCatalogueBound();
    void notifyExtensionArtworkBound(const std::string &uri, const std::string &owner);
    void beginShutdown(std::function<void()> done);

    // Returns std::nullopt when `command` is not handled by the v2 surface.
    // Returns an empty Json object when the reply was deferred via IpcServer.
    std::optional<muzaiten::native::Json> dispatch(const std::string &command, const muzaiten::native::Json &args,
                                                   const std::string &effectiveActor, std::uint64_t effectiveCommandId);

    void notifyRatingChanged(const std::string &path, int effectiveRating, const std::string &recordingSubject = {},
                             const std::string &extensionConnectionId = {});
    void notifyCoreRatingsChanged();
    void notifyLibraryChanged();
    void notifyPlaylistsChanged();
    void scheduleCorePlaylistCacheWarmup();
    std::uint64_t corePlaylistsListCacheHitsForTest() const noexcept { return m_corePlaylistsListCacheHits; }
    std::uint64_t corePlaylistTracksCacheHitsForTest() const noexcept { return m_corePlaylistTracksCacheHits; }
    std::uint64_t corePlaylistsWorkerCallsForTest() const noexcept { return m_corePlaylistsWorkerCalls; }
    std::size_t corePlaylistTracksCacheEntriesForTest() const noexcept { return m_corePlaylistTracksCache.size(); }
    void setCorePlaylistTracksCacheByteLimitForTest(std::size_t bytes) noexcept { m_corePlaylistTracksByteLimit = bytes; }
    bool isCorePlaylistsListCacheWarmForTest() const noexcept { return m_corePlaylistsListCache.has_value(); }
    void notifyCurrentTrackChanged(const Track &track);
    void notifyCurrentTrackUpdated(const Track &track);
    void notifyDurationChanged(std::int64_t durationMs);

    std::string currentArtworkKey() const;
    std::string currentArtworkPath() const;
    std::string telemetrySessionId() const { return m_telemetry.sessionId(); }
    bool debugTelemetryEnabled() const { return m_telemetry.enabled(); }
    bool isIdleMemoryTrimTimerActiveForTest() const;
    std::optional<Track> findCachedExtensionTrack(const std::string &uri, const std::string &connectionId = {}) const;
    std::vector<Track> findCachedExtensionTracks(const std::string &uri, const std::string &connectionId = {}) const;

private:
    enum class SearchIndexState { Cold, Loading, Ready, Refreshing, Error };

    struct PendingSearchRequest {
        std::uint64_t queryId = 0;
        std::string query;
        bool fuzzy = false;
        int offset = 0;
        int limit = 100;
        bool includeSpans = true;
        bool legacyShape = false;
        // The client matches replies by position, so none may overtake another.
        bool ordered = false;
        IpcServer::Reply reply;
    };

    // Requests sharing a subject version may deliver different rendition tiers.
    // A replacement invalidates every outstanding callback for the prior version.
    struct ArtworkVersion {
        std::string ref;
        std::string sha;
        bool provisional = false;
        bool current = true;
        int publishedTier = 0;
        struct Descriptor {
            std::string ref, sha;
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
        std::string extensionId;
        std::string connectionId;
        std::string artworkRef;
        std::string sha256;
        std::string routeId;
        std::string artworkHandle;
        std::uint64_t catalogueSerial = 0;
        bool catalogueDetail = false;
        int tier = 256;
        bool allowNowPlaying1024 = false;
        muzaiten::artwork::Priority priority = muzaiten::artwork::Priority::Viewport;
        std::string negativeCacheKey;
        std::string delivery;
        bool forceCheck = false;
        bool isCurrentTrack = false;
        std::string currentTrackIdentity;
        IpcServer::Reply reply;
        std::uint64_t syncClientId = 0;
        std::string syncKey;
        std::string recordingId;
        std::string releaseId;
        std::string listingId;
        std::string corePaletteHex;
        std::string corePlaceholderHex;
        std::string subjectUri;
        std::string mediaItem;
        std::string subjectConnectionId;
        bool subjectProvisional = false;
        bool isAccountAvatar = false;
        Flight flight = {};
        Version version = {};
        std::uint64_t epoch = 0;
        std::string transport = {};
        std::string requestedRef = {};
        bool requestedProvisional = false;
        std::string evidenceDigest = {};
    };

    struct ArtworkSyncItem {
        std::int64_t generation = -1;
        Version version;
        std::string transport;
        std::string key;
        std::string source;
        bool isCurrentTrack = false;
        std::string currentTrackIdentity;
        muzaiten::artwork::Priority priority = muzaiten::artwork::Priority::Viewport;
        int tier = 256;
        bool allowNowPlaying1024 = false;
        bool resident = false;
        bool forceCheck = false;
        std::string contentId;
        std::string directory;
        std::string filePath;
        std::string mediaUri;
        std::string extensionId;
        std::string connectionId;
        std::string artworkRef;
        std::string sha256;
        std::string subjectUri;
        std::string mediaItem;
        std::string subjectConnectionId;
        bool subjectProvisional = false;
        bool isAccountAvatar = false;
        bool metaCacheFilled = false;
        bool metaCacheBlockedByPin = false;
        std::string routeId;
        std::string artworkHandle;
        std::uint64_t catalogueSerial = 0;
        bool catalogueDetail = false;
        std::string recordingId;
        std::string releaseId;
        std::string listingId;
        bool preferRelease = true;
        bool isCoreFallbackLocal = false;
        std::string corePaletteHex;
        std::string corePlaceholderHex;
        std::string coreContentId;
        std::string negativeCacheKey;
        std::string storeDedupKey;
    };

    using ArtworkSubject = std::pair<std::string, std::string>;
    struct ArtworkSubjectHash {
        std::size_t operator()(const ArtworkSubject &s) const noexcept
        {
            const std::size_t h1 = std::hash<std::string>{}(s.first);
            const std::size_t h2 = std::hash<std::string>{}(s.second);
            return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
        }
    };
    struct ArtworkEvidenceSource {
        std::uint64_t original = 0;
        std::string digest;
        std::string ref;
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
        std::uint64_t epoch = 0;
        std::uint64_t generation = 0;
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
        std::string dedupKey;
        bool singleRetry = false;
        std::shared_ptr<const ArtworkSignJob> proof;
    };

    struct CoreArtworkLookup {
        bool resolved = false;
        muzaiten::artwork::ProbeResult warmHit;
        bool warmHitIsExtension = false;
        std::string fallbackLocalPath;
        std::string paletteHex;
        std::string placeholderHex;
        std::string contentId;
    };

    struct DesiredArtworkEntry {
        ArtworkSyncItem item;
        std::int64_t firstSeenMs = 0;
        bool admitted = false;
        bool completed = false;
        Flight flight;
        std::int64_t demandUs = 0;
        std::int64_t admissionUs = 0;
        std::int64_t dispatchUs = 0;
        bool sameDemand(const ArtworkSyncItem &next) const;
    };

    struct ClientArtworkSyncState {
        std::uint64_t clientId = 0;
        std::int64_t lastSyncAtMs = 0;
        std::int64_t reportedIdleMs = 0;
        std::unordered_map<std::string, DesiredArtworkEntry> desired;
        std::unordered_map<std::string, std::string> localDirectories;
        std::vector<std::string> rank;
        std::uint64_t lastTurn = 0;
        std::vector<muzaiten::native::Json> readyQueue;
        bool readyQueueBackpressured = false;
    };

    struct ClientTelemetryRowState {
        int index = -1;
        std::string artKey;
        std::string mediaUri;
        std::string clientStatus;
        std::string clientFallbackKind;
        bool retryFrozen = false;
        bool skippedEmptyRef = false;
    };

    struct ClientTelemetryState {
        std::uint64_t clientId = 0;
        bool reporting = false;
        std::string view;
        std::int64_t updatedMs = 0;
        std::vector<ClientTelemetryRowState> rows;
    };

    struct CatalogueRouteState {
        struct PendingQuery {
            std::uint64_t serial = 0;
            ExtensionCatalogue::Query query;
            std::string accountPin;
            std::vector<IpcServer::Reply> replies;
            bool queued = false;
            bool detail() const { return std::holds_alternative<ExtensionCatalogue::Detail>(query); }
            void finish(const muzaiten::native::Json &result) {
                for (auto &reply : replies) if (reply) reply(result);
            }
        };

        std::string routeId;
        std::uint64_t clientId = 0;
        std::string extensionId;
        std::string destination;
        std::uint64_t nextSerial = 1;
        std::uint64_t initialSerial = 1;
        bool initialConsumed = false;
        bool opening = true;
        std::optional<ExtensionCatalogue::Update> cachedInitialUpdate;
        std::optional<ExtensionCatalogue::Session> lastSession;
        std::uint64_t lastPageSerial = 0;
        std::uint64_t lastDetailSerial = 0;
        Async::RequestId lastPageRequestId = 0;
        Async::RequestId lastDetailRequestId = 0;
        std::optional<ExtensionCatalogue::Result> lastPageResult;
        std::optional<ExtensionCatalogue::Result> lastDetailResult;
        ExtensionCatalogue::Query pageQuery;
        ExtensionCatalogue::Detail detailQuery{};
        std::string observedRevision;
        std::vector<PendingQuery> pending;
        struct CatalogueArtworkMeta {
            std::string subjectUri;
            std::string mediaItem;
            std::string subjectConnectionId;
            bool subjectProvisional = false;
        };
        std::unordered_map<std::string, CatalogueArtworkMeta> pageArtworkMeta;
        std::unordered_map<std::string, CatalogueArtworkMeta> detailArtworkMeta;
        void rebuildArtworkMeta(bool detail);
        void supersede(bool detailOnly);
        const ExtensionCatalogue::Artwork *artwork(const std::string &handle, bool detail) const;
        const ExtensionCatalogue::Item *artworkItem(const std::string &handle, bool detail) const;
        CatalogueArtworkMeta artworkMeta(const std::string &handle, bool detail) const;
    };

    LibraryReader *ensureLibraryReader();
    Search::SearchWorker *ensureSearchWorker();
    void startSearchWorker();
    // Opens the stored index for the first search once library reads pause.
    void scheduleSearchPreparation();
    void prepareSearch();
    // Follows a change of the library or its ratings.
    void refreshSearchIndex();
    void refreshSearchRanking();
    muzaiten::artwork::ArtworkStore *ensureArtworkStore();

    std::string searchIndexStateName() const;
    void dispatchOrQueueSearch(PendingSearchRequest req);
    void executeSearchRequest(PendingSearchRequest req);
    void flushPendingSearchRequests();

    muzaiten::native::Json buildArtworkMissReply(const std::string &missStatus,
                                                 bool isCurrentTrack, const std::string &currentTrackIdentity);
    muzaiten::native::Json buildArtworkStoreReply(const muzaiten::artwork::ResolveResult &res,
                                                  const std::string &delivery,
                                                  bool isCurrentTrack, const std::string &currentTrackIdentity,
                                                  std::string *cacheKeyOut = nullptr,
                                                  std::string *pathOut = nullptr);
    muzaiten::native::Json buildArtworkStatusJson(const muzaiten::artwork::StoreStatus &st) const;
    bool localArtworkMissCurrent(const std::string &key, const std::string &directory, const std::string &file) const;
    void rememberLocalArtworkMiss(const std::string &key);
    void rememberExtensionArtworkMiss(const std::string &key);
    void publishArtworkUpdatedEvent(const std::string &cacheKey, const std::string &path, bool invalidated,
                                    const std::string &contentId = {}, int tier = 0);
    void resolveExtensionArtworkViaCatalogueOrHelper(PendingExtensionArtworkRequest req);
    bool refreshCatalogueArtwork(PendingExtensionArtworkRequest &req);
    void pumpQueuedCatalogueArtwork();
    void onCatalogueArtworkUpdated(ExtensionArtwork::RouteImage update);
    void failCatalogueArtworkForRoute(const std::string &routeId);
    Async::RequestId resolveExtensionArtworkViaHelper(PendingExtensionArtworkRequest req);
    void ingestExtensionArtworkBytes(PendingExtensionArtworkRequest req,
                                     std::vector<std::uint8_t> encodedBytes,
                                     const std::string &verifiedSha256Hex);
    void trackLegacyArtworkDedupKey(const std::string &dedupKey);
    void releaseLegacyArtworkDedupKey(const std::string &dedupKey);
    Version artworkVersion(const std::string &extension, const std::string &owner, const std::string &subject,
                           const std::string &ref, const std::string &sha, bool provisional, bool force);
    std::string artworkTransport(const std::string &extension) const;
    bool artworkConsumerCurrent(std::uint64_t clientId, const ArtworkSyncItem &item) const;
    bool checkArtworkRequest(PendingExtensionArtworkRequest &req);
    void reconcileAllArtworkSyncQueues(const std::vector<Flight> &droppedJobs);
    void invalidateArtworkSync();
    void markArtworkDispatch(const Flight &flight);
    void pumpArtworkSyncAdmissions();
    void admitArtworkSyncEntry(std::uint64_t clientId, DesiredArtworkEntry &entry);
    void onArtworkSyncJobCompleted(const Flight &flight, const muzaiten::native::Json &resultItem);
    void enqueueArtworkReadyItem(std::uint64_t clientId, muzaiten::native::Json item);
    void flushArtworkReadyQueues();
    bool hasPendingOrActiveHighPriorityArtworkSync() const;
    void syncArtworkSyncDwellTimer(std::int64_t delayMs);
    void cleanupClientArtworkSync(std::uint64_t clientId);
    muzaiten::domain::CoreStore *ensureArtworkSyncCoreReader();
    void resetArtworkSyncCoreReader();

    CoreArtworkLookup resolveArtworkViaCore(muzaiten::domain::CoreStore *coreReader,
                                            const std::string &recordingId,
                                            const std::string &releaseId,
                                            bool preferRelease,
                                            int tier,
                                            bool allowNowPlaying1024,
                                            bool hintsOnly = false,
                                            bool allowLowerTierFallback = false);
    CoreArtworkLookup resolveArtworkViaCoreReadOnly(muzaiten::domain::CoreStore *coreReader,
                                                    const muzaiten::artwork::ArtworkStore *store,
                                                    const std::string &recordingId,
                                                    const std::string &releaseId,
                                                    bool preferRelease,
                                                    int tier,
                                                    bool allowNowPlaying1024,
                                                    bool allowLowerTierFallback = true) const;
    bool isLibraryScanActive() const;
    std::uint64_t retainArtworkOriginal(const PendingExtensionArtworkRequest &req, const std::vector<std::uint8_t> &bytes);
    void acceptExtensionArtwork(const PendingExtensionArtworkRequest &req, const std::string &digest, std::uint64_t original);
    void reconcileExtensionArtwork(const std::string &uri, const std::string &owner, const std::string &digest);
    void recoverArtworkOriginal(const ArtworkSyncItem &item, const muzaiten::artwork::ProbeResult &probe);
    void reconcileLocalArtwork(const std::string &directory, const std::string &path, const std::string &digest,
                               int tier, const muzaiten::artwork::ResolveResult *source = nullptr);
    void resetArtworkEvidence();
    bool artworkProofCurrent(const PendingArtworkObservation &pending);
    void enqueuePostDeliveryArtworkSigning(ArtworkSignJob job);
    void artworkSignWorkerLoop(muzaiten::native::EventLoop *ownerLoop, muzaiten::native::AliveToken guard);
    void releaseArtworkSignKey(const std::string &dedupKey, bool markAccepted = false);
    void onSignedArtworkObservationReady(muzaiten::domain::AdmitArtworkObservation obs,
                                         std::string dedupKey = {},
                                         std::shared_ptr<const ArtworkSignJob> proof = {});
    void maybeFlushSignedArtworkObservations();
    void flushSignedArtworkObservationsNow();
    void shutdownArtworkSigning();

    void onCatalogueUpdated(const ExtensionCatalogue::Update &update);
    muzaiten::native::Json requestCataloguePage(const muzaiten::native::Json &args, ExtensionCatalogue::Query query);
    muzaiten::native::Json serializeCatalogueResult(const std::string &routeId, std::uint64_t serial,
                                                    const ExtensionCatalogue::Result &res) const;
    void onClientDisconnected(std::uint64_t clientId);
    void onClientOutboundDrained(std::uint64_t clientId);
    static bool pathOverlapsProfile(const std::string &candidatePath, const AppPaths::Profile &profile);
    void closeAllCatalogueRoutes();
    void cancelClientSignIns(std::uint64_t clientId);
    void cancelAllSignIns();
    void pruneClosedCatalogueErrors(std::int64_t nowMs);
    muzaiten::native::Json closedCatalogueRouteError(const std::string &routeId);
    muzaiten::native::Json extensionVaultStatusJson() const;

    void giveRecoveryWarning();
    bool publishNotice(const std::string &message, int timeoutMs);
    bool publishDomainEvent(const std::string &domain, const std::vector<std::string> &changedKeys,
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

    muzaiten::native::Json handleQueuePlayNext(const muzaiten::native::Json &args, const std::string &effectiveActor);
    muzaiten::native::Json handleQueueDeduplicate(const std::string &effectiveActor);
    muzaiten::native::Json handleQueueCollapsePlayNext();
    muzaiten::native::Json handleQueueSetAutoplay(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueueSetAutoplaySource(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueuePlayConfig(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueueSetLiveMirror(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueueLoadMore(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueuePlaylistDiff(const muzaiten::native::Json &args, const std::string &actor = {}, bool edit = false);
    muzaiten::native::Json handleObservedDiff(const muzaiten::native::Json &args, const std::string &actor = {});
    muzaiten::native::Json queueRemoteDestinations(const std::vector<Track> &tracks) const;
    muzaiten::native::Json writableRemoteDestinations() const;
    struct RemoteReview;
    std::shared_ptr<RemoteReview> m_remoteReview;
    std::weak_ptr<void> m_remoteRequest;
    muzaiten::native::Json handleQueuePlaylistRemote(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueuePlaylistSync(const muzaiten::native::Json &args, const std::string &effectiveActor);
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
    muzaiten::native::Json observeCatalogueResult(const muzaiten::native::Json &result, std::string *errorOut = nullptr);
    muzaiten::native::Json handleObservedPlaylists(const muzaiten::native::Json &args, const std::string &actor);
    muzaiten::native::Json handlePlaylistsList(const muzaiten::native::Json &args);
    muzaiten::native::Json handlePlaylistTracks(const muzaiten::native::Json &args);
    struct PlaylistTrackInput {
        std::string path;
        std::string extensionConnectionId;
        std::string recordingId;
        std::string listingId;
        std::string title;
        std::string artist;
        std::string album;
        std::int64_t durationMs = 0;
        std::string catalogueRouteId;
        std::uint64_t catalogueSerial = 0;
        std::optional<std::size_t> catalogueRow;
        bool hasCatalogueCoords = false;
        bool catalogueDetail = false;
        bool isExtension = false;
    };
    struct ResolvedPlaylistExtensionCandidate {
        Track track;
        std::optional<ExtensionCatalogue::ObservationSelection> catalogueSelection;
    };
    static bool parsePlaylistAddInputs(const muzaiten::native::Json &args, std::vector<PlaylistTrackInput> &out, std::string &errorOut);
    ResolvedPlaylistExtensionCandidate buildExtensionPlaylistCandidate(const PlaylistTrackInput &input) const;
    void resolveCorePlaylistInputs(std::vector<PlaylistTrackInput> inputs,
        std::function<void(std::vector<Track>, std::optional<std::uint64_t>, bool admittedExtension)> done,
        std::function<void(muzaiten::native::Json)> reject);
    bool resolveLegacyPlaylistInputs(const std::vector<PlaylistTrackInput> &inputs, bool strictLocalFiles,
        std::vector<Track> &out, std::string &errorOut) const;
    muzaiten::native::Json enrichObservedAddArgs(const muzaiten::native::Json &args) const;

    void readPlaylistAlbums(const muzaiten::native::Json &args, bool create,
        std::function<void(const std::vector<Track> &, std::optional<std::uint64_t>)> apply,
        IpcServer::Reply reject);
    muzaiten::native::Json handlePlaylistCreate(const muzaiten::native::Json &args);
    muzaiten::native::Json handlePlaylistRename(const muzaiten::native::Json &args);
    muzaiten::native::Json handlePlaylistDelete(const muzaiten::native::Json &args);
    muzaiten::native::Json handlePlaylistEdit(const std::string &command, const muzaiten::native::Json &args, const std::string &actor);
    muzaiten::native::Json handlePlaylistPlayOrEnqueue(const muzaiten::native::Json &args, bool play, const std::string &effectiveActor);
    muzaiten::native::Json handlePlaylistImportFile(const muzaiten::native::Json &args);

    struct PlaylistImportPreview {
        std::string token;
        std::string name;
        std::string comment;
        bool exactOnly = false;
        std::vector<PlaylistItem> items;
        muzaiten::native::Json rows = muzaiten::native::Json::array();
    };
    struct PlaylistUndoState {
        Playlist playlist;
        std::vector<PlaylistItem> items;
    };
    struct PlaylistUndoEntry {
        PlaylistUndoState before, after;
    };
    struct PlaylistUndoHistory {
        std::vector<PlaylistUndoEntry> undo, redo;
    };
    std::unordered_map<std::uint64_t, PlaylistImportPreview> m_playlistImportPreviews;
    std::map<std::pair<std::string, std::string>, PlaylistUndoHistory> m_playlistHistory;
    std::unordered_set<std::string> m_playlistEditsPending;
    void recordPlaylistStep(const std::string &key, const std::string &actor, PlaylistUndoState oldState,
                            PlaylistUndoState newState, bool undo, bool redo);
    // One step that brings back the entries a saved queue replaced.
    void recordQueueSave(const std::string &key, const std::string &actor, PlaylistUndoState before, PlaylistUndoState after);
    void recordQueueSave(const std::string &coreId, const std::string &actor, const std::vector<std::string> &before,
                         const std::vector<std::string> &after);
    PlaylistUndoState olderPlaylist(std::int64_t id) const;
    void commitPlaylistImport(PlaylistImportPreview preview, const muzaiten::native::Json &overrides, IpcServer::Reply reply);
    muzaiten::native::Json handleQueueSnapshotsList();
    muzaiten::native::Json handleQueueSnapshotTracks(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueueSnapshotRestore(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueueSnapshotSaveAs(const muzaiten::native::Json &args);
    muzaiten::native::Json handleQueueSnapshotsRemove(const muzaiten::native::Json &args);

    muzaiten::native::Json handleFilesRoots();
    muzaiten::native::Json handleFilesList(const muzaiten::native::Json &args);
    struct FilesPage {
        int offset = 0;
        int limit = 0;
        bool pageEntries = false;
    };
    // Completes on the runtime loop. error is set exactly when there is no listing.
    using FilesListingDone = std::function<void(FilesListingPtr listing, std::string error)>;
    void listSystemFiles(const FilesListingRequest &request, FilesListingDone done);
    void listLibraryFiles(const FilesListingRequest &request, bool countChildren, FilesListingDone done);
    muzaiten::native::Json filesPageReply(const FilesListingRequest &request, const FilesListing &listing,
                                          const FilesPage &page) const;
    muzaiten::native::Json handleFilesImportDirectory(const muzaiten::native::Json &args);

    muzaiten::native::Json handleHistoryList(const muzaiten::native::Json &args);
    muzaiten::native::Json handleHistoryStats();
    void uploadScrobbleBacklog(const std::vector<std::string> &ids);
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
    muzaiten::native::Json handleExtensionRadioStart(const muzaiten::native::Json &args, const std::string &actor);
    muzaiten::native::Json handleQueueRadioCancel(const muzaiten::native::Json &args);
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

    std::string m_mpdNotice;
    std::string m_semanticModelNotice;
    std::uint64_t m_semanticStatusSerial = 0;
    muzaiten::native::Json handleSemanticProvider(const muzaiten::native::Json &args, bool download);
    muzaiten::native::Json handleAnalysisSemanticConfig(const muzaiten::native::Json &args);
    std::optional<std::int64_t> countedLibraryTracks() const;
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
    muzaiten::native::Json handleOlderLibraryRemove();
    muzaiten::native::Json handleUiLegacySettingsExport();

    muzaiten::native::Json radioStatusJson() const;
    muzaiten::native::Json backfillStatusJson() const;
    muzaiten::native::Json stopAfterStatusJson() const;
    muzaiten::native::Json rankingConfigJson() const;
    muzaiten::native::Json audioProfileJson(const std::vector<AudioDeviceControl::DeviceState> &directDevices) const;
    muzaiten::native::Json serializeScrobbleDestination(const ScrobbleDestination &d, int queuedCount, int sentCount,
                                                        bool offline) const;
    std::string scrobbleDestinationKind(const ScrobbleDestination &d) const;
    std::string scrobbleDestinationUsername(const ScrobbleDestination &d) const;
    muzaiten::native::Json collectExclusionsJson() const;
    void replyWithLibraryRoots(IpcServer::Reply reply);
    void replyWithGenreCurationStatus(IpcServer::Reply reply);
    void replyWithCheckpointsList(const std::string &folderOverride, IpcServer::Reply reply);
    muzaiten::native::Json serializeTrack(const Track &track, int index = -1) const;
    muzaiten::native::Json serializeTrack(const Track &track, int index,
                                          const std::unordered_map<std::string, std::string> &preferences) const;
    bool parseTracksOrPathsArg(const muzaiten::native::Json &args, std::vector<Track> &out, std::string &errOut) const;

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

    void invalidateCorePlaylistCaches();
    void invalidateCorePlaylistTracksCache();
    void warmCorePlaylistsCache();

    struct CoreFileStatStamp {
        bool exists = false;
        std::uint64_t dev = 0;
        std::uint64_t ino = 0;
        std::int64_t size = 0;
        std::int64_t mtimeSec = 0;
        std::int64_t mtimeNsec = 0;
        bool operator==(const CoreFileStatStamp &) const = default;
    };
    struct CorePlaylistStamp {
        CoreFileStatStamp mainFile;
        CoreFileStatStamp walFile;
        std::uint64_t commitEpoch = 0;
        bool valid() const noexcept { return mainFile.exists; }
        bool operator==(const CorePlaylistStamp &) const = default;
    };
    CorePlaylistStamp currentCorePlaylistStamp() const;

    struct CorePlaylistsListCache {
        std::string generation;
        CorePlaylistStamp stamp;
        std::uint64_t playlistsRevision = 0;
        std::vector<Playlist> playlists;
    };
    struct CorePlaylistTracksSnapshot {
        std::string coreId;
        std::int64_t id = 0;
        std::string generation;
        CorePlaylistStamp stamp;
        std::uint64_t playlistsRevision = 0;
        std::uint64_t libraryRevision = 0;
        std::uint64_t routingEpoch = 0;
        Playlist playlist;
        std::vector<PlaylistItem> items;
        std::unordered_map<std::string, Track> tracks;
        std::int64_t totalDurationMs = 0;
        std::string basis;
        std::size_t bytes = 0;
    };
    // Bytes are the working limit. The entry limit bounds the scan of a cache
    // full of small playlists.
    static constexpr std::size_t kMaxCorePlaylistTrackSnapshots = 32;
    static constexpr std::size_t kMaxCorePlaylistTrackBytes = 64 * 1024 * 1024;
    void retainCorePlaylistTracks(CorePlaylistTracksSnapshot snapshot);

    // Headless LibraryReader (lazy).
    std::unique_ptr<LibraryReader> m_libraryReader;
    // Listings by request, so later pages and revisits skip storage.
    static constexpr std::size_t kMaxFilesListingBytes = 32 * 1024 * 1024;
    muzaiten::native::LruCache<std::string, FilesListingPtr> m_filesListings{kMaxFilesListingBytes};
    std::unique_ptr<StorageWorker<FilesListingPtr>> m_storageWorker;
    // Builds listings from catalogue rows alone. It never touches storage, and
    // shares no thread with jobs that do.
    std::unique_ptr<StorageWorker<FilesListingPtr>> m_catalogueWorker;
    std::uint64_t m_libraryRevision = 1;
    // The number of songs and the library revision it belongs to.
    std::optional<std::pair<std::uint64_t, std::int64_t>> m_countedLibrary;
    std::uint64_t m_playlistsRevision = 1;
    std::uint64_t m_serviceRoutingEpoch = 1;
    std::optional<CorePlaylistsListCache> m_corePlaylistsListCache;
    // Least recently read first.
    std::vector<CorePlaylistTracksSnapshot> m_corePlaylistTracksCache;
    std::size_t m_corePlaylistTracksByteLimit = kMaxCorePlaylistTrackBytes;
    std::uint64_t m_corePlaylistsListCacheHits = 0;
    std::uint64_t m_corePlaylistTracksCacheHits = 0;
    std::uint64_t m_corePlaylistsWorkerCalls = 0;
    bool m_corePlaylistsWarmInFlight = false;
    std::shared_ptr<muzaiten::native::AliveGuard> m_corePlaylistsWarmGuard;
    muzaiten::native::NativeTimer m_corePlaylistsWarmTimer;
    muzaiten::native::NativeTimer m_libraryChangedTimer;
    muzaiten::native::NativeTimer m_idleMemoryTrimTimer;
    bool m_libraryChangedPending = false;
    bool m_deferredSearchRebuildAfterScan = false;
    std::map<std::pair<std::uint64_t, int>, LibraryReadSlot> m_libraryReadSlots;

    bool m_olderLibraryRemoving = false;

    // Resident SearchWorker (lazy).
    struct SearchRunner {
        muzaiten::native::EventLoop loop;
        std::unique_ptr<Search::SearchWorker> worker;
        std::jthread thread;
        std::function<void()> onExit;
    };
    std::shared_ptr<SearchRunner> m_searchRunner;
    Search::SearchWorker *m_searchWorker = nullptr;
    // Until somebody searches, the worker only holds the stored index open and
    // does not follow changes. m_searchState is Ready while that one is current.
    bool m_searchUsed = false;
    std::uint64_t m_searchPreparation = 0;
    muzaiten::native::NativeTimer m_searchPrepareTimer;
    SearchIndexState m_searchState = SearchIndexState::Cold;
    int m_indexedTracks = 0;
    std::string m_searchLastError;
    std::uint64_t m_nextSearchQueryId = 1;
    std::vector<PendingSearchRequest> m_pendingSearchQueries;

    // Pure Qt-free C++20 ArtworkStore (lazy).
    void deliverLocalArtworkChanges();
    void removeLocalArtworkWatch();
    std::unique_ptr<muzaiten::artwork::ArtworkStore> m_artworkStore;
    int m_localArtworkFd = -1;
    std::uint64_t m_artworkGeneration = 1;
    std::uint64_t m_nextArtworkToken = 1;
    std::uint64_t m_artworkTurn = 0;
    bool m_pumpingArtwork = false;
    std::map<std::vector<std::string>, std::weak_ptr<ArtworkVersion>> m_artworkVersions;
    std::unordered_map<std::uint64_t, PendingExtensionArtworkRequest> m_activeCatalogueArtwork;
    std::vector<PendingExtensionArtworkRequest> m_queuedCatalogueArtwork;
    std::string m_currentArtworkTrackIdentity;
    std::string m_currentArtworkKey;
    std::string m_currentArtworkPath;
    std::unordered_set<std::string> m_localArtworkMisses;
    std::unordered_set<std::string> m_extensionArtworkMisses;
    std::unordered_map<std::string, int> m_legacyArtworkDedupCounts;
    std::unordered_map<std::uint64_t, ClientArtworkSyncState> m_artworkSyncClients;
    muzaiten::runtime::ArtworkTelemetry m_telemetry;
    std::unordered_map<std::uint64_t, ClientTelemetryState> m_clientTelemetryStates;
    muzaiten::native::NativeTimer m_artworkSyncDwellTimer;
    muzaiten::native::NativeTimer m_artworkReadyCoalesceTimer;
    bool m_flushingArtworkReadyQueues = false;
    std::optional<muzaiten::domain::CoreStore> m_artworkSyncCoreReader;
    std::string m_artworkSyncCoreFilePath;
    std::string m_artworkSyncCoreGeneration;

    // Bounded low-priority post-delivery artwork signing & batched Core crystallization.
    static constexpr std::size_t kMaxArtworkSignQueue = 256;
    static constexpr std::size_t kMaxArtworkSignBytes = 32 * 1024 * 1024;
    std::size_t m_artworkSignQueuedBytes = 0;
    std::uint64_t m_artworkEvidenceEpoch = 1;
    std::uint64_t m_nextArtworkOriginal = 0;
    muzaiten::native::LruCache<std::uint64_t, std::vector<std::uint8_t>> m_artworkOriginals{kMaxArtworkSignBytes};
    muzaiten::native::LruCache<ArtworkSubject, ArtworkEvidenceSource, ArtworkSubjectHash> m_artworkEvidenceSources{1024};
    muzaiten::native::LruCache<ArtworkSubject, std::string, ArtworkSubjectHash> m_originalRecoveryAttempts{512};
    muzaiten::native::LruCache<std::string, std::int64_t> m_deferredArtworkSigns{1024};
    muzaiten::native::LruCache<std::string, ArtworkSignJob> m_localArtworkSources{1024};
    std::unordered_set<std::string> m_localArtworkEvidenceLookups;
    static constexpr int kArtworkObservationFlushDelayMs = 250;
    static constexpr std::size_t kArtworkObservationImmediateThreshold = 32;
    mutable std::mutex m_artworkSignMutex;
    std::condition_variable m_artworkSignCv;
    std::deque<ArtworkSignJob> m_artworkSignQueue;
    bool m_artworkSignStopping = false;
    std::thread m_artworkSignWorker;
    std::shared_ptr<muzaiten::artwork::ArtworkSignerClient> m_artworkSigner;
    std::unordered_set<std::string> m_inFlightArtworkSignKeys;
    std::unordered_set<std::string> m_submittedArtworkSignKeys;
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
    std::int64_t m_lastPublishedDurationMs = -1;

    // Per-client open extension catalogue routes.
    struct ClosedCatalogueRouteError {
        Async::Error error;
        std::int64_t closedAtMs = 0;
    };
    std::unordered_map<std::string, CatalogueRouteState> m_catalogueRoutes;
    std::string m_openingCatalogueRoute;
    std::optional<Async::Error> m_openingCatalogueError;
    std::unordered_map<std::string, ClosedCatalogueRouteError> m_closedCatalogueErrors;

    // Per-client extension sign-in owners keyed by (clientId, extensionId).
    std::map<std::pair<std::uint64_t, std::string>, std::string> m_clientSignInOwners;

    // Scrobbler runtime error/test tracking (non-secret status strings only).
    std::unordered_map<std::string, std::string> m_scrobbleLastErrors;
    std::unordered_map<std::string, std::string> m_scrobbleHealth;
    std::unordered_map<std::string, std::string> m_scrobbleLastTestStatus;
    std::uint64_t m_nextScrobbleTestId = 1;
    std::function<void()> m_supersedeLastFmAuth;

    // Semantic label for the active stop-after mode ("off", "current", "count",
    // "album", "end", "minutes").
    std::string m_stopAfterModeLabel = "off";

    // Monotonic notice sequence and playback-failure deduplication state.
    std::uint64_t m_nextNoticeId = 0;
    std::string m_lastPublishedStallReason;
    std::string m_lastPublishedStalledOccurrence;
    std::string m_lastPublishedFailedInstanceId;
    std::string m_lastPublishedFailedMessage;
    muzaiten::native::ScopedConnection m_ipcDisconnectedConn;
    muzaiten::native::ScopedConnection m_ipcOutboundDrainedConn;
    std::vector<muzaiten::native::ScopedConnection> m_nativeConns;
    muzaiten::native::AliveGuard m_alive;
};
