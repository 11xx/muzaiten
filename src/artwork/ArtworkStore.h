#pragma once

#include "artwork/ArtworkEncoder.h"
#include "scanner/ArtworkSizing.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

struct sqlite3;

namespace muzaiten::artwork {

enum class Priority : std::uint8_t {
    Critical = 0, // P0: Now Playing / interactive
    Viewport = 1, // P1: Visible grid/list rows
    Prefetch = 2, // P2: Speculative / off-screen
};

enum class ResolveStatus : std::uint8_t {
    Ready = 0,
    DefinitiveMissing = 1,
    TransientMissing = 2,
    Superseded = 3,
};

enum class LocalArtSourceKind : std::uint8_t {
    None = 0,
    Sidecar = 1,
    Embedded = 2,
};

struct ResolveResult {
    ResolveStatus status = ResolveStatus::DefinitiveMissing;
    std::string contentId;
    int tier = 0;
    int width = 0;
    int height = 0;
    RenditionFormat format = RenditionFormat::Jpeg;
    bool opaque = true;
    std::uint32_t avgRgb = 0; // 0x00RRGGBB
    std::string path;         // absolute path to rendition file on disk
    bool newlyMaterialized = false;
    LocalArtSourceKind localSourceKind = LocalArtSourceKind::None;
    std::string localSourcePath;     // sidecar image path or audio file path (for Embedded)
    std::vector<std::uint8_t> bytes; // populated only when readBytes == true
};

struct ProbeResult {
    bool hit = false;
    std::string path;
    std::string contentId;
    int tier = 0;
    RenditionFormat format = RenditionFormat::Jpeg;
    bool opaque = true;
    std::uint32_t avgRgb = 0; // 0x00RRGGBB
    std::string sourceRef;
    bool provisional = false;
    std::uint64_t sourceVersion = 0;
    int representationPx = 0;
};

// connectionId denotes the declared image owner. Only proven public images use
// the empty owner, independently of the connection used to transport the bytes.
struct ExtensionRequest {
    std::string extensionId;
    std::string connectionId;
    std::string subjectUri;
    std::string artworkRef;
    std::string sha256Hex;
    bool provisional = false;
    int digestPx = 0; // original representation, zero if unknown
    std::uint64_t sourceVersion = 0; // monotonic provider revision, zero if unknown
};

struct ExtensionSelection {
    ProbeResult probe;
    bool fromSubject = false;
    bool needsValidation = false;
    bool needsUpgrade = false;
    bool canBackfill = false;
};

using JobId = std::uint64_t;
using ResolveCallback = std::function<void(ResolveResult)>;

struct VolumeSpace {
    std::int64_t freeBytes = -1;
    std::int64_t totalBytes = -1;
};

using VolumeSpaceProvider = std::function<VolumeSpace(const std::string &path)>;

struct StoreStatus {
    bool persistent = false;
    bool isFixedBudget = false;
    std::int64_t effectiveBudgetBytes = 0;
    std::int64_t usedBytes = 0;
    std::int64_t diskBytes = 0; // usedBytes + sqlite main & wal size
    std::int64_t entryCount = 0;
    std::int64_t autoCeilingBytes = 0;
    std::int64_t fixedBudgetBytes = 0;
    std::int64_t localAlbumCount = 0;
    int gridTier = 256;
    bool limitedByFreeSpace = false;
};

struct StoreStats {
    std::uint64_t decodeCount = 0;
    std::uint64_t encodeCount = 0;
    std::uint64_t localValidationCount = 0;
    std::uint64_t folderProbeCount = 0;
    std::uint64_t folderProbeCacheHits = 0;
    std::uint64_t evictionCount = 0;
    std::uint64_t orphanFilesRemoved = 0;
    std::uint64_t staleRowsPurged = 0;
    std::uint64_t staleAliasesPurged = 0;
    std::uint64_t sweepBatches = 0;
    bool legacyCleanupDone = false;
    bool startupSweepDone = false;
};

struct StoreConfig {
    // A non-blocking wake only. May run on a worker under the validation lock.
    std::function<void()> onLocalChange;
    std::string cacheDir;
    int workerThreads = 0; // 0 = min(4, max(2, hw_concurrency / 2))
    std::int64_t fixedBudgetBytes = 0; // 0 = auto mode
    std::int64_t localAlbumCount = 0;
    int gridTier = 256;
    std::int64_t autoFloorBytes = ArtworkSizing::kAutoBudgetFloorBytes;
    std::int64_t minFixedBudgetBytes = ArtworkSizing::kMinFixedBudgetBytes;
    std::int64_t minFreeReserveBytes = ArtworkSizing::kMinVolumeFreeReserveBytes;
    bool runLegacyCleanup = true;
    bool runStartupSweep = true;
    VolumeSpaceProvider volumeSpaceProvider; // optional override for tests
};

// Pure Qt-free C++20 artwork engine: content-addressed sharded file store
// (<cacheDir>/artwork-v2/<ab>/<sha256>-<tier>.{jpg,png}) + SQLite WAL index
// (<cacheDir>/artwork-v2.sqlite) + explicit mutex-guarded priority worker pool.
class ArtworkStore final {
public:
    explicit ArtworkStore(StoreConfig config);
    ~ArtworkStore();

