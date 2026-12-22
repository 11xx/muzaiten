#include "runtime/ScanService.h"
#include "core/MediaRef.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "scanner/DirectoryExclusion.h"
#include "scanner/ScanDelivery.h"
#include "core/QtEventLoopBridge.h"
#include "scanner/ScanPipeline.h"
#include <algorithm>
#include <filesystem>
#include <QJsonDocument>
#include <QPointer>
#include <QThread>
#include <utility>

namespace {
QString cleanAbsolutePath(const QString &path)
{
    if (path.isEmpty()) return {};
    std::error_code ec;
    std::filesystem::path p(path.toUtf8().toStdString());
    if (p.is_relative()) p = std::filesystem::absolute(p, ec);
    std::string norm = p.lexically_normal().string();
    while (norm.size() > 1 && norm.back() == '/') norm.pop_back();
    return QString::fromUtf8(norm.data(), static_cast<qsizetype>(norm.size()));
}

QString absoluteParentPath(const QString &path)
{
    if (path.isEmpty()) return {};
    std::error_code ec;
    std::filesystem::path p(path.toUtf8().toStdString());
    if (p.is_relative()) p = std::filesystem::absolute(p, ec);
    std::string parent = p.lexically_normal().parent_path().string();
    while (parent.size() > 1 && parent.back() == '/') parent.pop_back();
    return QString::fromUtf8(parent.data(), static_cast<qsizetype>(parent.size()));
}
} // namespace

ScanService::ScanService(std::unique_ptr<ScanStore> store, SettingsStore &settings, QObject *parent)
    : QObject(parent), m_store(std::move(store)), m_settings(settings)
{
    m_persistedFillPaused = m_settings.setting(QStringLiteral("scan.fillPaused"), QStringLiteral("0")) == QLatin1String("1");
    m_pauseFill = m_persistedFillPaused;
    const auto alive = m_alive.token();
    m_store->bindingNotice.connect(alive, [this](const QString &message) { emit notice(message, 5000); });
    m_store->stopped.connect(alive, [this] { emit stopped(); });
    m_store->placeholdersCommitted.connect(alive, [this](quint64, qsizetype) { emit libraryChanged(); });
    m_store->tracksCommitted.connect(alive, [this](quint64, QVector<Track> tracks) {
        emit tracksCommitted(std::move(tracks));
        emit libraryChanged();
    });
    m_store->missingCommitted.connect(alive, [this](const QStringList &paths) {
        emit tracksMarkedMissing(paths);
        emit libraryChanged();
    });
    m_store->presentCommitted.connect(alive, [this](const QStringList &paths) {
        emit tracksMarkedPresent(paths);
        emit libraryChanged();
    });
    m_store->playlistsChanged.connect(alive, [this] { emit playlistsChanged(); });
    m_store->failed.connect(alive, [this](quint64 run, const QString &error) {
        if (run == m_scanRun) {
            if (m_scanError.isEmpty()) m_scanError = error;
            m_pendingRoots.clear();
            m_force = false;
        } else if (run == m_fillRun && m_fillError.isEmpty()) {
            m_fillError = error;
        }
    });
}

ScanService::~ScanService()
{
    m_alive.invalidate();
    if (m_scanThread.joinable()) m_scanThread.join();
    if (m_fillThread.joinable()) m_fillThread.join();
    Q_ASSERT(idle());
}
bool ScanService::running() const { return m_scanActive || m_fillActive; }
bool ScanService::scanning() const { return m_scanActive; }
bool ScanService::idle() const { return !running() && (!m_stopping || m_store->isStopped()); }
int ScanService::pendingFillCount() const { return m_store ? std::max(0, m_store->pendingCount()) : 0; }
bool ScanService::fillPaused() const { return m_persistedFillPaused; }
bool ScanService::settling() const { return m_settling; }

void ScanService::setFillPausedPersisted(bool paused)
{
    const bool changed = m_persistedFillPaused != paused;
    m_persistedFillPaused = paused;
    m_settings.setSetting(QStringLiteral("scan.fillPaused"), paused ? QStringLiteral("1") : QStringLiteral("0"));
    if (changed) emit fillStateChanged();
}

