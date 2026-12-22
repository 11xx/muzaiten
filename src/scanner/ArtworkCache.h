#pragma once

#include "native/SqliteDb.h"

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QUuid>

#include <QtTypes>

#include "scanner/ArtworkImage.h"
#include "scanner/ArtworkSizing.h"

#include <algorithm>
#include <atomic>
#include <optional>
#include <utility>

namespace ExtensionArtwork { struct CacheKey; }

class QThread;
class QTimer;

// Bounds on the persistent artwork store. Payload and rows bound the retained
// PNG covers, file caps main-file allocation, and disk writes pause while the
// WAL holds at least wal bytes.
struct ArtworkRetentionLimits {
    qint64 payloadBytes = 0;
    qint64 rows = 0;
    qint64 fileBytes = 0;
    qint64 walBytes = 64 * 1024 * 1024;

    // Limits for a payload budget. The main file may grow to 1.5 times the
    // budget: each cover adds about 1.3 KiB beyond its PNG (ledger rows, keys
    // and the partly used last page of its data), and rows are capped at one
    // per 8 KiB of budget (at least 4,096), so that overhead stays within it.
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
    int gridSize = 256;                 // ladder size the album grid requests
    int nowPlayingSize = ArtworkSizing::kDefaultNowPlayingSize;
    qint64 userBudgetBytes = 0;         // 0 follows the recommendation
    bool operator==(const ArtworkBudgetInputs &) const = default;
};

// The cache's contents and budget, for display.
struct ArtworkCacheUsage {
    bool persistent = false;
    qint64 covers = 0;
    qint64 payloadBytes = 0;
    qint64 diskBytes = 0;               // main file plus WAL
    qint64 budgetBytes = 0;             // in force; 0 until the inputs arrive
    ArtworkBudgetInputs inputs;
    ArtworkSizing::Recommendation recommendation;
};
Q_DECLARE_METATYPE(ArtworkCacheUsage)

// Artwork cache backed by a single SQLite file (WAL). Resolution is asynchronous
// on a dedicated worker thread: cache hit -> folder art -> embedded art (TagLib
// PICTURE) -> miss. Results are reported via signals, tagged with the caller's
// generation so stale replies (after fast navigation) can be dropped. Never
// invoked during scans.
class ArtworkCacheWorker final : public QObject {
    Q_OBJECT

public:
    // The budget follows setBudgetInputs; nothing is evicted before the first.
    explicit ArtworkCacheWorker(QString dbPath, QObject *parent = nullptr);
    // Fixed limits, enforced from the first maintenance turn.
    ArtworkCacheWorker(QString dbPath, ArtworkRetentionLimits limits, QObject *parent = nullptr);
    ~ArtworkCacheWorker() override;

    // Thread-safe. Sets what the budget is computed from: the user's budget
    // when set, otherwise ArtworkSizing::recommendBudget over the library, the
    // cache's own mean cover sizes and the free space on its volume. A lower
    // budget is enforced in batches on the following maintenance turns.
    void setBudgetInputs(const ArtworkBudgetInputs &inputs);
    // Thread-safe. Emits usageChanged with the current contents and budget.
    void requestUsage();

    // Thread-safe. Resolves art for the given directory (folder art) and/or
    // filePath (embedded art) asynchronously, rendered as a square of
    // pixelSize (clamped to 128-4096); each size has its own cache key.
    // Replies carry back token+generation.
    void requestArtwork(const QString &token, const QString &directory, const QString &filePath, int pixelSize,
                        quint64 generation);
    // Thread-safe. Same resolution pipeline as requestArtwork, returning the
    // encoded PNG bytes directly so cache hits avoid decoding and re-encoding.
    void requestArtworkPng(const QString &token, const QString &directory, const QString &filePath, int pixelSize,
                           quint64 generation);
    void lookupExtensionRendition(QUuid route, quint64 token, const ExtensionArtwork::CacheKey &key);
    void lookupExtensionRenditionPng(QUuid route, quint64 token, const ExtensionArtwork::CacheKey &key);
    void storeExtensionRendition(const ExtensionArtwork::CacheKey &key, const ArtworkImage &image);
    void storeExtensionRenditionRgba(const ExtensionArtwork::CacheKey &key, int side, const QByteArray &rgba);

