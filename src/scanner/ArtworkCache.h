#pragma once

#include "native/EventLoop.h"
#include "native/Signal.h"
#include "native/SqliteDb.h"

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QString>
#include <QtTypes>

#include "scanner/ArtworkImage.h"
#include "scanner/ArtworkSizing.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <optional>
#include <thread>
#include <utility>

namespace ExtensionArtwork { struct CacheKey; }

// Bounds on the persistent artwork store. Payload and rows bound the retained
// PNG covers, file caps main-file allocation, and disk writes pause while the
// WAL holds at least wal bytes.
struct ArtworkRetentionLimits {
    qint64 payloadBytes = 0;
    qint64 rows = 0;
    qint64 fileBytes = 0;
    qint64 walBytes = 64 * 1024 * 1024;

    static ArtworkRetentionLimits forBudget(qint64 payloadBytes)
    {
        const qint64 payload = std::max<qint64>(0, payloadBytes);
        return {.payloadBytes = payload,
                .rows = std::max<qint64>(4096, payload / 8192),
                .fileBytes = std::max<qint64>(16LL * 1024 * 1024, payload + payload / 2)};
    }
};

// What the views and the library ask of the cache budget.
struct ArtworkBudgetInputs {
    qint64 albumCount = 0;
    int gridSize = 256;
    int nowPlayingSize = ArtworkSizing::kDefaultNowPlayingSize;
    qint64 userBudgetBytes = 0;
    bool operator==(const ArtworkBudgetInputs &) const = default;
};

// The cache's contents and budget, for display.
struct ArtworkCacheUsage {
    bool persistent = false;
    qint64 covers = 0;
    qint64 payloadBytes = 0;
    qint64 diskBytes = 0;
    qint64 budgetBytes = 0;
    ArtworkBudgetInputs inputs;
    ArtworkSizing::Recommendation recommendation;
};

// Artwork cache backed by a single SQLite file (WAL). Resolution is asynchronous
// on a dedicated worker thread running a native EventLoop.
class ArtworkCacheWorker final {
public:
    explicit ArtworkCacheWorker(QString dbPath);
    ArtworkCacheWorker(QString dbPath, ArtworkRetentionLimits limits);
    ~ArtworkCacheWorker();

