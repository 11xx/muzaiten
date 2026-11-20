#pragma once

#include "app/StoreFile.h"
#include "scanner/ScanStore.h"

class Database;
class PlaylistDatabase;
class ScanIngestService;

class LegacyScanStore final : public ScanStore {
public:
    LegacyScanStore(StoreFile library, Database &database, PlaylistDatabase &playlists);
    ~LegacyScanStore() override;

    QVector<ScanRoot> enabledRoots() const override;
    QStringList pendingPaths(const QString &directory, int limit) const override;
    int pendingCount() const override;
    std::expected<QHash<QString, TrackFingerprint>, QString> fingerprints(const QString &root) const override;

    void beginSession() override;
    void endSession() override;
    void submitPlaceholders(const Run &run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) override;
    void submitTracks(const Run &run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) override;
    void submitMissing(const Run &run, QStringList paths, std::shared_ptr<ScanDelivery> delivery) override;
    void submitPresent(const Run &run, QStringList paths, std::shared_ptr<ScanDelivery> delivery) override;
    void stampRoot(const Run &run, QString error) override;
    void whenCommitted(std::function<void()> done) override;
    void shutdown() override;
    bool isStopped() const override;

private:
    void updatePlaylistPresence(quint64 run, const QStringList &paths, bool missing, ScanDelivery &delivery);

    StoreFile m_library;
    Database &m_database;
    PlaylistDatabase &m_playlists;
    std::unique_ptr<ScanIngestService> m_ingest;
};
