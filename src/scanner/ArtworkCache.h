#pragma once

#include "native/EventLoop.h"
#include "native/Signal.h"
#include "native/SqliteDb.h"
#include "scanner/ArtworkImage.h"
#include "scanner/ArtworkSizing.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

struct ExtensionArtworkCacheKey {
    std::string digest;
    int side = 0;
    bool operator==(const ExtensionArtworkCacheKey &) const = default;
};

// Bounds on the persistent artwork store. Payload and rows bound the retained
// PNG covers, file caps main-file allocation, and disk writes pause while the
// WAL holds at least wal bytes.
struct ArtworkRetentionLimits {
    std::int64_t payloadBytes = 0;
    std::int64_t rows = 0;
    std::int64_t fileBytes = 0;
    std::int64_t walBytes = 64 * 1024 * 1024;

    static ArtworkRetentionLimits forBudget(std::int64_t payloadBytes)
    {
        const std::int64_t payload = std::max<std::int64_t>(0, payloadBytes);
        return {.payloadBytes = payload,
                .rows = std::max<std::int64_t>(4096, payload / 8192),
                .fileBytes = std::max<std::int64_t>(16LL * 1024 * 1024, payload + payload / 2)};
    }
};

// What the views and the library ask of the cache budget.
struct ArtworkBudgetInputs {
    std::int64_t albumCount = 0;
    int gridSize = 256;
    int nowPlayingSize = ArtworkSizing::kDefaultNowPlayingSize;
    std::int64_t userBudgetBytes = 0;
    bool operator==(const ArtworkBudgetInputs &) const = default;
};

// The cache's contents and budget, for display.
struct ArtworkCacheUsage {
    bool persistent = false;
    std::int64_t covers = 0;
    std::int64_t payloadBytes = 0;
    std::int64_t diskBytes = 0;
    std::int64_t budgetBytes = 0;
    ArtworkBudgetInputs inputs;
    ArtworkSizing::Recommendation recommendation;
};

// Artwork cache backed by a single SQLite file (WAL). Resolution is asynchronous
// on a dedicated worker thread running a native EventLoop.
class ArtworkCacheWorker final {
public:
    explicit ArtworkCacheWorker(std::string dbPath);
    ArtworkCacheWorker(std::string dbPath, ArtworkRetentionLimits limits);
    ~ArtworkCacheWorker();