    ArtworkCacheWorker(const ArtworkCacheWorker &) = delete;
    ArtworkCacheWorker &operator=(const ArtworkCacheWorker &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    void setBudgetInputs(const ArtworkBudgetInputs &inputs);
    void requestUsage();
    void requestArtwork(const QString &token, const QString &directory, const QString &filePath, int pixelSize,
                        quint64 generation);
    void requestArtworkPng(const QString &token, const QString &directory, const QString &filePath, int pixelSize,
                           quint64 generation);
    void lookupExtensionRendition(QString route, quint64 token, const ExtensionArtwork::CacheKey &key);
    void lookupExtensionRenditionPng(QString route, quint64 token, const ExtensionArtwork::CacheKey &key);
    void storeExtensionRendition(const ExtensionArtwork::CacheKey &key, const ArtworkImage &image);
    void storeExtensionRenditionRgba(const ExtensionArtwork::CacheKey &key, int side, const QByteArray &rgba);

    void reportStatus();
    void releaseCacheMemory();
    void clearCache();
    void beginShutdown();

    muzaiten::native::Signal<> stopped;
    muzaiten::native::Signal<QString, QString> cacheUnavailable;
    muzaiten::native::Signal<QString, ArtworkImage, quint64> artworkReady;
    muzaiten::native::Signal<QString, quint64> artworkMissing;
    muzaiten::native::Signal<QString, QString, int, int, QByteArray, quint64> artworkPngReady;
    muzaiten::native::Signal<QString, quint64> artworkPngMissing;
    muzaiten::native::Signal<QString, quint64, ArtworkImage> extensionRenditionReady;
    muzaiten::native::Signal<QString, quint64, QString, int, int, QByteArray> extensionRenditionPngReady;
    muzaiten::native::Signal<ArtworkCacheUsage> usageChanged;

private:
    void initialize();
    void shutdown();
    void handleRequest(const QString &token, const QString &directory, const QString &filePath, int pixelSize,
                       quint64 generation);
    void handleRequestPng(const QString &token, const QString &directory, const QString &filePath, int pixelSize,
                          quint64 generation);
    void handleLookupExtensionRendition(QString route, quint64 token, const ExtensionArtwork::CacheKey &key);
    void handleLookupExtensionRenditionPng(QString route, quint64 token, const ExtensionArtwork::CacheKey &key);
    void handleStoreExtensionRendition(const ExtensionArtwork::CacheKey &key, const ArtworkImage &image);

    struct SqlError {
        int code = 0;
        QString text;
        bool isValid() const { return !text.isEmpty() || code != 0; }
        bool isBusy() const { return muzaiten::native::isBusyErrorCode(code); }
    };

    struct CachedBlob {
        int width = 0;
        int height = 0;
        QByteArray png;
    };

    std::optional<CachedBlob> lookupBlobPng(const QString &cacheKey);
    ArtworkImage lookupBlob(const QString &cacheKey);
    void storeBlob(const QString &cacheKey, int source, int width, int height, const QByteArray &png);
    bool evict(qint64 rows, qint64 bytes, const QString &protectedKey, qint64 maxVictims, qint64 *freedRows,
               qint64 *freedBytes, QHash<int, ArtworkSizing::SizeSample> *freedBySize, SqlError *error);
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
    void disablePersistence(const QString &error);
    bool canWrite() const;
    bool walOverBrake() const;

    QString m_dbPath;
    std::optional<std::pair<quint64, quint64>> m_cacheFileIdentity;
    muzaiten::native::EventLoop m_workerLoop;
    muzaiten::native::NativeTimer m_checkpointTimer;
    muzaiten::native::NativeTimer m_maintenanceTimer;
    muzaiten::native::NativeTimer m_initRetryTimer;
    std::jthread m_thread;
    muzaiten::native::SqliteDb m_db;
    QString m_error;
    bool m_persistent = false;
    bool m_maintenanceScheduled = false;
    qint64 m_access = 0;
    qint64 m_rows = 0;
    qint64 m_payloadBytes = 0;
    QHash<int, ArtworkSizing::SizeSample> m_sizes;
    std::optional<qint64> m_dataVersion;
    bool m_budgetKnown = false;
    bool m_inputsKnown = false;
    qint64 m_pageSize = 4096;
    ArtworkBudgetInputs m_inputs;
    ArtworkSizing::Recommendation m_recommendation;
    qint64 m_freeBytes = -1;
    qint64 m_freeBytesCheckedMs = 0;
    ArtworkCacheUsage m_lastUsage;
    QHash<QString, qint64> m_pendingAccess;
    bool m_walDirty = false;
    struct PendingAdmission {
        QString key;
        int source = 0;
        int width = 0;
        int height = 0;
        QByteArray png;
    };
    QList<PendingAdmission> m_pendingAdmissions;
    ArtworkRetentionLimits m_limits;
    std::atomic<bool> m_stopping{false};
    muzaiten::native::AliveGuard m_alive;
};

// Frontend ownership is independent of worker lifetime. Shutdown is asynchronous;
// the worker retains its connection until its final queued cleanup completes.
class ArtworkCache final {
public:
    explicit ArtworkCache(QString dbPath);
    ArtworkCache(QString dbPath, ArtworkRetentionLimits limits);
    ~ArtworkCache();

    ArtworkCache(const ArtworkCache &) = delete;
    ArtworkCache &operator=(const ArtworkCache &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    void setBudgetInputs(const ArtworkBudgetInputs &inputs);
    void requestUsage();
    void requestArtwork(const QString &token, const QString &directory, const QString &filePath,
                        int pixelSize, quint64 generation);
    void requestArtworkPng(const QString &token, const QString &directory, const QString &filePath,
                           int pixelSize, quint64 generation);
    void lookupExtensionRendition(QString route, quint64 token, const ExtensionArtwork::CacheKey &key);
    void lookupExtensionRenditionPng(QString route, quint64 token, const ExtensionArtwork::CacheKey &key);
    void storeExtensionRendition(const ExtensionArtwork::CacheKey &key, const ArtworkImage &image);
    void storeExtensionRenditionRgba(const ExtensionArtwork::CacheKey &key, int side, const QByteArray &rgba);
    void reportStatus();
    void releaseCacheMemory();
    void clearCache();
    void beginShutdown();

    muzaiten::native::Signal<> stopped;
    muzaiten::native::Signal<QString, QString> cacheUnavailable;
    muzaiten::native::Signal<QString, ArtworkImage, quint64> artworkReady;
    muzaiten::native::Signal<QString, quint64> artworkMissing;
    muzaiten::native::Signal<QString, QString, int, int, QByteArray, quint64> artworkPngReady;
    muzaiten::native::Signal<QString, quint64> artworkPngMissing;
    muzaiten::native::Signal<QString, quint64, ArtworkImage> extensionRenditionReady;
    muzaiten::native::Signal<QString, quint64, QString, int, int, QByteArray> extensionRenditionPngReady;
    muzaiten::native::Signal<ArtworkCacheUsage> usageChanged;

private:
    void attach(std::unique_ptr<ArtworkCacheWorker> worker);
    muzaiten::native::EventLoop *m_ownerLoop = nullptr;
    std::unique_ptr<ArtworkCacheWorker> m_worker;
    std::atomic<bool> m_stopping{false};
    muzaiten::native::AliveGuard m_alive;
};