void ScanService::setSettling(bool settling)
{
    if (m_settling == settling) return;
    m_settling = settling;
    emit fillStateChanged();
}

int ScanService::profile() const
{
    const auto value = m_settings.setting(QStringLiteral("scan.profile"), QStringLiteral("balanced"));
    return value == QStringLiteral("background") ? 0 : value == QStringLiteral("turbo") ? 2 : 1;
}
void ScanService::beginSession()
{
    if (!m_session) {
        m_store->beginSession();
        m_deferredInSession = 0;
        m_session = true;
    }
}
void ScanService::endSessionIfIdle()
{
    if (running()) return;
    setSettling(false);
    if (m_session) { m_store->endSession(); m_session = false; }
    if (m_persistedFillPaused && pendingFillCount() == 0) {
        m_pauseFill = false;
        setFillPausedPersisted(false);
    }
    emit busyChanged(false);
    if (m_stopping) m_store->shutdown();
}
void ScanService::scanEnabledSourceDirectories(bool force) { scanSourceRoots(m_store->enabledRoots(), force); }
void ScanService::scanSourceRoots(QVector<ScanRoot> roots, bool force)
{
    if (m_stopping || m_scanActive) { emit notice(QStringLiteral("A scan is already running"), 5000); return; }
    m_pendingRoots.clear();
    const auto covers = [](const QString &parent, const QString &path) {
        return path.startsWith(parent) && (path.size() == parent.size()
            || parent.endsWith(u'/') || path.at(parent.size()) == u'/');
    };
    for (auto &root : roots) {
        if (root.path.trimmed().isEmpty() || isExtensionMedia(root.path)) continue;
        root.path = cleanAbsolutePath(root.path);
        if (std::ranges::any_of(m_pendingRoots, [&](const ScanRoot &existing) { return covers(existing.path, root.path); }))
            continue;
        m_pendingRoots.removeIf([&](const ScanRoot &existing) { return covers(root.path, existing.path); });
        m_pendingRoots.append(root);
    }
    m_force = force;
    if (m_pendingRoots.isEmpty()) { emit notice(QStringLiteral("No scan-enabled source directories"), 5000); return; }
    m_pauseFill = false;
    setFillPausedPersisted(false);
    startNext();
}
void ScanService::startNext()
{
    if (m_stopping || m_scanActive || m_pendingRoots.isEmpty()) return;
    const auto root = m_pendingRoots.takeFirst();
    scanDirectory(root.path, root.id);
}
void ScanService::startScan(const QString &root, int rootId)
{
    if (!m_stopping && !m_scanActive) {
        m_pauseFill = false;
        setFillPausedPersisted(false);
    }
    scanDirectory(root, rootId);
}

