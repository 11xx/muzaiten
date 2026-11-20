#include "scanner/LegacyScanStore.h"

#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanIngestService.h"

#include <QUuid>

LegacyScanStore::LegacyScanStore(StoreFile library, Database &database, PlaylistDatabase &playlists)
    : m_library(std::move(library)), m_database(database), m_playlists(playlists)
{
}

LegacyScanStore::~LegacyScanStore() = default;

QVector<ScanRoot> LegacyScanStore::enabledRoots() const { return m_database.enabledScanRoots(); }
QStringList LegacyScanStore::pendingPaths(const QString &directory, int limit) const
{
    return m_database.enumeratedOnlyPaths(directory, limit);
}
int LegacyScanStore::pendingCount() const { return m_database.enumeratedOnlyCount(); }

std::expected<QHash<QString, TrackFingerprint>, QString> LegacyScanStore::fingerprints(const QString &root) const
{
    Database reader(QStringLiteral("scan-fingerprints-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    if (!reader.openReadOnly(m_library.path())) return std::unexpected(reader.lastError());
    auto selected = reader.trackFingerprints(root);
    if (selected) selected->remove(root);
    return selected;
}

void LegacyScanStore::beginSession()
{
    if (!m_ingest) {
        m_ingest = std::make_unique<ScanIngestService>(m_library);
        connect(m_ingest.get(), &ScanIngestService::stopped, this, &ScanStore::stopped);
        connect(m_ingest.get(), &ScanIngestService::placeholdersCommitted, this, &ScanStore::placeholdersCommitted);
        connect(m_ingest.get(), &ScanIngestService::tracksCommitted, this, &ScanStore::tracksCommitted);
        connect(m_ingest.get(), &ScanIngestService::missingMarked, this, [this](quint64 run, const QStringList &paths, const std::shared_ptr<ScanDelivery> &delivery) {
            updatePlaylistPresence(run, paths, true, *delivery);
            if (!paths.isEmpty()) emit missingCommitted(paths);
        });
        connect(m_ingest.get(), &ScanIngestService::presentMarked, this, [this](quint64 run, const QStringList &paths, const std::shared_ptr<ScanDelivery> &delivery) {
            updatePlaylistPresence(run, paths, false, *delivery);
            if (!paths.isEmpty()) emit presentCommitted(paths);
        });
        connect(m_ingest.get(), &ScanIngestService::failed, this, &ScanStore::failed);
    }
    m_ingest->beginSession();
}

void LegacyScanStore::updatePlaylistPresence(quint64 run, const QStringList &paths, bool missing, ScanDelivery &delivery)
{
    const int changed = m_playlists.setItemsScanMissing(paths, missing);
    if (changed > 0) emit playlistsChanged();
    if (changed < 0) {
        emit failed(run, m_playlists.lastError());
        delivery.close(true);
    }
}

void LegacyScanStore::endSession() { m_ingest->endSession(); }

void LegacyScanStore::submitPlaceholders(const Run &run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery)
{
    m_ingest->submitPlaceholders(run.id, std::move(tracks), std::move(delivery));
}

void LegacyScanStore::submitTracks(const Run &run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery)
{
    m_ingest->submitTracks(run.id, std::move(tracks), std::move(delivery));
}

void LegacyScanStore::submitMissing(const Run &run, QStringList paths, std::shared_ptr<ScanDelivery> delivery)
{
    m_ingest->submitMissing(run.id, std::move(paths), std::move(delivery));
}

void LegacyScanStore::submitPresent(const Run &run, QStringList paths, std::shared_ptr<ScanDelivery> delivery)
{
    m_ingest->submitPresent(run.id, std::move(paths), std::move(delivery));
}

void LegacyScanStore::stampRoot(const Run &run, QString error)
{
    m_ingest->stampScanRoot(run.id, run.rootId, std::move(error));
}

void LegacyScanStore::whenCommitted(std::function<void()> done) { m_ingest->whenCommitted(std::move(done)); }

void LegacyScanStore::shutdown()
{
    if (m_ingest) m_ingest->shutdown();
    else emit stopped();
}

bool LegacyScanStore::isStopped() const { return !m_ingest || m_ingest->isStopped(); }
