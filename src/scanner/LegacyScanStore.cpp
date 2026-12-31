#include "scanner/LegacyScanStore.h"

#include "db/Database.h"
#include "native/Crypto.h"
#include "native/SqliteDb.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanIngestService.h"

#include <filesystem>

LegacyScanStore::LegacyScanStore(StoreFile library, Database &database, StoreFile playlists)
    : m_library(std::move(library)), m_database(database), m_playlists(std::move(playlists))
{
}

LegacyScanStore::~LegacyScanStore() = default;

std::vector<ScanRoot> LegacyScanStore::enabledRoots() const { return m_database.enabledScanRoots(); }
std::vector<std::string> LegacyScanStore::pendingPaths(const std::string &directory, int limit,
    const std::vector<std::string> &excludedRoots, const std::vector<std::string> &includedRoots) const
{
    return m_database.enumeratedOnlyPaths(directory, limit, excludedRoots, includedRoots);
}
int LegacyScanStore::pendingCount() const { return m_database.enumeratedOnlyCount(); }

void LegacyScanStore::clearPendingFill(std::function<void(bool ok, std::string error)> done)
{
    auto runClear = [path = m_library.path(), done = std::move(done)]() mutable {
        bool ok = false;
        std::string error;
        muzaiten::native::SqliteOpenOptions opts;
        opts.readOnly = false;
        opts.createIfMissing = true;
        opts.walMode = false;
        opts.foreignKeys = false;
        opts.synchronousNormal = false;
        opts.busyTimeoutMs = 5000;
        auto opened = muzaiten::native::SqliteDb::open(std::filesystem::path(path), opts);
        if (!opened) {
            error = opened.error();
        } else {
            auto res = opened->exec("UPDATE tracks SET metadata_scanned = 1 WHERE metadata_scanned = 0 AND missing = 0;");
            if (!res) {
                error = res.error();
            } else {
                ok = true;
            }
            opened->close();
        }
        if (done) done(ok, std::move(error));
    };
    if (m_ingest) {
        m_ingest->whenCommitted(std::move(runClear));
    } else {
        runClear();
    }
}

std::expected<std::unordered_map<std::string, TrackFingerprint>, std::string> LegacyScanStore::fingerprints(
    const std::string &root) const
{
    Database reader("scan-fingerprints-" + muzaiten::native::randomUuidV4());
    if (!reader.openReadOnly(m_library.path())) return std::unexpected(reader.lastError());
    auto selected = reader.trackFingerprints(root);
    if (selected) selected->erase(root);
    return selected;
}

void LegacyScanStore::beginSession()
{
    if (!m_ingest) {
        m_ingest = std::make_unique<ScanIngestService>(m_library, ScanIngestService::Options{.playlists = m_playlists});
        const auto guard = aliveToken();
        m_ingest->stopped.connect(guard, [this]() { stopped(); });
        m_ingest->placeholdersCommitted.connect(guard, [this](std::uint64_t run, std::size_t rows) {
            placeholdersCommitted(run, rows);
        });
        m_ingest->tracksCommitted.connect(guard, [this](std::uint64_t run, std::vector<Track> tracks) {
            tracksCommitted(run, std::move(tracks));
        });
        m_ingest->missingMarked.connect(guard, [this](std::uint64_t, const std::vector<std::string> &paths) {
            if (!paths.empty()) missingCommitted(paths);
        });
        m_ingest->presentMarked.connect(guard, [this](std::uint64_t, const std::vector<std::string> &paths) {
            if (!paths.empty()) presentCommitted(paths);
        });
        m_ingest->playlistsChanged.connect(guard, [this]() { playlistsChanged(); });
        m_ingest->failed.connect(guard, [this](std::uint64_t run, std::string error) {
            failed(run, std::move(error));
        });
    }
    m_ingest->beginSession();
}

void LegacyScanStore::cancelRun(std::uint64_t run)
{
    if (const auto it = m_deliveries.find(run); it != m_deliveries.end()) {
        if (const auto delivery = it->second.lock()) {
            delivery->close();
        }
    }
}

void LegacyScanStore::configurePipeline(ScanPipeline *, const Run &run, const std::shared_ptr<ScanDelivery> &delivery)
{
    for (auto it = m_deliveries.begin(); it != m_deliveries.end();) {
        if (it->second.expired()) it = m_deliveries.erase(it);
        else ++it;
    }
    if (delivery) {
        m_deliveries[run.id] = delivery;
    }
}

void LegacyScanStore::endSession()
{
    m_deliveries.clear();
    m_ingest->endSession();
}

void LegacyScanStore::submitPlaceholders(const Run &run, std::vector<Track> tracks, std::shared_ptr<ScanDelivery> delivery)
{
    m_ingest->submitPlaceholders(run.id, std::move(tracks), std::move(delivery));
}

void LegacyScanStore::submitTracks(const Run &run, std::vector<Track> tracks, std::shared_ptr<ScanDelivery> delivery)
{
    m_ingest->submitTracks(run.id, std::move(tracks), std::move(delivery));
}

void LegacyScanStore::submitMissing(const Run &run, std::vector<std::string> paths, std::shared_ptr<ScanDelivery> delivery)
{
    m_ingest->submitMissing(run.id, std::move(paths), std::move(delivery));
}

void LegacyScanStore::submitPresent(const Run &run, std::vector<std::string> paths, std::shared_ptr<ScanDelivery> delivery)
{
    m_ingest->submitPresent(run.id, std::move(paths), std::move(delivery));
}

void LegacyScanStore::reconcileAvailability(const Run &run, const std::shared_ptr<ScanDelivery> &delivery)
{
    m_ingest->reconcileAvailability(run.id, run.rootPath, delivery);
}

void LegacyScanStore::stampRoot(const Run &run, std::string error, ScanRootAvailability)
{
    m_ingest->stampScanRoot(run.id, run.rootId, std::move(error));
}

void LegacyScanStore::whenCommitted(std::function<void()> done) { m_ingest->whenCommitted(std::move(done)); }

void LegacyScanStore::shutdown()
{
    if (m_ingest) m_ingest->shutdown();
    else stopped();
}

bool LegacyScanStore::isStopped() const { return !m_ingest || m_ingest->isStopped(); }