    Q_INVOKABLE void reportStatus();
    // Returns retained database pages to the allocator.
    Q_INVOKABLE void releaseCacheMemory();
    // Thread-safe. Clears persisted artwork blobs and resets cache ledger totals.
    void clearCache();
    // Closes the worker connection and stops its event loop asynchronously.
    // The worker deletes itself after stopped; callers never join its thread.
    void beginShutdown();

signals:
    void stopped();
    void cacheUnavailable(QString path, QString error);
    void artworkReady(QString token, ArtworkImage image, quint64 generation);
    void artworkMissing(QString token, quint64 generation);
    void artworkPngReady(QString token, QString cacheKey, int width, int height, QByteArray png, quint64 generation);
    void artworkPngMissing(QString token, quint64 generation);
    void extensionRenditionReady(QUuid route, quint64 token, ArtworkImage image);
    void extensionRenditionPngReady(QUuid route, quint64 token, QString cacheKey, int width, int height, QByteArray png);
    void usageChanged(ArtworkCacheUsage usage);

private slots:
    void initialize();
    void shutdown();
    void handleRequest(const QString &token, const QString &directory, const QString &filePath, int pixelSize,
                       quint64 generation);
    void handleRequestPng(const QString &token, const QString &directory, const QString &filePath, int pixelSize,
                          quint64 generation);

private:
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
    // Deletes least recently used entries other than protectedKey, at most
    // maxVictims, until rows and bytes (the totals the caller is about to
    // commit) fit the limits. Returns false with *error on a database error;
    // *freedRows and *freedBytes report what was deleted, and *freedBySize
    // the covers and bytes per width.
    bool evict(qint64 rows, qint64 bytes, const QString &protectedKey, qint64 maxVictims, qint64 *freedRows,
               qint64 *freedBytes, QHash<int, ArtworkSizing::SizeSample> *freedBySize, SqlError *error);
    void start();
    // Loads retention totals, size samples, access ordinal and data_version
    // within the caller's active SQLite transaction.
    bool loadLedgerState(SqlError *error);
    // Reloads ledger state inside the caller's active transaction when another
    // connection committed since the last sync.
    bool syncLedgerInTransaction(SqlError *error);
    // Refreshes ledger state outside a write lock when another connection
    // committed since the last sync.
    bool refreshLedgerIfChanged();
    // Caps main-file growth at the file limit; returns false on a database error.
    bool applyFileLimit();
    void applyBudget();
    // Deletes one batch of entries over the budget; returns true when more remain.
    bool trimBatch();
    void emitUsageIfChanged();
    ArtworkCacheUsage usage() const;
    // Writes buffered hit recency inside the caller's transaction.
    bool writePendingAccess(SqlError *error);
    void flushPendingAccess();
    // Returns true when a reader kept the WAL from being reset.
    bool checkpoint();
    void scheduleMaintenance(int delayMs = 0);
    void maintainStorage();
    // Opens a write transaction that holds the write lock from its start.
    bool beginWrite(SqlError *error);
    // A busy database is retried on a later worker turn; any other error
    // disables persistence for the run.
    void writeFailed(const SqlError &error);
    void initializationFailed(const SqlError &error);
    void retryPendingAdmissions();
    void disablePersistence(const QString &error);
    bool canWrite() const;
    bool walOverBrake() const;

    QString m_dbPath;
    std::optional<std::pair<quint64, quint64>> m_cacheFileIdentity;
    QThread *m_thread = nullptr;
    muzaiten::native::SqliteDb m_db;
    QString m_error;
    bool m_persistent = false;
    bool m_maintenanceScheduled = false;
    qint64 m_access = 0;
    // Ledger totals, updated with every committed admission and eviction.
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
    // Hit recency waiting for the next write transaction.
    QHash<QString, qint64> m_pendingAccess;
    bool m_walDirty = false;
    // Admissions a busy database deferred, retried on later worker turns.
    struct PendingAdmission {
        QString key;
        int source = 0;
        int width = 0;
        int height = 0;
        QByteArray png;
    };
    QList<PendingAdmission> m_pendingAdmissions;
    QTimer *m_checkpointTimer = nullptr;
    ArtworkRetentionLimits m_limits;
    std::atomic<bool> m_stopping{false};
};

// Frontend ownership is independent of worker lifetime. Shutdown is asynchronous;
// the worker retains its connection until its final queued cleanup completes.
class ArtworkCache final : public QObject {
    Q_OBJECT
public:
    explicit ArtworkCache(QString dbPath, QObject *parent = nullptr);
    ArtworkCache(QString dbPath, ArtworkRetentionLimits limits, QObject *parent = nullptr);
    ~ArtworkCache() override;
    void setBudgetInputs(const ArtworkBudgetInputs &inputs);
    void requestUsage();
    void requestArtwork(const QString &token, const QString &directory, const QString &filePath,
                        int pixelSize, quint64 generation);
    void requestArtworkPng(const QString &token, const QString &directory, const QString &filePath,
                           int pixelSize, quint64 generation);
    void lookupExtensionRendition(QUuid route, quint64 token, const ExtensionArtwork::CacheKey &key);
    void lookupExtensionRenditionPng(QUuid route, quint64 token, const ExtensionArtwork::CacheKey &key);
    void storeExtensionRendition(const ExtensionArtwork::CacheKey &key, const ArtworkImage &image);
    void storeExtensionRenditionRgba(const ExtensionArtwork::CacheKey &key, int side, const QByteArray &rgba);
    Q_INVOKABLE void reportStatus();
    // Asks the worker to return retained pages to the allocator.
    Q_INVOKABLE void releaseCacheMemory();
    void clearCache();
    void beginShutdown();
signals:
    void stopped();
    void cacheUnavailable(QString path, QString error);
    void artworkReady(QString token, ArtworkImage image, quint64 generation);
    void artworkMissing(QString token, quint64 generation);
    void artworkPngReady(QString token, QString cacheKey, int width, int height, QByteArray png, quint64 generation);
    void artworkPngMissing(QString token, quint64 generation);
    void extensionRenditionReady(QUuid route, quint64 token, ArtworkImage image);
    void extensionRenditionPngReady(QUuid route, quint64 token, QString cacheKey, int width, int height, QByteArray png);
    void usageChanged(ArtworkCacheUsage usage);
private:
    void attach(ArtworkCacheWorker *worker);
    QPointer<ArtworkCacheWorker> m_worker;
    std::atomic<bool> m_stopping{false};
};