    ArtworkStore(const ArtworkStore &) = delete;
    ArtworkStore &operator=(const ArtworkStore &) = delete;

    // A negative cache entry is reusable only while the same local observation is current.
    [[nodiscard]] int localChangeDescriptor() const;
    void drainLocalChanges();
    std::unordered_set<std::string> takeChangedDirectories();
    [[nodiscard]] bool localMissCurrent(std::string_view directory, std::string_view filePath) const;

    // Async local resolution (folder art -> embedded TagLib PICTURE -> miss).
    // Returns a JobId usable with cancelJob() if not yet started.
    JobId resolveLocalAsync(std::string directory,
                            std::string filePath,
                            int requestedPx,
                            bool allowNowPlaying1024,
                            Priority priority,
                            bool forceCheck,
                            bool readBytes,
                            ResolveCallback callback);

    // Async warm lookup for extension artwork by sha256 (preferred) or
    // (extensionId, connectionId, artworkRef) alias. Never performs network I/O.
    JobId lookupExtensionAsync(std::string extensionId,
                               std::string connectionId,
                               std::string artworkRef,
                               std::string sha256Hex,
                               int requestedPx,
                               bool allowNowPlaying1024,
                               Priority priority,
                               bool readBytes,
                               ResolveCallback callback);

    // Async ingestion of raw verified original extension image bytes (JPEG/PNG).
    // Decodes once on a worker thread, emits requested tier + all smaller missing
    // canonical tiers, records ext_ref_alias, optional ext_subject_alias, and
    // renditions, and replies with Ready. An omitted subject owner inherits
    // connectionId. An explicit empty string declares a public image.
    JobId ingestExtensionBytesAsync(std::string extensionId,
                                    std::string connectionId,
                                    std::string artworkRef,
                                    std::vector<std::uint8_t> rawBytes,
                                    std::string expectedSha256Hex,
                                    int requestedPx,
                                    bool allowNowPlaying1024,
                                    Priority priority,
                                    bool readBytes,
                                    ResolveCallback callback,
                                    std::string subjectUri = {},
                                    bool subjectProvisional = false,
                                    std::optional<std::string> subjectConnectionId = std::nullopt);

    // Fast warm-only index probes (SQLite index + local cache file check).
    // Never performs decode, encode, directory scanning, TagLib I/O, or network work.
    [[nodiscard]] ProbeResult probeLocal(std::string_view directory,
                                         std::string_view filePath,
                                         int requestedPx,
                                         bool allowNowPlaying1024 = false) const;
    [[nodiscard]] ExtensionSelection selectExtension(const ExtensionRequest &request,
                                                     int requestedPx,
                                                     bool allowNowPlaying1024 = false,
                                                     bool allowLowerTierFallback = false) const;
    void backfillExtension(const ExtensionRequest &request, const ExtensionSelection &selection);