void ScanService::scanDirectory(const QString &root, int rootId)
{
    if (m_stopping || m_scanActive) { emit notice(QStringLiteral("A scan is already running"), 5000); return; }
    if (root.trimmed().isEmpty()) { emit notice(QStringLiteral("Choose a source directory to scan"),5000); return; }
    if (isExtensionMedia(root)) { emit notice(QStringLiteral("Extension media cannot be scanned as a directory"),5000); return; }
    const QString rootPath = cleanAbsolutePath(root);
    m_incomplete.clear();
    m_rootUnavailable = false;
    m_scanError.clear(); m_fingerprintError.clear();
    if (!m_fillActive) m_fillError.clear();
    beginSession();
    if (m_fill) {
        m_fill->cancel();
        m_store->cancelRun(m_fillRun);
    }
    ScanPipeline::Options options;
    options.forceFullRescan = m_force;
    options.profile = static_cast<ScanPipeline::Profile>(profile());
    options.guessPlaceholders = m_settings.setting(QStringLiteral("scan.guessedPlaceholders"), QStringLiteral("1")) != QStringLiteral("0");
    options.excludedDirectories = excludedDirectories(m_settings);
    options.delivery = std::make_shared<ScanDelivery>();
    if (!m_store->ownsFilePlacements())
        options.loadFingerprints = [store = m_store.get(), rootPath] { return store->fingerprints(rootPath); };
    if (m_scanThread.joinable()) m_scanThread.join();
    auto pipeline = std::make_shared<ScanPipeline>(rootPath, rootId, QHash<QString, TrackFingerprint>{}, options);
    m_scanActive = true;
    m_scanOwned = pipeline;
    m_scan = pipeline.get();
    auto *ownerLoop = &muzaiten::core::currentOrQtBridgedEventLoop();
    const auto alive = m_alive.token();
    const auto run = m_store->attach(pipeline.get(), ScanStore::Kind::Directory, rootPath, rootId, options.delivery);
    m_scanRun = run.id;
    pipeline->progress.connect(alive, [this, ownerLoop, alive](qint64 enumerated, qint64 total, qint64 processed, const QString &phase) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, enumerated, total, processed, phase]() {
            emit progress({enumerated, total, processed, 0, phase, false});
        });
    });
    pipeline->enumerationIncomplete.connect(alive, [this, ownerLoop, alive](const QString &reason, bool rootUnavailable) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, reason, rootUnavailable]() {
            m_incomplete = reason;
            m_rootUnavailable = rootUnavailable;
            m_pauseFill = true;
            emit notice(reason, 10000);
        });
    });
    pipeline->fingerprintsUnavailable.connect(alive, [this, ownerLoop, alive, rootPath](const QString &error) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, rootPath, error]() {
            m_fingerprintError = QStringLiteral("Scan aborted: could not read known tracks under %1 (%2)").arg(rootPath, error);
            m_pendingRoots.clear(); m_force = false;
        });
    });
    pipeline->finished.connect(alive,
            [this, ownerLoop, alive, run, delivery = options.delivery](qint64 enumerated, qint64 indexed, qint64 skipped, bool canceled) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, run, delivery, enumerated, indexed, skipped, canceled]() {
            if (!canceled && m_incomplete.isEmpty()) m_store->reconcileAvailability(run, delivery);
            setSettling(true);
            m_store->whenCommitted([this, run, delivery, enumerated, indexed, skipped, canceled] {
                m_scan = nullptr;
                const bool stopped = canceled || delivery->state().closed;
                const QString error = scanError();
                if (run.rootId > 0 || m_store->ownsFilePlacements()) {
                    auto availability = ScanRootAvailability::Unobserved;
                    if (!stopped && error.isEmpty()) {
                        if (m_incomplete.isEmpty()) availability = ScanRootAvailability::Available;
                        else if (m_rootUnavailable) availability = ScanRootAvailability::Unavailable;
                    }
                    m_store->stampRoot(run, !error.isEmpty() ? error : stopped ? QStringLiteral("Canceled") : m_incomplete,
                        availability);
                }
                m_store->whenCommitted([this, run, enumerated, indexed, skipped, stopped] {
                    if (stopped) m_pauseFill = true;
                    m_store->settleBindings(run.id, !stopped && scanError().isEmpty() && m_incomplete.isEmpty(),
                        [this, run, enumerated, indexed, skipped, stopped] {
                            const auto committed = m_store->ownsFilePlacements() ? m_store->committedCaptures(run.id) : indexed;
                            finishScan(run, enumerated, committed, skipped, stopped);
                            if (m_scanThread.joinable()) m_scanThread.join();
                            m_scanOwned.reset();
                            m_scanActive = false;
                            m_scan = nullptr;
                            emit busyChanged(false);
                            if (m_stopping || !m_scanError.isEmpty() || !m_fingerprintError.isEmpty()) endSessionIfIdle();
                            else if (!m_pendingRoots.isEmpty()) startNext();
                            else { m_force = false; pumpMetadataFill(); }
                        });
                });
            });
        });
    });
    emit busyChanged(true);
    emit notice(QStringLiteral("Scanning %1").arg(rootPath), 0);
    m_scanThread = std::jthread([pipeline]() { pipeline->run(); });
}
QString ScanService::scanError() const
{
    if (!m_fingerprintError.isEmpty()) return m_fingerprintError;
    return m_scanError.isEmpty() ? QString() : QStringLiteral("Scan failed: %1").arg(m_scanError);
}

