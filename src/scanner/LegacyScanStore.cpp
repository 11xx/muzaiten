#include "scanner/LegacyScanStore.h"

#include "db/Database.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanIngestService.h"

#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QUuid>

LegacyScanStore::LegacyScanStore(StoreFile library, Database &database, StoreFile playlists)
    : m_library(std::move(library)), m_database(database), m_playlists(std::move(playlists))
{
}

LegacyScanStore::~LegacyScanStore() = default;

QVector<ScanRoot> LegacyScanStore::enabledRoots() const { return m_database.enabledScanRoots(); }
QStringList LegacyScanStore::pendingPaths(const QString &directory, int limit) const
{
    return m_database.enumeratedOnlyPaths(directory, limit);
}
int LegacyScanStore::pendingCount() const { return m_database.enumeratedOnlyCount(); }

void LegacyScanStore::clearPendingFill(std::function<void(bool ok, QString error)> done)
{
    auto runClear = [path = m_library.path(), done = std::move(done)]() mutable {
        bool ok = false;
        QString error;
        const QString connection = QStringLiteral("legacy-clear-pending-%1")
            .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
            db.setDatabaseName(path);
            db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=5000"));
            if (!db.open()) {
                error = db.lastError().text();
            } else {
                QSqlQuery query(db);
                if (!query.exec(QStringLiteral("UPDATE tracks SET metadata_scanned = 1 WHERE metadata_scanned = 0 AND missing = 0"))) {
                    error = query.lastError().text();
                } else {
                    ok = true;
                }
                db.close();
            }
        }
        QSqlDatabase::removeDatabase(connection);
        if (done) done(ok, error);
    };
    if (m_ingest) {
        m_ingest->whenCommitted(std::move(runClear));
    } else {
        runClear();
    }
}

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
        m_ingest = std::make_unique<ScanIngestService>(m_library, ScanIngestService::Options{.playlists = m_playlists});
        connect(m_ingest.get(), &ScanIngestService::stopped, this, &ScanStore::stopped);
        connect(m_ingest.get(), &ScanIngestService::placeholdersCommitted, this, &ScanStore::placeholdersCommitted);
        connect(m_ingest.get(), &ScanIngestService::tracksCommitted, this, &ScanStore::tracksCommitted);
        connect(m_ingest.get(), &ScanIngestService::missingMarked, this, [this](quint64, const QStringList &paths) {
            if (!paths.isEmpty()) emit missingCommitted(paths);
        });
        connect(m_ingest.get(), &ScanIngestService::presentMarked, this, [this](quint64, const QStringList &paths) {
            if (!paths.isEmpty()) emit presentCommitted(paths);
        });
        connect(m_ingest.get(), &ScanIngestService::playlistsChanged, this, &ScanStore::playlistsChanged);
        connect(m_ingest.get(), &ScanIngestService::failed, this, &ScanStore::failed);
    }
    m_ingest->beginSession();
}

void LegacyScanStore::cancelRun(quint64 run)
{
    if (const auto delivery = m_deliveries.value(run).lock()) {
        delivery->close();
    }
}

void LegacyScanStore::configurePipeline(ScanPipeline *, const Run &run, const std::shared_ptr<ScanDelivery> &delivery)
{
    for (auto it = m_deliveries.begin(); it != m_deliveries.end();) {
        if (it.value().expired()) it = m_deliveries.erase(it);
        else ++it;
    }
    if (delivery) {
        m_deliveries.insert(run.id, delivery);
    }
}

void LegacyScanStore::endSession()
{
    m_deliveries.clear();
    m_ingest->endSession();
}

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

void LegacyScanStore::reconcileAvailability(const Run &run, const std::shared_ptr<ScanDelivery> &delivery)
{
    m_ingest->reconcileAvailability(run.id, run.rootPath, delivery);
}

void LegacyScanStore::stampRoot(const Run &run, QString error, ScanRootAvailability)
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
