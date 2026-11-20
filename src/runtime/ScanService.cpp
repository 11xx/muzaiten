#include "runtime/ScanService.h"
#include "core/MediaRef.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanIngestService.h"
#include "scanner/ScanPipeline.h"
#include <QDir>
#include <QFileInfo>
#include <QPointer>
#include <QThread>
#include <QUuid>
#include <utility>

ScanService::ScanService(StoreFile databasePath, Database &database, PlaylistDatabase &playlists,
                         SettingsStore &settings, QObject *parent)
    : QObject(parent), m_databasePath(std::move(databasePath)), m_database(database), m_playlists(playlists), m_settings(settings) {}
ScanService::~ScanService() { Q_ASSERT(idle()); }
bool ScanService::running() const { return m_scanThread || m_fillThread; }
bool ScanService::scanning() const { return m_scanThread != nullptr; }
bool ScanService::idle() const { return !running() && (!m_stopping || !m_ingest || m_ingest->isStopped()); }

ScanIngestService &ScanService::ingest()
{
    if (!m_ingest) {
        m_ingest = std::make_unique<ScanIngestService>(m_databasePath);
        connect(m_ingest.get(), &ScanIngestService::stopped, this, &ScanService::stopped);
        connect(m_ingest.get(), &ScanIngestService::placeholdersCommitted, this, [this] { emit libraryChanged(); });
        connect(m_ingest.get(), &ScanIngestService::tracksCommitted, this, [this](quint64, QVector<Track> tracks) {
            emit tracksCommitted(std::move(tracks));
            emit libraryChanged();
        });
        connect(m_ingest.get(), &ScanIngestService::missingMarked, this, [this](quint64, const QStringList &paths, int marked) {
            if (marked <= 0) return;
            emit tracksMarkedMissing(paths);
            if (m_playlists.markItemsMissing(paths) > 0) emit playlistsChanged();
            emit libraryChanged();
        });
        connect(m_ingest.get(), &ScanIngestService::failed, this, [this](quint64 run, const QString &error) {
            if (run == m_scanRun) {
                if (m_scanError.isEmpty()) m_scanError = error;
                m_pendingRoots.clear();
                m_force = false;
            } else if (run == m_fillRun && m_fillError.isEmpty()) m_fillError = error;
        });
    }
    return *m_ingest;
}
int ScanService::profile() const
{
    const auto value = m_settings.setting(QStringLiteral("scan.profile"), QStringLiteral("balanced"));
    return value == QStringLiteral("background") ? 0 : value == QStringLiteral("turbo") ? 2 : 1;
}
void ScanService::beginSession()
{
    if (!m_session) { ingest().beginSession(); m_session = true; }
}
void ScanService::endSessionIfIdle()
{
    if (running()) return;
    if (m_session) { ingest().endSession(); m_session = false; }
    emit busyChanged(false);
    if (m_stopping) {
        if (m_ingest) m_ingest->shutdown();
        else emit stopped();
    }
}
void ScanService::scanEnabledSourceDirectories(bool force) { scanSourceRoots(m_database.enabledScanRoots(), force); }
void ScanService::scanSourceRoots(QVector<ScanRoot> roots, bool force)
{
    if (m_stopping || m_scanThread) { emit notice(QStringLiteral("A scan is already running"), 5000); return; }
    m_pendingRoots.clear();
    for (auto &root : roots) {
        if (root.path.trimmed().isEmpty() || isExtensionMedia(root.path)) continue;
        root.path = QDir::cleanPath(QFileInfo(root.path).absoluteFilePath());
        bool covered = false;
        for (const auto &existing : std::as_const(m_pendingRoots))
            if (root.path == existing.path || root.path.startsWith(existing.path + QDir::separator())) { covered = true; break; }
        if (!covered) m_pendingRoots.append(root);
    }
    m_force = force;
    if (m_pendingRoots.isEmpty()) { emit notice(QStringLiteral("No scan-enabled source directories"), 5000); return; }
    startNext();
}
void ScanService::startNext()
{
    if (m_stopping || m_scanThread || m_pendingRoots.isEmpty()) return;
    const auto root = m_pendingRoots.takeFirst();
    startScan(root.path, root.id);
}
void ScanService::startScan(const QString &root, int rootId)
{
    if (m_stopping || m_scanThread) { emit notice(QStringLiteral("A scan is already running"), 5000); return; }
    if (root.trimmed().isEmpty()) { emit notice(QStringLiteral("Choose a source directory to scan"),5000); return; }
    if (isExtensionMedia(root)) { emit notice(QStringLiteral("Extension media cannot be scanned as a directory"),5000); return; }
    m_root = QDir::cleanPath(QFileInfo(root).absoluteFilePath());
    m_rootId = rootId;
    m_incomplete = false;
    m_scanError.clear(); m_fillError.clear(); m_fingerprintError.clear();
    beginSession();
    if (m_fill) m_fill->cancel();
    ScanPipeline::Options options;
    options.forceFullRescan = m_force;
    options.profile = static_cast<ScanPipeline::Profile>(profile());
    options.guessPlaceholders = m_settings.setting(QStringLiteral("scan.guessedPlaceholders"), QStringLiteral("1")) != QStringLiteral("0");
    options.delivery = std::make_shared<ScanDelivery>();
    options.loadFingerprints = [databasePath = m_databasePath, rootPath = m_root] {
        Database database(QStringLiteral("scan-fingerprints-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        if (!database.openReadOnly(databasePath.path())) return std::expected<QHash<QString, TrackFingerprint>, QString>(std::unexpected(database.lastError()));
        return database.trackFingerprints(rootPath);
    };
    auto *thread = new QThread(this);
    auto *pipeline = new ScanPipeline(m_root, rootId, {}, options);
    m_scanThread = thread; m_scan = pipeline;
    pipeline->moveToThread(thread);
    connect(thread, &QThread::started, pipeline, &ScanPipeline::run);
    m_scanRun = ingest().attach(pipeline, options.delivery);
    connect(pipeline, &ScanPipeline::progress, this, [this](qint64 enumerated, qint64 total, qint64 processed, const QString &phase) {
        emit progress({enumerated, total, processed, 0, phase, false});
    });
    connect(pipeline, &ScanPipeline::enumerationIncomplete, this, [this] { m_incomplete = true; });
    connect(pipeline, &ScanPipeline::fingerprintsUnavailable, this, [this](const QString &error) {
        m_fingerprintError = error; m_pendingRoots.clear(); m_force = false;
    });
    connect(pipeline, &ScanPipeline::finished, this, [this, thread = QPointer<QThread>(thread)](qint64 a, qint64 b, qint64 c, bool canceled) {
        m_scan = nullptr;
        finishScan(a,b,c,canceled);
        ingest().whenCommitted([thread] { if (thread) thread->quit(); });
    });
    connect(thread, &QThread::finished, pipeline, &QObject::deleteLater);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    connect(thread, &QThread::finished, this, [this] {
        m_scanThread = nullptr; m_scan = nullptr;
        emit busyChanged(false);
        if (m_stopping || !m_scanError.isEmpty()) endSessionIfIdle();
        else if (!m_pendingRoots.isEmpty()) startNext();
        else { m_force = false; pumpMetadataFill(); }
    });
    emit busyChanged(true);
    emit notice(QStringLiteral("Scanning %1").arg(m_root), 0);
    thread->start();
}
void ScanService::finishScan(qint64 enumerated, qint64 indexed, qint64 skipped, bool canceled)
{
    const bool sourceScan = m_rootId > 0;
    const QString finishedRoot = m_root;
    const QString incomplete = QStringLiteral("Some directories could not be read; missing-file detection was skipped");
    const QString error = !m_fingerprintError.isEmpty()
        ? QStringLiteral("Scan aborted: could not read known tracks under %1 (%2)").arg(finishedRoot, m_fingerprintError)
        : m_scanError.isEmpty() ? QString() : QStringLiteral("Scan failed: %1").arg(m_scanError);
    if (sourceScan) ingest().stampScanRoot(m_rootId, !error.isEmpty() ? error
        : canceled ? QStringLiteral("Canceled") : m_incomplete ? incomplete : QString());
    m_rootId = 0; m_root.clear();
    emit finished({enumerated, indexed, skipped, canceled, false, m_incomplete, error});
    emit libraryChanged();
    if (!error.isEmpty()) { emit notice(error, 10000); return; }
    const int pendingFill = m_database.enumeratedOnlyCount();
    const QString summary = canceled
        ? QStringLiteral("Scan canceled: %1 enumerated, %2 unchanged").arg(enumerated).arg(skipped)
        : pendingFill > 0
            ? QStringLiteral("Scan complete: %1 files (%2 changed, %3 unchanged), reading metadata for %4 in the background")
                  .arg(enumerated).arg(indexed).arg(skipped).arg(pendingFill)
            : QStringLiteral("Scan complete: %1 files (%2 changed, %3 unchanged)").arg(enumerated).arg(indexed).arg(skipped);
    emit notice(summary, 10000);
    if (m_incomplete) emit notice(incomplete, 10000);
    else if (!canceled && !m_pendingRoots.isEmpty()) emit notice(QStringLiteral("Source scan complete: %1").arg(finishedRoot), 3000);
    else if (sourceScan && !canceled) emit notice(QStringLiteral("Source scans complete"), 10000);
}
void ScanService::setLocalSource(bool local)
{
    m_local = local;
    if (!local && m_fill) m_fill->cancel();
    if (local) pumpMetadataFill();
}
void ScanService::ensureDirectoryScanned(const QString &directory)
{
    if (directory.isEmpty() || !m_local) return;
    m_priorityDirectory = directory;
    pumpMetadataFill();
}
void ScanService::pumpMetadataFill()
{
    if (m_stopping || running() || !m_local) { endSessionIfIdle(); return; }
    if (!m_fillError.isEmpty()) { endSessionIfIdle(); return; }
    QStringList paths;
    if (!m_priorityDirectory.isEmpty()) {
        paths = m_database.enumeratedOnlyPaths(m_priorityDirectory, 256);
        if (paths.isEmpty()) m_priorityDirectory.clear();
    }
    if (paths.isEmpty()) paths = m_database.enumeratedOnlyPaths({}, 512);
    if (paths.isEmpty()) { endSessionIfIdle(); return; }
    startMetadataFill(paths);
}
void ScanService::startMetadataFill(const QStringList &paths)
{
    if (m_stopping || running() || paths.isEmpty()) return;
    beginSession();
    ScanPipeline::Options options;
    options.lowPriority = true;
    options.batchSize = 64;
    options.profile = static_cast<ScanPipeline::Profile>(profile());
    options.delivery = std::make_shared<ScanDelivery>();
    auto *thread = new QThread(this);
    auto *pipeline = new ScanPipeline(QFileInfo(paths.first()).absolutePath(), paths, options);
    m_fillThread = thread; m_fill = pipeline;
    pipeline->moveToThread(thread);
    connect(thread, &QThread::started, pipeline, &ScanPipeline::run);
    m_fillRun = ingest().attach(pipeline, options.delivery);
    connect(pipeline, &ScanPipeline::progress, this, [this](qint64 enumerated, qint64 total, qint64 processed, const QString &phase) {
        ScanProgress value{enumerated, total, processed, 0, phase, true};
        // One indexed count per batch gives the fill's live backlog without
        // moving a database read onto the window.
        if (phase == QStringLiteral("filling") && total > 0)
            value.remaining = m_database.enumeratedOnlyCount();
        emit progress(value);
    });
    connect(pipeline, &ScanPipeline::finished, this, [this, thread = QPointer<QThread>(thread)](qint64 a, qint64 b, qint64 c, bool canceled) {
        m_fill = nullptr;
        finishFill(a,b,c,canceled);
        ingest().whenCommitted([thread] { if (thread) thread->quit(); });
    });
    connect(thread, &QThread::finished, pipeline, &QObject::deleteLater);
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    connect(thread, &QThread::finished, this, [this] {
        m_fillThread = nullptr; m_fill = nullptr;
        if (m_stopping) endSessionIfIdle(); else pumpMetadataFill();
    });
    thread->start();
}
void ScanService::finishFill(qint64 enumerated, qint64 indexed, qint64 skipped, bool canceled)
{
    const QString error = m_fillError.isEmpty() ? QString() : QStringLiteral("Metadata fill stopped: %1").arg(m_fillError);
    const bool drained = error.isEmpty() && m_database.enumeratedOnlyPaths({}, 1).isEmpty();
    emit finished({enumerated,indexed,skipped,canceled,true,false,error,drained});
    emit libraryChanged();
    if (!error.isEmpty()) emit notice(error, 10000);
    else if (drained) emit notice(QStringLiteral("Library metadata complete"), 4000);
}
void ScanService::cancel()
{
    m_pendingRoots.clear(); m_force = false;
    if (m_scan) m_scan->cancel();
}
void ScanService::shutdown()
{
    if (m_stopping) return;
    m_stopping = true;
    cancel();
    if (m_fill) m_fill->cancel();
    endSessionIfIdle();
}