void ScanService::finishScan(const ScanStore::Run &run, qint64 enumerated, qint64 indexed, qint64 skipped, bool canceled)
{
    setSettling(false);
    const QString error = scanError();
    const auto deferred = m_store->deferredCaptures(run.id);
    m_deferredInSession += deferred;
    emit finished({enumerated, indexed, skipped, canceled, false, !m_incomplete.isEmpty(), error, false, deferred});
    emit libraryChanged();
    if (!error.isEmpty()) { emit notice(error, 10000); return; }
    if (!m_incomplete.isEmpty() && !canceled) {
        emit notice(m_incomplete, 10000);
        return;
    }
    const int pendingFill = m_pauseFill ? 0 : m_store->pendingCount();
    const QString summary = canceled
        ? QStringLiteral("Scan canceled: %1 enumerated, %2 unchanged").arg(enumerated).arg(skipped)
        : pendingFill > 0
            ? QStringLiteral("Scan complete: %1 files (%2 changed, %3 unchanged), reading metadata for %4 in the background")
                  .arg(enumerated).arg(indexed).arg(skipped).arg(pendingFill)
            : QStringLiteral("Scan complete: %1 files (%2 changed, %3 unchanged)").arg(enumerated).arg(indexed).arg(skipped);
    emit notice(summary, 10000);
    if (!canceled && !m_pendingRoots.isEmpty()) emit notice(QStringLiteral("Source scan complete: %1").arg(run.rootPath), 3000);
    else if (run.rootId > 0 && !canceled && !m_pauseFill) emit notice(QStringLiteral("Source scans complete"), 10000);
}
void ScanService::setLocalSource(bool local)
{
    m_local = local;
    if (!local && m_fill) {
        m_fill->cancel();
        m_store->cancelRun(m_fillRun);
    }
    if (local) pumpMetadataFill();
}
void ScanService::ensureDirectoryScanned(const QString &directory)
{
    if (directory.isEmpty() || !m_local) return;
    m_priorityDirectory = m_store->ownsFilePlacements()
        ? cleanAbsolutePath(directory) : directory;
    pumpMetadataFill();
}
void ScanService::cancelQueuedPriority()
{
    if (m_priorityRequest.isEmpty()) return;
    ScanOutcome outcome;
    outcome.background = true;
    outcome.canceled = true;
    outcome.priorityRequest = std::exchange(m_priorityRequest, {});
    m_priorityFile.clear();
    emit finished(outcome);
}

void ScanService::requestPriorityMetadata(const QString &path, const QString &request)
{
    cancelQueuedPriority();
    m_priorityFile = path;
    m_priorityRequest = request;
    if (m_stopping || path.isEmpty() || !m_store->ownsFilePlacements()) {
        cancelQueuedPriority();
        return;
    }
    if (m_fill) m_fill->cancel();
    pumpMetadataFill();
}

void ScanService::pumpMetadataFill()
{
    if (!m_stopping && !m_fillActive && !m_priorityRequest.isEmpty()) {
        const QString path = std::exchange(m_priorityFile, {});
        const QString request = std::exchange(m_priorityRequest, {});
        startFill({path}, {}, request);
        return;
    }
    if (m_stopping || running() || !m_local) { endSessionIfIdle(); return; }
    if (m_pauseFill || !m_fillError.isEmpty()) { endSessionIfIdle(); return; }
    if (m_store->ownsFilePlacements()) {
        startFill({}, m_priorityDirectory);
        return;
    }
    QStringList paths;
    if (!m_priorityDirectory.isEmpty()) {
        paths = m_store->pendingPaths(m_priorityDirectory, 256);
        if (paths.isEmpty()) m_priorityDirectory.clear();
    }
    if (paths.isEmpty()) paths = m_store->pendingPaths({}, 512);
    if (paths.isEmpty()) { endSessionIfIdle(); return; }
    startMetadataFill(paths);
}
void ScanService::startMetadataFill(const QStringList &paths)
{
    if (m_stopping || running() || paths.isEmpty()) return;
    m_fillError.clear();
    m_pauseFill = false;
    setFillPausedPersisted(false);
    startFill(paths, {});
}

