#pragma once

#include <QImage>
#include <QObject>
#include <QSqlDatabase>
#include <QString>

#include <QtTypes>

#include <atomic>

class QThread;

// Artwork cache backed by a single SQLite file (WAL). Resolution is asynchronous
// on a dedicated worker thread: cache hit -> folder art -> embedded art (TagLib
// PICTURE) -> miss. Results are reported via signals, tagged with the caller's
// generation so stale replies (after fast navigation) can be dropped. Never
// invoked during scans.
class ArtworkCache final : public QObject {
    Q_OBJECT

public:
    // artSize is the square pixel size cached covers are rendered to.
    explicit ArtworkCache(QString dbPath, int artSize, QObject *parent = nullptr);
    ~ArtworkCache() override;

    // Thread-safe. Resolves art for the given directory (folder art) and/or
    // filePath (embedded art) asynchronously; replies carry back token+generation.
    void requestArtwork(const QString &token, const QString &directory, const QString &filePath, quint64 generation);

    // Thread-safe. Changes the cached cover resolution; each size has its own cache key.
    void setArtSize(int artSize);
    Q_INVOKABLE void reportStatus();

signals:
    void cacheUnavailable(QString path, QString error);
    void artworkReady(QString token, QImage image, quint64 generation);
    void artworkMissing(QString token, quint64 generation);

private slots:
    void initialize();
    void shutdown();
    void releaseCacheMemory();
    void handleRequest(const QString &token, const QString &directory, const QString &filePath, quint64 generation);

private:
    QImage lookupBlob(const QString &cacheKey);
    void storeBlob(const QString &cacheKey, int source, const QImage &image, const QByteArray &png);
    bool trimToBudget(qint64 incomingBytes, const QString &protectedKey);
    void scheduleMaintenance(int delayMs = 0);
    void maintainStorage();
    void disablePersistence(const QString &error);
    bool canWrite() const;

    QString m_dbPath;
    QString m_connectionName;
    QThread *m_thread = nullptr;
    QSqlDatabase m_db;
    QString m_error;
    bool m_persistent = false;
    bool m_maintenanceScheduled = false;
    qint64 m_access = 0;
    qint64 m_payloadBudget = 128 * 1024 * 1024;
    qint64 m_rowBudget = 4096;
    qint64 m_fileBudget = 192 * 1024 * 1024;
    qint64 m_walBudget = 64 * 1024 * 1024;
    std::atomic<int> m_artSize;
};
