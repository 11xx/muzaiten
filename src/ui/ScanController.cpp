#include "ui/ScanController.h"
#include "ui/MainWindow.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "player/PlayerCore.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanIngestService.h"
#include "scanner/ScanPipeline.h"
#include "ui/PlaylistView.h"
#include "ui/SearchView.h"

#include <QDir>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QStatusBar>
#include <QThread>
#include <QTimer>
#include <QUuid>

Q_DECLARE_LOGGING_CATEGORY(uiLog)

namespace {
QString cleanDirectoryPath(const QString &path) { return QDir::cleanPath(QFileInfo(path).absoluteFilePath()); }
QVector<ScanRoot> deduplicatedScanRoots(QVector<ScanRoot> roots)
{
    QVector<ScanRoot> deduped;
    for (ScanRoot &root : roots) {
        root.path = cleanDirectoryPath(root.path);
        if (root.path.isEmpty()) continue;
        bool covered = false;
        for (const ScanRoot &existing : std::as_const(deduped)) {
            if (root.path == existing.path || root.path.startsWith(existing.path + QDir::separator())) {
                covered = true;
                break;
            }
        }
        if (!covered) deduped.push_back(root);
    }
    return deduped;
}
}

ScanController::ScanController(MainWindow &window) : QObject(&window), m_window(window) {}

ScanController::~ScanController() = default;

ScanIngestService &ScanController::ingest()
{
    if (!m_ingest) {
        m_ingest = std::make_unique<ScanIngestService>(m_window.databasePath());
        // Each notification follows its commit, so a refresh it schedules reads
        // the committed rows over the window's connection.
        connect(m_ingest.get(), &ScanIngestService::placeholdersCommitted, this, [this] {
            // Placeholders only surface in the directory/file view; coalesce the
            // refresh with the rest of the ingest so a flood of new paths doesn't
            // rebuild per chunk.
            scheduleIncrementalRefresh();
        });
        connect(m_ingest.get(), &ScanIngestService::tracksCommitted, this, [this](quint64, const QVector<Track> &tracks) {
            m_window.patchQueueTracksFromMetadata(tracks);
            scheduleIncrementalRefresh();
        });
        connect(m_ingest.get(), &ScanIngestService::missingMarked, this, [this](quint64, const QStringList &paths, int marked) {
            tracksMarkedMissing(paths, marked);
        });
        connect(m_ingest.get(), &ScanIngestService::failed, this, &ScanController::ingestFailed);
    }
    return *m_ingest;
}

void ScanController::startScan(const QString &rootPath)
{
    startScan(rootPath, 0);
}