void ScanService::resumeFill()
{
    if (m_stopping) return;
    m_fillError.clear();
    m_pauseFill = false;
    setFillPausedPersisted(false);
    pumpMetadataFill();
}

void ScanService::discardPendingFill(std::function<void(bool ok, QString error)> done)
{
    if (m_stopping) {
        if (done) done(false, QStringLiteral("Scan service is shutting down"));
        return;
    }
    if (m_scanActive) {
        if (done) done(false, QStringLiteral("Cannot discard pending fill while a scan is running"));
        return;
    }
    if (m_fillActive) {
        cancelInternal(/*userInitiated=*/false);
    }
    m_pauseFill = false;
    setFillPausedPersisted(false);
    auto complete = [this, done = std::move(done)](bool ok, QString error) mutable {
        if (ok) {
            emit fillStateChanged();
            emit libraryChanged();
        }
        if (done) done(ok, std::move(error));
    };
    if (m_store) {
        m_store->clearPendingFill(std::move(complete));
    } else {
        complete(true, {});
    }
}

void ScanService::startFill(const QStringList &paths, const QString &priorityDirectory, const QString &request)
{
    if (m_stopping || m_fillActive || (m_scanActive && request.isEmpty())) return;
    m_fillError.clear();
    beginSession();
    ScanPipeline::Options options;
    options.lowPriority = true;
    options.batchSize = 64;
    options.profile = static_cast<ScanPipeline::Profile>(profile());
    options.delivery = std::make_shared<ScanDelivery>();
    if (m_fillThread.joinable()) m_fillThread.join();
    const auto hint = paths.isEmpty() ? priorityDirectory : absoluteParentPath(paths.first());
    auto pipeline = std::make_shared<ScanPipeline>(hint, paths, options);
    m_fillActive = true;
    m_fillOwned = pipeline;
    m_fill = pipeline.get();
    auto *ownerLoop = &muzaiten::core::currentOrQtBridgedEventLoop();
    const auto alive = m_alive.token();
    m_fillRun = m_store->attach(pipeline.get(), ScanStore::Kind::MetadataFill, {}, 0, options.delivery, priorityDirectory).id;
    pipeline->fingerprintsUnavailable.connect(alive, [this, ownerLoop, alive](const QString &error) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, error]() {
            m_fillError = error;
        });
    });
    pipeline->progress.connect(alive, [this, ownerLoop, alive](qint64 enumerated, qint64 total, qint64 processed, const QString &phase) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, enumerated, total, processed, phase]() {
            ScanProgress value{enumerated, total, processed, 0, phase, true};
            if (phase == QStringLiteral("filling") && total > 0)
                value.remaining = m_store->pendingCount();
            emit progress(value);
        });
    });
    pipeline->finished.connect(alive, [this, ownerLoop, alive, priorityDirectory, request](qint64 a, qint64 b, qint64 c, bool canceled) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, priorityDirectory, request, a, b, c, canceled]() {
            m_fill = nullptr;
            setSettling(true);
            m_store->whenCommitted([this, priorityDirectory, request, a, b, c, canceled] {
                const bool isolated = m_store->ownsFilePlacements();
                const bool priorityChanged = m_priorityDirectory != priorityDirectory;
                m_continueFill = m_fillError.isEmpty() && !m_pauseFill && !m_stopping
                    && (!isolated ? !canceled : (!request.isEmpty() || a > 0 || priorityChanged || canceled));
                if (isolated && !m_continueFill && !priorityChanged) m_priorityDirectory.clear();
                m_store->settleBindings(m_fillRun, !m_scanActive && a > 0 && !canceled && m_fillError.isEmpty() && !m_pauseFill,
                    [this, a, b, c, canceled, isolated, request] {
                        finishFill(a, isolated ? m_store->committedCaptures(m_fillRun) : b, c, canceled, request);
                        if (m_fillThread.joinable()) m_fillThread.join();
                        m_fillOwned.reset();
                        m_fillActive = false;
                        m_fill = nullptr;
                        if (m_stopping || (!m_continueFill && m_priorityRequest.isEmpty())) endSessionIfIdle(); else pumpMetadataFill();
                    });
            });
        });
    });
    m_fillThread = std::jthread([pipeline]() { pipeline->run(); });
}
void ScanService::finishFill(qint64 enumerated, qint64 indexed, qint64 skipped, bool canceled, const QString &request)
{
    setSettling(false);
    const QString error = m_fillError.isEmpty() ? QString() : QStringLiteral("Metadata fill stopped: %1").arg(m_fillError);
    const bool drained = request.isEmpty() && error.isEmpty() && (m_store->ownsFilePlacements()
        ? !canceled && enumerated == 0 : m_store->pendingPaths({}, 1).isEmpty());
    const auto deferred = m_store->deferredCaptures(m_fillRun);
    m_deferredInSession += deferred;
    emit finished({enumerated, indexed, skipped, canceled, true, false, error, drained, deferred, request});
    emit libraryChanged();
    if (!error.isEmpty()) emit notice(error, 10000);
    else if (drained && m_deferredInSession > 0)
        emit notice(QStringLiteral("%1 files await a metadata retry on the next scan").arg(m_deferredInSession), 10000);
    else if (drained) emit notice(QStringLiteral("Library metadata complete"), 4000);
}
void ScanService::cancelInternal(bool userInitiated)
{
    cancelQueuedPriority();
    m_pendingRoots.clear();
    m_force = false;
    const bool hadWork = running() || pendingFillCount() > 0;
    if (m_scan) m_scan->cancel();
    if (m_scanActive) m_store->cancelRun(m_scanRun);
    if (m_fillActive) {
        m_pauseFill = true;
        if (m_fill) m_fill->cancel();
        m_store->cancelRun(m_fillRun);
    }
    if (userInitiated && hadWork) {
        m_pauseFill = true;
        setFillPausedPersisted(true);
    }
}
void ScanService::cancel()
{
    cancelInternal(/*userInitiated=*/true);
}

