#pragma once

#include "app/StoreFile.h"
#include "scanner/ScanStore.h"

class Database;
class ScanIngestService;

class LegacyScanStore final : public ScanStore {
public:
    LegacyScanStore(StoreFile library, Database &database, StoreFile playlists);
    ~LegacyScanStore() override;

    QVector<ScanRoot> enabledRoots() const override;
    QStringList pendingPaths(const QString &directory, int limit) const override;
    int pendingCount() const override;
    void clearPendingFill(std::function<void(bool ok, QString error)> done) override;
    std::expected<QHash<QString, TrackFingerprint>, QString> fingerprints(const QString &root) const override;

    void cancelRun(quint64 run) override;
    void beginSession() override;
    void endSession() override;
    void configurePipeline(ScanPipeline *pipeline, const Run &run,
                           const std::shared_ptr<ScanDelivery> &delivery) override;
    void submitPlaceholders(const Run &run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) override;
    void submitTracks(const Run &run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) override;
    void submitMissing(const Run &run, QStringList paths, std::shared_ptr<ScanDelivery> delivery) override;
    void submitPresent(const Run &run, QStringList paths, std::shared_ptr<ScanDelivery> delivery) override;
    void reconcileAvailability(const Run &run, const std::shared_ptr<ScanDelivery> &delivery) override;
    void stampRoot(const Run &run, QString error, ScanRootAvailability availability) override;
    void whenCommitted(std::function<void()> done) override;
    void shutdown() override;
    bool isStopped() const override;

private:
    StoreFile m_library;
    Database &m_database;
    StoreFile m_playlists;
    std::unique_ptr<ScanIngestService> m_ingest;
    QHash<quint64, std::weak_ptr<ScanDelivery>> m_deliveries;
};