    ArtworkCacheWorker(const ArtworkCacheWorker &) = delete;
    ArtworkCacheWorker &operator=(const ArtworkCacheWorker &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    void setBudgetInputs(const ArtworkBudgetInputs &inputs);
    void requestUsage();
    void requestArtwork(const std::string &token, const std::string &directory, const std::string &filePath,
                        int pixelSize, std::uint64_t generation);
    void requestArtworkPng(const std::string &token, const std::string &directory, const std::string &filePath,
                           int pixelSize, std::uint64_t generation);
    void lookupExtensionRendition(std::string route, std::uint64_t token, const ExtensionArtworkCacheKey &key);
    void lookupExtensionRenditionPng(std::string route, std::uint64_t token, const ExtensionArtworkCacheKey &key);
    void storeExtensionRendition(const ExtensionArtworkCacheKey &key, const ArtworkImage &image);
    void storeExtensionRenditionRgba(const ExtensionArtworkCacheKey &key, int side,
                                     const std::vector<std::uint8_t> &rgba);

    void reportStatus();
    void releaseCacheMemory();
    void clearCache();
    void beginShutdown();

    muzaiten::native::Signal<> stopped;
    muzaiten::native::Signal<std::string, std::string> cacheUnavailable;
    muzaiten::native::Signal<std::string, ArtworkImage, std::uint64_t> artworkReady;
    muzaiten::native::Signal<std::string, std::uint64_t> artworkMissing;
    muzaiten::native::Signal<std::string, std::string, int, int, std::vector<std::uint8_t>, std::uint64_t> artworkPngReady;
    muzaiten::native::Signal<std::string, std::uint64_t> artworkPngMissing;
    muzaiten::native::Signal<std::string, std::uint64_t, ArtworkImage> extensionRenditionReady;
    muzaiten::native::Signal<std::string, std::uint64_t, std::string, int, int, std::vector<std::uint8_t>> extensionRenditionPngReady;
    muzaiten::native::Signal<ArtworkCacheUsage> usageChanged;

private:
    void initialize();
    void shutdown();
    void handleRequest(const std::string &token, const std::string &directory, const std::string &filePath,
                       int pixelSize, std::uint64_t generation);
    void handleRequestPng(const std::string &token, const std::string &directory, const std::string &filePath,
                          int pixelSize, std::uint64_t generation);
    void handleLookupExtensionRendition(std::string route, std::uint64_t token, const ExtensionArtworkCacheKey &key);
    void handleLookupExtensionRenditionPng(std::string route, std::uint64_t token, const ExtensionArtworkCacheKey &key);
    void handleStoreExtensionRendition(const ExtensionArtworkCacheKey &key, const ArtworkImage &image);

    struct SqlError {
        int code = 0;
        std::string text;
        bool isValid() const { return !text.empty() || code != 0; }
        bool isBusy() const { return muzaiten::native::isBusyErrorCode(code); }
    };

    struct CachedBlob {
        int width = 0;
        int height = 0;
        std::vector<std::uint8_t> png;
    };

    std::optional<CachedBlob> lookupBlobPng(const std::string &cacheKey);
    ArtworkImage lookupBlob(const std::string &cacheKey);
    void storeBlob(const std::string &cacheKey, int source, int width, int height, const std::vector<std::uint8_t> &png);
    bool evict(std::int64_t rows, std::int64_t bytes, const std::string &protectedKey, std::int64_t maxVictims,
               std::int64_t *freedRows, std::int64_t *freedBytes,
               std::unordered_map<int, ArtworkSizing::SizeSample> *freedBySize, SqlError *error);
    void start();
    bool loadLedgerState(SqlError *error);
    bool syncLedgerInTransaction(SqlError *error);
    bool refreshLedgerIfChanged();
    bool applyFileLimit();
    void applyBudget();
    bool trimBatch();
    void emitUsageIfChanged();
    ArtworkCacheUsage usage() const;
    bool writePendingAccess(SqlError *error);
    void flushPendingAccess();
    bool checkpoint();
    void scheduleMaintenance(int delayMs = 0);
    void maintainStorage();
    bool beginWrite(SqlError *error);
    void writeFailed(const SqlError &error);
    void initializationFailed(const SqlError &error);
    void retryPendingAdmissions();
    void disablePersistence(const std::string &error);
    bool canWrite() const;
    bool walOverBrake() const;

    std::string m_dbPath;
    std::optional<std::pair<std::uint64_t, std::uint64_t>> m_cacheFileIdentity;
    muzaiten::native::EventLoop m_workerLoop;
    muzaiten::native::NativeTimer m_checkpointTimer;
    muzaiten::native::NativeTimer m_maintenanceTimer;
    muzaiten::native::NativeTimer m_initRetryTimer;
    std::jthread m_thread;
    muzaiten::native::SqliteDb m_db;
    std::string m_error;
    bool m_persistent = false;
    bool m_maintenanceScheduled = false;
    std::int64_t m_access = 0;
    std::int64_t m_rows = 0;
    std::int64_t m_payloadBytes = 0;
    std::unordered_map<int, ArtworkSizing::SizeSample> m_sizes;
    std::optional<std::int64_t> m_dataVersion;
    bool m_budgetKnown = false;
    bool m_inputsKnown = false;
    std::int64_t m_pageSize = 4096;
    ArtworkBudgetInputs m_inputs;
    ArtworkSizing::Recommendation m_recommendation;
    std::int64_t m_freeBytes = -1;
    std::int64_t m_freeBytesCheckedMs = 0;
    ArtworkCacheUsage m_lastUsage;
    std::unordered_map<std::string, std::int64_t> m_pendingAccess;
    bool m_walDirty = false;
    struct PendingAdmission {
        std::string key;
        int source = 0;
        int width = 0;
        int height = 0;
        std::vector<std::uint8_t> png;
    };
    std::vector<PendingAdmission> m_pendingAdmissions;
    ArtworkRetentionLimits m_limits;
    std::atomic<bool> m_stopping{false};
    muzaiten::native::AliveGuard m_alive;
};

// Frontend ownership is independent of worker lifetime. Shutdown is asynchronous;
// the worker retains its connection until its final queued cleanup completes.
class ArtworkCache final {
public:
    explicit ArtworkCache(std::string dbPath);
    ArtworkCache(std::string dbPath, ArtworkRetentionLimits limits);
    ~ArtworkCache();

    ArtworkCache(const ArtworkCache &) = delete;
    ArtworkCache &operator=(const ArtworkCache &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    void setBudgetInputs(const ArtworkBudgetInputs &inputs);
    void requestUsage();
    void requestArtwork(const std::string &token, const std::string &directory,
                        const std::string &filePath, int pixelSize, std::uint64_t generation);
    void requestArtworkPng(const std::string &token, const std::string &directory,
                           const std::string &filePath, int pixelSize, std::uint64_t generation);
    void lookupExtensionRendition(std::string route, std::uint64_t token, const ExtensionArtworkCacheKey &key);
    void lookupExtensionRenditionPng(std::string route, std::uint64_t token, const ExtensionArtworkCacheKey &key);
    void storeExtensionRendition(const ExtensionArtworkCacheKey &key, const ArtworkImage &image);
    void storeExtensionRenditionRgba(const ExtensionArtworkCacheKey &key, int side,
                                     const std::vector<std::uint8_t> &rgba);
    void reportStatus();
    void releaseCacheMemory();
    void clearCache();
    void beginShutdown();

    muzaiten::native::Signal<> stopped;
    muzaiten::native::Signal<std::string, std::string> cacheUnavailable;
    muzaiten::native::Signal<std::string, ArtworkImage, std::uint64_t> artworkReady;
    muzaiten::native::Signal<std::string, std::uint64_t> artworkMissing;
    muzaiten::native::Signal<std::string, std::string, int, int, std::vector<std::uint8_t>, std::uint64_t> artworkPngReady;
    muzaiten::native::Signal<std::string, std::uint64_t> artworkPngMissing;
    muzaiten::native::Signal<std::string, std::uint64_t, ArtworkImage> extensionRenditionReady;
    muzaiten::native::Signal<std::string, std::uint64_t, std::string, int, int, std::vector<std::uint8_t>> extensionRenditionPngReady;
    muzaiten::native::Signal<ArtworkCacheUsage> usageChanged;

private:
    void attach(std::unique_ptr<ArtworkCacheWorker> worker);
    muzaiten::native::EventLoop *m_ownerLoop = nullptr;
    std::unique_ptr<ArtworkCacheWorker> m_worker;
    std::atomic<bool> m_stopping{false};
    muzaiten::native::AliveGuard m_alive;
};