    // Stage bytes with an empty extensionId, then publish only after validating
    // the consumer generation and owner. representationPx is the requested
    // provider side in pixels, or zero when unknown.
    void publishExtension(const ExtensionRequest &request, const std::string &contentId,
                          int representationPx = 0, bool revalidated = false);
    void invalidateExtension(const ExtensionRequest &request, const std::string &expectedContentId);

    [[nodiscard]] ProbeResult probeExtension(std::string_view extensionId,
                                             std::string_view connectionId,
                                             std::string_view artworkRef,
                                             std::string_view sha256Hex,
                                             int requestedPx,
                                             bool allowNowPlaying1024 = false,
                                             bool allowLowerTierFallback = false) const;
    [[nodiscard]] ProbeResult probeExtensionSubject(std::string_view extensionId,
                                                    std::string_view connectionId,
                                                    std::string_view subjectUri,
                                                    int requestedPx,
                                                    bool allowNowPlaying1024 = false,
                                                    bool allowLowerTierFallback = false) const;
    void recordExtensionSubjectAlias(const std::string &extensionId,
                                     const std::string &connectionId,
                                     const std::string &subjectUri,
                                     const std::string &contentId,
                                     const std::string &sourceRef,
                                     bool provisional = false);
    [[nodiscard]] ProbeResult probeByContentId(std::string_view sha256Hex,
                                               int requestedPx,
                                               bool allowNowPlaying1024 = false,
                                               bool allowLowerTierFallback = false) const;

    // Reads untouched original local artwork bytes (sidecar image or TagLib
    // embedded PICTURE) off the display path for post-delivery Core signing.
    // embeddedPicture receives the position of the chosen picture in the file.
    // A contentId chooses the embedded picture with that content.
    [[nodiscard]] static std::vector<std::uint8_t> readLocalArtworkSourceBytes(
        LocalArtSourceKind kind, const std::string &sourcePath, std::uint32_t *embeddedPicture = nullptr,
        std::string_view contentId = {});

    // Batched LRU touch for resident/warm renditions in one SQLite transaction.
    // Returns the number of rendition rows updated.
    std::size_t touchRenditions(std::span<const std::pair<std::string, int>> contentAndTier,
                                bool isExtensionDelivery = false);

    // Canonical dedup keys matching queued jobs for reconcileDesiredKeys().
    [[nodiscard]] static std::string localJobKey(std::string_view directory,
                                                 std::string_view filePath,
                                                 int tier);
    [[nodiscard]] static std::string extensionLookupJobKey(std::string_view extensionId,
                                                           std::string_view connectionId,
                                                           std::string_view artworkRef,
                                                           std::string_view sha256Hex,
                                                           int tier);
    [[nodiscard]] static std::string extensionIngestJobKey(std::string_view sha256Hex, int tier);

    // Cancels a not-yet-started job by JobId (invoking its callback with Superseded).
    // Returns true if the job was found and canceled before starting.
    bool cancelJob(JobId id);

    // Reconciles pending (not-yet-started) jobs against a set of desired dedup keys
    // (foundation for Phase A2 artwork-sync). Cancels any pending job whose dedupKey
    // is not in `desiredKeys` (except Critical jobs if `preserveCritical` is true).
    std::size_t reconcileDesiredKeys(const std::unordered_set<std::string> &desiredKeys,
                                     bool preserveCritical = true);

    // Updates the one-dial budget (0 = auto, >0 = fixed) and triggers background
    // LRU trimming if current pool usage exceeds the new ceiling.
    StoreStatus setFixedBudgetBytes(std::int64_t fixedBytes);

    // Updates library album count & grid tier used by Auto budget computation.
    void setLibraryMetrics(std::int64_t localAlbumCount, int gridTier);

    // Synchronous snapshot of pool usage & budget status.
    [[nodiscard]] StoreStatus status() const;

    // Telemetry counters for diagnostics & tests.
    [[nodiscard]] StoreStats stats() const;