std::vector<std::string> ScanService::excludedDirectories(const SettingsStore &settings)
{
    const QString raw = settings.setting(QStringLiteral("scan.excludedDirectories"));
    if (raw.isEmpty()) {
        return muzaiten::scanner::defaultExcludedDirectories();
    }
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw.toUtf8(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isArray()) {
        return muzaiten::scanner::defaultExcludedDirectories();
    }
    std::vector<std::string> parsed;
    const QJsonArray arr = doc.array();
    parsed.reserve(static_cast<std::size_t>(arr.size()));
    for (const QJsonValue &val : arr) {
        if (val.isString()) {
            parsed.push_back(val.toString().toUtf8().toStdString());
        }
    }
    return muzaiten::scanner::normalizeExcludedDirectories(parsed);
}

QJsonArray ScanService::excludedDirectoriesJson(const SettingsStore &settings)
{
    QJsonArray out;
    for (const std::string &pattern : excludedDirectories(settings)) {
        out.append(QString::fromUtf8(pattern.data(), static_cast<qsizetype>(pattern.size())));
    }
    return out;
}

void ScanService::saveExcludedDirectories(SettingsStore &settings, const std::vector<std::string> &patterns,
                                          Database *library)
{
    const auto normalized = muzaiten::scanner::normalizeExcludedDirectories(patterns);
    QJsonArray arr;
    for (const std::string &pattern : normalized) {
        arr.append(QString::fromUtf8(pattern.data(), static_cast<qsizetype>(pattern.size())));
    }
    const QString json = QString::fromUtf8(QJsonDocument(arr).toJson(QJsonDocument::Compact));
    settings.setSetting(QStringLiteral("scan.excludedDirectories"), json);
    if (library != nullptr) {
        library->setSetting(QStringLiteral("scan.excludedDirectories"), json);
    }
}

void ScanService::resetExcludedDirectories(SettingsStore &settings, Database *library)
{
    settings.removeSetting(QStringLiteral("scan.excludedDirectories"));
    if (library != nullptr) {
        library->removeSetting(QStringLiteral("scan.excludedDirectories"));
    }
}
void ScanService::shutdown()
{
    if (m_stopping) return;
    m_stopping = true;
    cancelInternal(/*userInitiated=*/false);
    if (m_fill) m_fill->cancel();
    endSessionIfIdle();
}
