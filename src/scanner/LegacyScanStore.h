#pragma once

#include "app/StoreFile.h"
#include "scanner/ScanStore.h"

#include <memory>
#include <unordered_map>

class Database;
class ScanIngestService;

class LegacyScanStore final : public ScanStore {
public:
    LegacyScanStore(StoreFile library, Database &database, StoreFile playlists);
    ~LegacyScanStore() override;

    std::vector<ScanRoot> enabledRoots() const override;
    std::vector<std::string> pendingPaths(const std::string &directory, int limit,
        const std::vector<std::string> &excludedRoots, const std::vector<std::string> &includedRoots) const override;
    int pendingCount() const override;
    void clearPendingFill(std::function<void(bool ok, std::string error)> done) override;
    std::expected<std::unordered_map<std::string, TrackFingerprint>, std::string> fingerprints(
        const std::string &root) const override;

    void cancelRun(std::uint64_t run) override;
    void beginSession() override;
    void endSession() override;
    void configurePipeline(ScanPipeline *pipeline, const Run &run,
                           const std::shared_ptr<ScanDelivery> &delivery) override;
    void submitPlaceholders(const Run &run, std::vector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) override;
    void submitTracks(const Run &run, std::vector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) override;
    void submitMissing(const Run &run, std::vector<std::string> paths, std::shared_ptr<ScanDelivery> delivery) override;
    void submitPresent(const Run &run, std::vector<std::string> paths, std::shared_ptr<ScanDelivery> delivery) override;
    void reconcileAvailability(const Run &run, const std::shared_ptr<ScanDelivery> &delivery) override;
    void stampRoot(const Run &run, std::string error, ScanRootAvailability availability) override;
    void whenCommitted(std::function<void()> done) override;
    void shutdown() override;
    bool isStopped() const override;

private:
    StoreFile m_library;
    Database &m_database;
    StoreFile m_playlists;
    std::unique_ptr<ScanIngestService> m_ingest;
    std::unordered_map<std::uint64_t, std::weak_ptr<ScanDelivery>> m_deliveries;
};