    // Clears all cached rendition files and index tables; returns count of unlinked files.
    int clear();

    // Waits until all currently queued and in-flight jobs (including maintenance) finish.
    void waitForIdle();

    // Cancels pending jobs, joins worker threads, and closes SQLite.
    void shutdown();

    [[nodiscard]] const std::string &storeDir() const noexcept { return storeDir_; }
    [[nodiscard]] const std::string &dbPath() const noexcept { return dbPath_; }

private:
    enum class JobKind : std::uint8_t {
        LocalResolve,
        ExtensionLookup,
        ExtensionIngest,
        TrimBudget,
        LegacyCleanup,
        StartupSweep,
    };

    struct Job {
        JobId id = 0;
        JobKind kind = JobKind::LocalResolve;
        Priority priority = Priority::Viewport;
        std::uint64_t seq = 0;
        std::uint64_t clearEpoch = 0;
        std::string dedupKey;

        // Payload fields
        std::string directory;
        std::string filePath;
        std::string extensionId;
        std::string connectionId;
        std::string artworkRef;
        std::string sha256Hex;
        std::vector<std::uint8_t> rawBytes;
        int tier = 256;
        bool forceCheck = false;
        bool readBytes = false;

        struct Waiter {
            JobId id = 0;
            bool readBytes = false;
            ResolveCallback callback;
        };
        std::vector<Waiter> waiters;

        struct ExtAliasRequest {
            JobId waiterId = 0;
            std::string extensionId;
            std::string connectionId;
            std::string artworkRef;
            std::string subjectConnectionId;
            std::string subjectUri;
            bool subjectProvisional = false;
        };
        std::vector<ExtAliasRequest> extAliases;
    };

    void initializeDb();
    void workerLoop();
    JobId enqueueJob(Job job);
    void scheduleMaintenanceJob(JobKind kind);

    struct LocalValidation;
    std::unique_ptr<LocalValidation> localValidation_;
    void executeLocalResolve(const Job &job, ResolveResult &out);
    // Whether the folder's own cover answered, for all of its songs.
    bool readLocalSource(const Job &job, const std::string &dir, ResolveResult &out,
                         const std::function<void(const std::string &)> &watch);
    void executeExtensionLookup(const Job &job, ResolveResult &out);
    void executeExtensionIngest(const Job &job, ResolveResult &out);
    void executeTrimBudget();
    void executeLegacyCleanup();
    void executeStartupSweep();

    // Internal DB helpers (caller holds dbMutex_)
    bool openDbLocked();
    int openIndexLocked();        // SQLite result code
    int reloadPoolTotalsLocked(); // SQLite result code
    std::int64_t recentExtensionBytesLocked(std::int64_t nowSec) const;
    std::int64_t nextAccessLocked();
    ArtworkSizing::PoolBudgetResult computeBudgetLocked(std::int64_t nowSec) const;
    StoreStatus buildStatusLocked() const;
    void evictIfOverBudgetLocked(const std::string &protectedContentId);

    struct RenditionRow {
        std::string contentId;
        int tier = 0;
        RenditionFormat format = RenditionFormat::Jpeg;
        std::string relPath;
        std::int64_t bytes = 0;
        bool opaque = true;
        std::uint32_t avgRgb = 0;
    };

    std::optional<RenditionRow> findRenditionLocked(const std::string &contentId, int tier) const;
    int maxAvailableTierLocked(const std::string &contentId) const;
    std::vector<int> missingCanonicalTiersLocked(const std::string &contentId, int requestedTier) const;
    void touchRenditionLocked(const std::string &contentId, int tier, bool isExtensionDelivery, std::int64_t nowSec);
    void upsertRenditionsLocked(const std::string &contentId,
                                const std::vector<EncodedRendition> &emitted,
                                const std::vector<std::string> &relPaths,
                                bool isExtensionDelivery,
                                std::int64_t nowSec);