void ScanController::startScan(const QString &rootPath, int scanRootId)
{
    if (m_window.m_scanThread != nullptr) {
        m_window.statusBar()->showMessage(QStringLiteral("A scan is already running"), 5000);
        return;
    }

    const QString cleanRoot = cleanDirectoryPath(rootPath);
    qCInfo(uiLog) << "starting scan" << rootPath;
    m_enumerationIncomplete = false;
    m_fingerprintError.clear();
    m_scanError.clear();
    m_fillError.clear();
    m_window.m_activeScanRootId = scanRootId;
    m_window.m_activeScanRootPath = cleanRoot;
    m_window.statusBar()->showMessage(QStringLiteral("Scanning %1").arg(m_window.m_activeScanRootPath));
    m_window.m_scanProgress->setVisible(true);
    m_window.m_stopScanButton->setEnabled(true);
    m_window.m_stopScanButton->setVisible(true);
    ensureIngestSession();
    // A foreground scan supersedes the background fill; pause it (it resumes once
    // the scan finishes and re-pumps the placeholder backlog).
    if (m_window.m_fillPipeline != nullptr) {
        m_window.m_fillPipeline->cancel();
    }

    ScanPipeline::Options options;
    options.forceFullRescan = m_window.m_forceFullRescan;
    options.profile = static_cast<ScanPipeline::Profile>(scanProfileSetting());
    options.guessPlaceholders = guessedPlaceholdersEnabled();
    options.delivery = std::make_shared<ScanDelivery>();
    // Every known track under the root is read on the scan thread, over its own
    // read-only connection, so a large library does not stall the window. The
    // pipeline treats paths absent from the map as new and cannot mark those
    // records missing, so a failed read ends the scan before enumeration.
    options.loadFingerprints = [databasePath = m_window.databasePath(), cleanRoot] {
        Database database(QStringLiteral("scan-fingerprints-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
        if (!database.openReadOnly(databasePath)) {
            return std::expected<QHash<QString, TrackFingerprint>, QString>(std::unexpected(database.lastError()));
        }
        return database.trackFingerprints(cleanRoot);
    };

    m_window.m_scanThread = new QThread(this);
    m_window.m_scanPipeline = new ScanPipeline(m_window.m_activeScanRootPath, scanRootId, {}, options);
    m_window.m_scanPipeline->moveToThread(m_window.m_scanThread);

    connect(m_window.m_scanThread, &QThread::started, m_window.m_scanPipeline, &ScanPipeline::run);
    // Placeholder chunks, tag batches and missing paths go from the scan thread
    // straight to the ingestion service; this thread sees their commits.
    m_scanRun = ingest().attach(m_window.m_scanPipeline, options.delivery);
    connect(m_window.m_scanPipeline, &ScanPipeline::progress, this,
            [this](qint64 enumerated, qint64 toProcess, qint64 processed, const QString &phase) {
                // The foreground pass only enumerates and re-reads *changed* files;
                // new files are deferred to the background metadata fill.
                if (phase == QStringLiteral("enumerating")) {
                    m_window.statusBar()->showMessage(QStringLiteral("Scanning: enumerating files..."));
                } else if (toProcess > 0) {
                    m_window.statusBar()->showMessage(QStringLiteral("Scanning: re-read %1 of %2 changed (%3 found)")
                                                 .arg(processed).arg(toProcess).arg(enumerated));
                } else {
                    m_window.statusBar()->showMessage(QStringLiteral("Scanning: %1 files found").arg(enumerated));
                }
            });
    connect(m_window.m_scanPipeline, &ScanPipeline::enumerationIncomplete, this, [this] { m_enumerationIncomplete = true; });
    connect(m_window.m_scanPipeline, &ScanPipeline::fingerprintsUnavailable, this, [this](const QString &error) {
        // A library that cannot be read would fail every queued root the same
        // way, so the queued run ends with this one error.
        m_fingerprintError = error;
        m_window.m_pendingScanRoots.clear();
        m_window.m_forceFullRescan = false;
    });
    connect(m_window.m_scanPipeline, &ScanPipeline::finished, this,
            [this, thread = QPointer<QThread>(m_window.m_scanThread)](qint64 enumerated, qint64 indexed, qint64 skipped, bool canceled) {
                finishScan(enumerated, indexed, skipped, canceled);
                // The run ends once its last write, the root's stamp, is committed.
                ingest().whenCommitted([thread] {
                    if (thread != nullptr) {
                        thread->quit();
                    }
                });
            });
    connect(m_window.m_scanThread, &QThread::finished, m_window.m_scanPipeline, &QObject::deleteLater);
    connect(m_window.m_scanThread, &QThread::finished, m_window.m_scanThread, &QObject::deleteLater);
    connect(m_window.m_scanThread, &QThread::finished, this, [this]() {
        m_window.m_scanThread = nullptr;
        m_window.m_scanPipeline = nullptr;
        if (!m_scanError.isEmpty()) {
            // The library could not take this scan's writes; a fill would hit
            // the same error, so the run ends here.
            endIngestSessionIfIdle();
        } else if (!m_window.m_pendingScanRoots.isEmpty()) {
            startNextQueuedSourceScan();
        } else {
            m_window.m_forceFullRescan = false;
            pumpMetadataFill();  // lazily tag-read the placeholders this scan created
        }
    });

    m_window.m_scanThread->start();
}

void ScanController::finishScanWithoutFingerprints()
{
    // Nothing was enumerated, written or marked. The scan thread's exit resumes
    // the placeholder fill an earlier root of this run may have left.
    const QString rootPath = m_window.m_activeScanRootPath;
    const QString message = QStringLiteral("Scan aborted: could not read known tracks under %1 (%2)")
                                 .arg(rootPath, m_fingerprintError);
    qCWarning(uiLog) << "scan aborted before enumeration:" << rootPath << m_fingerprintError;
    if (m_window.m_activeScanRootId > 0) {
        ingest().stampScanRoot(m_window.m_activeScanRootId, message);
    }
    m_window.m_activeScanRootId = 0;
    m_window.m_activeScanRootPath.clear();
    m_window.m_scanProgress->setVisible(false);
    m_window.m_stopScanButton->setVisible(false);
    m_window.m_stopScanButton->setEnabled(false);
    m_window.statusBar()->showMessage(message, 10000);
}

void ScanController::scanEnabledSourceDirectories()
{
    scanSourceRoots(m_window.m_database->enabledScanRoots());
}

void ScanController::forceRescanEnabledSourceDirectories()
{
    if (m_window.m_scanThread != nullptr) {
        m_window.statusBar()->showMessage(QStringLiteral("A scan is already running"), 5000);
        return;
    }
    m_window.m_forceFullRescan = true;
    scanSourceRoots(m_window.m_database->enabledScanRoots());
}

void ScanController::scanSourceRoots(const QVector<ScanRoot> &roots)
{
    if (m_window.m_scanThread != nullptr) {
        m_window.statusBar()->showMessage(QStringLiteral("A scan is already running"), 5000);
        return;
    }

    m_window.m_pendingScanRoots = deduplicatedScanRoots(roots);
    if (m_window.m_pendingScanRoots.isEmpty()) {
        m_window.statusBar()->showMessage(QStringLiteral("No scan-enabled source directories"), 5000);
        return;
    }
    startNextQueuedSourceScan();
}

void ScanController::startNextQueuedSourceScan()
{
    if (m_window.m_scanThread != nullptr || m_window.m_pendingScanRoots.isEmpty()) {
        return;
    }

    const ScanRoot root = m_window.m_pendingScanRoots.takeFirst();
    startScan(root.path, root.id);
}

void ScanController::cancelScan()
{
    if (m_window.m_scanPipeline == nullptr) {
        return;
    }

    m_window.m_scanPipeline->cancel();
    m_window.m_pendingScanRoots.clear();
    m_window.m_forceFullRescan = false;
    m_window.m_stopScanButton->setEnabled(false);
    m_window.statusBar()->showMessage(QStringLiteral("Canceling scan..."), 5000);
}

void ScanController::ingestFailed(quint64 run, const QString &error)
{
    // The service reports only a run's first rejected write and has closed its
    // gate; the producer ends as canceled and the run reports this error once.
    if (run == m_scanRun) {
        if (m_scanError.isEmpty()) {
            m_scanError = error;
        }
        // The queued roots would fail against the same database.
        m_window.m_pendingScanRoots.clear();
        m_window.m_forceFullRescan = false;
    } else if (run == m_fillRun && m_fillError.isEmpty()) {
        m_fillError = error;
    }
}

void ScanController::scheduleIncrementalRefresh()
{
    // Throttle (not debounce): during a continuous scan/fill, batches arrive faster
    // than the interval, so we refresh at most once per window while dirty rather
    // than never until the stream pauses. Keeps the browse/explorer filling in
    // light chunks without rebuilding on every batch.
    if (m_window.m_incrementalRefreshTimer == nullptr) {
        m_window.m_incrementalRefreshTimer = new QTimer(this);
        m_window.m_incrementalRefreshTimer->setSingleShot(true);
        connect(m_window.m_incrementalRefreshTimer, &QTimer::timeout, this, [this]() {
            if (m_window.m_incrementalRefreshDirty) {
                m_window.m_incrementalRefreshDirty = false;
                m_window.refreshArtists();
                m_window.refreshLibraryFileExplorer();
            }
        });
    }
    m_window.m_incrementalRefreshDirty = true;
    if (!m_window.m_incrementalRefreshTimer->isActive()) {
        m_window.m_incrementalRefreshTimer->start(1500);
    }
}

void ScanController::flushIncrementalRefresh()
{
    if (m_window.m_incrementalRefreshTimer != nullptr) {
        m_window.m_incrementalRefreshTimer->stop();
    }
    m_window.m_incrementalRefreshDirty = false;
    m_window.refreshArtists();
    m_window.refreshLibraryFileExplorer();
}

int ScanController::scanProfileSetting() const
{
    const QString value = m_window.m_state->setting(QStringLiteral("scan.profile"), QStringLiteral("balanced"));
    if (value == QStringLiteral("background")) {
        return 0;
    }
    if (value == QStringLiteral("turbo")) {
        return 2;
    }
    return 1;
}

int ScanController::analysisPowerSetting() const
{
    const QString value = m_window.m_state->setting(QStringLiteral("analysis.power"), QStringLiteral("background"));
    if (value == QStringLiteral("balanced")) {
        return 1;
    }
    if (value == QStringLiteral("turbo")) {
        return 2;
    }
    return 0;
}

bool ScanController::guessedPlaceholdersEnabled() const
{
    return m_window.m_state->setting(QStringLiteral("scan.guessedPlaceholders"), QStringLiteral("1")) != QStringLiteral("0");
}

void ScanController::ensureIngestSession()
{
    if (!m_window.m_ingestSessionActive) {
        ingest().beginSession();
        m_window.m_ingestSessionActive = true;
    }
}

void ScanController::endIngestSessionIfIdle()
{
    if (m_window.m_ingestSessionActive && m_window.m_scanThread == nullptr && m_window.m_fillThread == nullptr) {
        ingest().endSession();
        m_window.m_ingestSessionActive = false;
    }
}

QStringList ScanController::nextFillChunk()
{
    // Prefer the directory the user is looking at (on-access prioritization),
    // then drain the rest of the backlog in bounded chunks.
    if (!m_window.m_priorityFillDir.isEmpty()) {
        const QStringList dirPaths = m_window.m_database->enumeratedOnlyPaths(m_window.m_priorityFillDir, 256);
        if (!dirPaths.isEmpty()) {
            return dirPaths;
        }
        m_window.m_priorityFillDir.clear();
    }
    return m_window.m_database->enumeratedOnlyPaths({}, 512);
}

void ScanController::pumpMetadataFill()
{
    // One ingest worker at a time: never run a fill alongside a foreground scan or
    // another fill — that would double-read files and thrash a slow/HDD mount.
    if (m_window.m_scanThread != nullptr || m_window.m_fillThread != nullptr || m_window.m_librarySource != LibrarySource::Local) {
        return;
    }
    // A fill that could not write waits for the next scan instead of retrying
    // the same paths against the same error.
    if (!m_fillError.isEmpty()) {
        endIngestSessionIfIdle();
        return;
    }
    const QStringList chunk = nextFillChunk();
    if (chunk.isEmpty()) {
        endIngestSessionIfIdle();
        return;
    }
    startMetadataFill(chunk);
}

void ScanController::startMetadataFill(const QStringList &paths)
{
    if (paths.isEmpty() || m_window.m_fillThread != nullptr || m_window.m_scanThread != nullptr) {
        return;
    }
    ensureIngestSession();

    ScanPipeline::Options options;
    options.lowPriority = true;
    options.batchSize = 64;  // small batches keep the UI fill smooth
    options.profile = static_cast<ScanPipeline::Profile>(scanProfileSetting());
    options.delivery = std::make_shared<ScanDelivery>();

    const QString hint = QFileInfo(paths.first()).absolutePath();
    m_window.m_fillThread = new QThread(this);
    m_window.m_fillPipeline = new ScanPipeline(hint, paths, options);
    m_window.m_fillPipeline->moveToThread(m_window.m_fillThread);
    connect(m_window.m_fillThread, &QThread::started, m_window.m_fillPipeline, &ScanPipeline::run);
    m_fillRun = ingest().attach(m_window.m_fillPipeline, options.delivery);
    connect(m_window.m_fillPipeline, &ScanPipeline::progress, this,
            [this](qint64, qint64 toProcess, qint64 processed, const QString &phase) {
                Q_UNUSED(processed);
                if (phase == QStringLiteral("filling") && toProcess > 0) {
                    // Show the live backlog (this chunk + everything still queued),
                    // not just the chunk size — one cheap indexed COUNT per batch.
                    m_window.statusBar()->showMessage(
                        QStringLiteral("Filling metadata: %1 tracks remaining").arg(m_window.m_database->enumeratedOnlyCount()),
                        2000);
                }
            });
    connect(m_window.m_fillPipeline, &ScanPipeline::finished, this, &ScanController::finishMetadataFill);
    connect(m_window.m_fillPipeline, &ScanPipeline::finished, m_window.m_fillThread, &QThread::quit);
    connect(m_window.m_fillThread, &QThread::finished, m_window.m_fillPipeline, &QObject::deleteLater);
    connect(m_window.m_fillThread, &QThread::finished, m_window.m_fillThread, &QObject::deleteLater);
    connect(m_window.m_fillThread, &QThread::finished, this, [this]() {
        m_window.m_fillThread = nullptr;
        m_window.m_fillPipeline = nullptr;
        pumpMetadataFill();  // next chunk, or end the ingest session when drained
    });
    m_window.m_fillThread->start();
}

void ScanController::finishMetadataFill(qint64 enumerated, qint64 indexed, qint64 skipped, bool canceled)
{
    Q_UNUSED(enumerated);
    Q_UNUSED(indexed);
    Q_UNUSED(skipped);
    Q_UNUSED(canceled);
    if (!m_fillError.isEmpty()) {
        const QString message = QStringLiteral("Metadata fill stopped: %1").arg(m_fillError);
        qCWarning(uiLog).noquote() << message;
        flushIncrementalRefresh();
        m_window.statusBar()->showMessage(message, 10000);
        return;
    }
    // Each committed batch already refreshed the views incrementally during the chunk;
    // when the whole backlog is drained, do a final browse + search-index refresh.
    if (m_window.m_database->enumeratedOnlyPaths({}, 1).isEmpty()) {
        qCInfo(uiLog) << "background metadata fill complete";
        flushIncrementalRefresh();
        if (m_window.m_searchView != nullptr) {
            m_window.m_searchView->invalidateIndex(m_window.databasePath());
        }
        m_window.statusBar()->showMessage(QStringLiteral("Library metadata complete"), 4000);
    }
}

void ScanController::ensureDirectoryScanned(const QString &directory)
{
    if (directory.isEmpty() || m_window.m_librarySource != LibrarySource::Local) {
        return;
    }
    if (m_window.m_database->enumeratedOnlyPaths(directory, 1).isEmpty()) {
        return;  // nothing pending in this directory
    }
    // Jump this directory to the front of the fill so opening it reads its tags now.
    m_window.m_priorityFillDir = directory;
    pumpMetadataFill();
}

void ScanController::finishScan(qint64 enumerated, qint64 indexed, qint64 skipped, bool canceled)
{
    if (!m_fingerprintError.isEmpty()) {
        finishScanWithoutFingerprints();
        return;
    }
    // This is the foreground pass finishing (enumerate + re-read changed files), not
    // the whole library: new files were turned into placeholders and their metadata
    // is read lazily by the background fill. Report both phases honestly.
    const int pendingFill = m_window.m_database->enumeratedOnlyCount();
    qCInfo(uiLog).nospace() << "scan pass finished: enumerated " << enumerated
                            << ", re-read " << indexed << " changed, " << skipped << " unchanged, "
                            << pendingFill << " queued for background metadata fill"
                            << (canceled ? " (canceled)" : "");
    const bool sourceScan = m_window.m_activeScanRootId > 0;
    const QString finishedRootPath = m_window.m_activeScanRootPath;
    const QString incompleteMessage = QStringLiteral("Some directories could not be read; missing-file detection was skipped");
    const QString failedMessage = m_scanError.isEmpty() ? QString() : QStringLiteral("Scan failed: %1").arg(m_scanError);
    if (sourceScan) {
        ingest().stampScanRoot(m_window.m_activeScanRootId,
            !failedMessage.isEmpty() ? failedMessage
            : canceled ? QStringLiteral("Canceled") : m_enumerationIncomplete ? incompleteMessage : QString());
    }
    m_window.m_activeScanRootId = 0;
    m_window.m_activeScanRootPath.clear();
    m_window.m_scanProgress->setVisible(false);
    m_window.m_stopScanButton->setVisible(false);
    m_window.m_stopScanButton->setEnabled(false);
    QString summary;
    if (!failedMessage.isEmpty()) {
        summary = failedMessage;
    } else if (canceled) {
        summary = QStringLiteral("Scan canceled: %1 enumerated, %2 unchanged").arg(enumerated).arg(skipped);
    } else if (pendingFill > 0) {
        summary = QStringLiteral("Scan complete: %1 files (%2 changed, %3 unchanged), reading metadata for %4 in the background")
                      .arg(enumerated).arg(indexed).arg(skipped).arg(pendingFill);
    } else {
        summary = QStringLiteral("Scan complete: %1 files (%2 changed, %3 unchanged)")
                      .arg(enumerated).arg(indexed).arg(skipped);
    }
    m_window.statusBar()->showMessage(summary, 10000);
    flushIncrementalRefresh();
    // Rebuild the search index with fresh library data
    if (!canceled && m_window.m_searchView != nullptr) {
        m_window.m_searchView->invalidateIndex(m_window.databasePath());
    }
    if (!failedMessage.isEmpty()) {
        qCWarning(uiLog).noquote() << failedMessage;
    } else if (m_enumerationIncomplete) {
        m_window.statusBar()->showMessage(incompleteMessage, 10000);
    } else if (!canceled && !m_window.m_pendingScanRoots.isEmpty()) {
        m_window.statusBar()->showMessage(QStringLiteral("Source scan complete: %1").arg(finishedRootPath), 3000);
    } else if (sourceScan && !canceled) {
        m_window.statusBar()->showMessage(QStringLiteral("Source scans complete"), 10000);
    }
}

void ScanController::tracksMarkedMissing(const QStringList &paths, int marked)
{
    if (marked <= 0) {
        return;
    }
    m_window.m_player->markTracksMissing(paths);
    if (m_window.m_playlistDb != nullptr && m_window.m_playlistDb->markItemsMissing(paths) > 0 && m_window.m_playlistView != nullptr) {
        m_window.m_playlistView->reloadItems();
        m_window.m_playlistView->reloadPlaylists();
    }
    qCInfo(uiLog) << "marked" << marked << "tracks missing";
}
