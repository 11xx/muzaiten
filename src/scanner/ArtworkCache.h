#pragma once

#include <QHash>
#include <QImage>
#include <QList>
#include <QObject>
#include <QSqlDatabase>
#include <QSqlError>
#include <QString>

#include <QtTypes>

#include <atomic>

class QThread;
class QTimer;

// Bounds on the persistent artwork store. Payload and rows bound the retained
// PNG covers, file caps main-file allocation, and disk writes pause while the
// WAL holds at least wal bytes.
struct ArtworkRetentionLimits {
    qint64 payloadBytes = 512 * 1024 * 1024;
    qint64 rows = 32768;
    qint64 fileBytes = 768 * 1024 * 1024;
    qint64 walBytes = 64 * 1024 * 1024;
};

// Artwork cache backed by a single SQLite file (WAL). Resolution is asynchronous
// on a dedicated worker thread: cache hit -> folder art -> embedded art (TagLib
// PICTURE) -> miss. Results are reported via signals, tagged with the caller's
// generation so stale replies (after fast navigation) can be dropped. Never
// invoked during scans.
class ArtworkCache final : public QObject {
    Q_OBJECT

public:
    explicit ArtworkCache(QString dbPath, ArtworkRetentionLimits limits = {}, QObject *parent = nullptr);
    ~ArtworkCache() override;

    // Thread-safe. Resolves art for the given directory (folder art) and/or
    // filePath (embedded art) asynchronously, rendered as a square of
    // pixelSize (clamped to 128-4096); each size has its own cache key.
    // Replies carry back token+generation.
    void requestArtwork(const QString &token, const QString &directory, const QString &filePath, int pixelSize,
                        quint64 generation);

    Q_INVOKABLE void reportStatus();

signals:
    void cacheUnavailable(QString path, QString error);
    void artworkReady(QString token, QImage image, quint64 generation);
    void artworkMissing(QString token, quint64 generation);

private slots:
    void initialize();
    void shutdown();
    void releaseCacheMemory();
    void handleRequest(const QString &token, const QString &directory, const QString &filePath, int pixelSize,
                       quint64 generation);

private:
    QImage lookupBlob(const QString &cacheKey);
    void storeBlob(const QString &cacheKey, int source, const QImage &image, const QByteArray &png);
    // Deletes least recently used entries other than protectedKey, at most
    // maxVictims, until rows and bytes (the totals the caller is about to
    // commit) fit the limits. Returns false on a database error; *freedRows
    // and *freedBytes report what was deleted.
    bool evict(qint64 rows, qint64 bytes, const QString &protectedKey, qint64 maxVictims, qint64 *freedRows,
               qint64 *freedBytes, QSqlError *error);
    // Writes buffered hit recency inside the caller's transaction.
    bool writePendingAccess(QSqlError *error);
    void flushPendingAccess();
    // Returns true when a reader kept the WAL from being reset.
    bool checkpoint();
    void scheduleMaintenance(int delayMs = 0);
    void maintainStorage();
    // Opens a write transaction that holds the write lock from its start.
    bool beginWrite(QSqlError *error);
    // A busy database is retried on a later worker turn; any other error
    // disables persistence for the run.
    void writeFailed(const QSqlError &error);
    void initializationFailed(const QSqlError &error);
    void retryPendingAdmissions();
    void disablePersistence(const QString &error);
    bool canWrite() const;
    bool walOverBrake() const;

    QString m_dbPath;
    QString m_connectionName;
    QThread *m_thread = nullptr;
    QSqlDatabase m_db;
    QString m_error;
    bool m_persistent = false;
    bool m_maintenanceScheduled = false;
    qint64 m_access = 0;
    // Ledger totals, updated with every committed admission and eviction.
    qint64 m_rows = 0;
    qint64 m_payloadBytes = 0;
    // Hit recency waiting for the next write transaction.
    QHash<QString, qint64> m_pendingAccess;
    bool m_walDirty = false;
    // Admissions a busy database deferred, retried on later worker turns.
    struct PendingAdmission {
        QString key;
        int source = 0;
        QImage image;
        QByteArray png;
    };
    QList<PendingAdmission> m_pendingAdmissions;
    QTimer *m_checkpointTimer = nullptr;
    ArtworkRetentionLimits m_limits;
    std::atomic<bool> m_stopping{false};
};