    struct SourceAliasRow {
        std::int64_t mtimeNs = 0;
        std::int64_t fileSize = 0;
        std::string identity;
        std::string contentId;
    };
    std::optional<SourceAliasRow> lookupSourceAliasLocked(const std::string &sourceKey) const;
    void upsertSourceAliasLocked(const std::string &sourceKey, std::int64_t mtimeNs,
                                 std::int64_t fileSize, const std::string &identity,
                                 const std::string &contentId, std::int64_t nowSec);

    struct FolderProbeRow {
        std::int64_t dirMtimeNs = 0;
        std::string subdirsDigest;
        std::string resolvedPath;
    };
    std::optional<FolderProbeRow> lookupFolderProbeLocked(const std::string &dirPath) const;
    void upsertFolderProbeLocked(const std::string &dirPath, std::int64_t dirMtimeNs,
                                 const std::string &subdirsDigest, const std::string &resolvedPath,
                                 std::int64_t nowSec);

    enum class AliasKind { Ref, Subject };
    struct AliasRow {
        std::string contentId;
        std::string sourceRef;
        bool provisional = false;
        std::uint64_t sourceVersion = 0;
        int representationPx = 0;
    };
    std::optional<AliasRow> lookupAliasLocked(AliasKind kind, const ExtensionRequest &request) const;
    bool putAliasLocked(AliasKind kind, const ExtensionRequest &request, const std::string &contentId,
                        int representationPx, bool revalidated = false);
    ExtensionSelection selectExtensionLocked(const ExtensionRequest &request, int tier,
                                             bool allowLowerTierFallback) const;
    struct PruneCursor {
        std::int64_t after = 0;
        std::int64_t through = 0;
    };
    bool pruneAliasesLocked(std::array<PruneCursor, 4> &cursors);
    [[nodiscard]] ProbeResult probeContentIdLocked(const std::string &lowerSha,
                                                   int tier,
                                                   bool allowLowerTierFallback) const;

    // Pure filesystem / decode helpers (run WITHOUT dbMutex_!)
    std::string resolveFolderArtPath(const std::string &dirPath, bool forceCheck,
                                     const std::function<void(const std::string &)> &watch);
    bool writeRenditionAtomic(const std::string &contentId, const EncodedRendition &rendition,
                              std::string &relPathOut, std::string &absPathOut);
    ResolveResult materializeOrHitContent(const std::string &contentId,
                                          std::span<const std::uint8_t> sourceBytes,
                                          int requestedTier,
                                          bool isExtensionDelivery,
                                          std::uint64_t jobClearEpoch,
                                          bool readBytes);
    ResolveResult makeReadyResult(const RenditionRow &row, bool newlyMaterialized, bool readBytes) const;

    StoreConfig config_;
    std::string cacheDir_;
    std::string storeDir_;
    std::string dbPath_;

    mutable std::mutex dbMutex_;
    sqlite3 *db_ = nullptr;
    bool persistent_ = false;
    std::int64_t poolBytes_ = 0;
    std::int64_t entryCount_ = 0;
    std::int64_t lastAccessCounter_ = 0;
    std::int64_t fixedBudgetBytes_ = 0;
    std::int64_t localAlbumCount_ = 0;
    int gridTier_ = 256;
    std::unordered_map<std::string, std::int64_t> lastTouchSec_;
    std::array<PruneCursor, 4> pruneCursors_{};
    std::unordered_map<std::string, unsigned> publishing_;

    mutable std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::condition_variable idleCv_;
    std::vector<Job> pendingJobs_;
    std::vector<std::thread> workers_;
    std::size_t activeWorkers_ = 0;
    bool stopping_ = false;
    std::atomic<bool> abandonSweep_{false}; // set by shutdown() for a running sweep
    std::uint64_t nextJobId_ = 1;
    std::uint64_t nextSeq_ = 1;
    std::atomic<std::uint64_t> clearEpoch_{0};
    std::atomic<std::uint64_t> tmpSeq_{1};

    mutable std::mutex statsMutex_;
    StoreStats stats_;
};

} // namespace muzaiten::artwork
