#include "runtime/ScanService.h"

#include "core/MediaRef.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Utf8.h"
#include "scanner/DirectoryExclusion.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanPipeline.h"

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <format>
#include <utility>

namespace {

std::string cleanAbsolutePath(std::string_view path)
{
    if (path.empty()) return {};
    std::error_code ec;
    std::filesystem::path p(path);
    if (p.is_relative()) p = std::filesystem::absolute(p, ec);
    std::string norm = p.lexically_normal().string();
    while (norm.size() > 1 && norm.back() == '/') norm.pop_back();
    return norm;
}

std::string absoluteParentPath(std::string_view path)
{
    if (path.empty()) return {};
    std::error_code ec;
    std::filesystem::path p(path);
    if (p.is_relative()) p = std::filesystem::absolute(p, ec);
    std::string parent = p.lexically_normal().parent_path().string();
    while (parent.size() > 1 && parent.back() == '/') parent.pop_back();
    return parent;
}

} // namespace

ScanService::ScanService(std::unique_ptr<ScanStore> store, SettingsStore &settings)
    : m_store(std::move(store)), m_settings(settings)
{
    m_persistedFillPaused = m_settings.setting("scan.fillPaused", "0") == "1";
    m_pauseFill = m_persistedFillPaused;
    const auto alive = m_alive.token();
    m_store->bindingNotice.connect(alive, [this](const std::string &message) { notice(message, 5000); });
    m_store->stopped.connect(alive, [this] { stopped(); });
    m_store->placeholdersCommitted.connect(alive, [this](std::uint64_t, std::size_t) { libraryChanged(); });
    m_store->tracksCommitted.connect(alive, [this](std::uint64_t, std::vector<Track> tracks) {
        tracksCommitted(std::move(tracks));
        libraryChanged();
    });
    m_store->missingCommitted.connect(alive, [this](const std::vector<std::string> &paths) {
        tracksMarkedMissing(paths);
        libraryChanged();
    });
    m_store->presentCommitted.connect(alive, [this](const std::vector<std::string> &paths) {
        tracksMarkedPresent(paths);
        libraryChanged();
    });
    m_store->playlistsChanged.connect(alive, [this] { playlistsChanged(); });
    m_store->failed.connect(alive, [this](std::uint64_t run, const std::string &error) {
        if (run == m_scanRun) {
            if (m_scanError.empty()) m_scanError = error;
            m_pendingRoots.clear();
            m_force = false;
        } else if (run == m_fillRun && m_fillError.empty()) {
            m_fillError = error;
        }
    });
}

ScanService::~ScanService()
{
    m_alive.invalidate();
    if (m_scanThread.joinable()) m_scanThread.join();
    if (m_fillThread.joinable()) m_fillThread.join();
    assert(idle());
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
    m_settings.setSetting("scan.fillPaused", paused ? "1" : "0");
    if (changed) fillStateChanged();
}

void ScanService::setSettling(bool settling)
{
    if (m_settling == settling) return;
    m_settling = settling;
    fillStateChanged();
}

int ScanService::profile() const
{
    const auto value = m_settings.setting("scan.profile", "balanced");
    return value == "background" ? 0 : value == "turbo" ? 2 : 1;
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
    busyChanged(false);
    if (m_stopping) m_store->shutdown();
}

static bool covers(const std::string &parent, const std::string &path)
{
    return path.starts_with(parent) && (path.size() == parent.size()
        || (!parent.empty() && parent.back() == '/') || path[parent.size()] == '/');
}

void ScanService::scanEnabledSourceDirectories(bool force)
{
    scanSourceRoots(m_store->enabledRoots(), force);
}

void ScanService::scanSourceRoots(std::vector<ScanRoot> roots, bool force)
{
    if (m_stopping || m_scanActive) { notice("A scan is already running", 5000); return; }
    m_pendingRoots.clear();
    for (auto &root : roots) {
        if (muzaiten::native::trimUnicode(root.path).empty() || isExtensionMedia(root.path)) continue;
        root.path = cleanAbsolutePath(root.path);
        if (std::ranges::any_of(m_pendingRoots, [&](const ScanRoot &existing) { return covers(existing.path, root.path); }))
            continue;
        std::erase_if(m_pendingRoots, [&](const ScanRoot &existing) { return covers(root.path, existing.path); });
        m_pendingRoots.push_back(root);
    }
    m_force = force;
    if (m_pendingRoots.empty()) { notice("No scan-enabled source directories", 5000); return; }
    m_pauseFill = false;
    m_completedRoot = false;
    setFillPausedPersisted(false);
    startNext();
}

void ScanService::startNext()
{
    if (m_stopping || m_scanActive || m_pendingRoots.empty()) return;
    const auto root = m_pendingRoots.front();
    m_pendingRoots.erase(m_pendingRoots.begin());
    scanDirectory(root.path, root.id);
}

void ScanService::startScan(const std::string &root, int rootId)
{
    if (!m_stopping && !m_scanActive) {
        m_pauseFill = false;
        m_completedRoot = false;
        setFillPausedPersisted(false);
    }
    scanDirectory(root, rootId);
}

void ScanService::scanDirectory(const std::string &root, int rootId)
{
    if (m_stopping || m_scanActive) { notice("A scan is already running", 5000); return; }
    if (muzaiten::native::trimUnicode(root).empty()) { notice("Choose a source directory to scan", 5000); return; }
    if (isExtensionMedia(root)) { notice("Extension media cannot be scanned as a directory", 5000); return; }
    const std::string rootPath = cleanAbsolutePath(root);
    m_incomplete.clear();
    m_rootUnavailable = false;
    m_scanError.clear();
    m_fingerprintError.clear();
    if (!m_fillActive) m_fillError.clear();
    beginSession();
    if (m_fill) {
        m_fill->cancel();
        m_store->cancelRun(m_fillRun);
    }
    ScanPipeline::Options options;
    options.forceFullRescan = m_force && !m_recheck;
    options.profile = static_cast<ScanPipeline::Profile>(profile());
    options.guessPlaceholders = m_settings.setting("scan.guessedPlaceholders", "1") != "0";
    options.excludedDirectories = excludedDirectories(m_settings);
    options.delivery = std::make_shared<ScanDelivery>();
    if (!m_store->ownsFilePlacements())
        options.loadFingerprints = [store = m_store.get(), rootPath] { return store->fingerprints(rootPath); };
    if (m_scanThread.joinable()) m_scanThread.join();
    auto pipeline = std::make_shared<ScanPipeline>(rootPath, rootId, std::unordered_map<std::string, TrackFingerprint>{}, options);
    m_scanActive = true;
    m_scanOwned = pipeline;
    m_scan = pipeline.get();
    auto *ownerLoop = &muzaiten::native::EventLoop::requireCurrent();
    const auto alive = m_alive.token();
    const auto run = m_store->attach(pipeline.get(), ScanStore::Kind::Directory, rootPath, rootId, options.delivery);
    m_scanRun = run.id;
    pipeline->progress.connect(alive, [this, ownerLoop, alive](std::int64_t enumerated, std::int64_t total, std::int64_t processed, const std::string &phase) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, enumerated, total, processed, phase]() {
            progress({enumerated, total, processed, 0, phase, false});
        });
    });
    pipeline->enumerationIncomplete.connect(alive, [this, ownerLoop, alive](const std::string &reason, bool rootUnavailable) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, reason, rootUnavailable]() {
            m_incomplete = reason;
            m_rootUnavailable = rootUnavailable;
            m_pauseFill = true;
            notice(reason, 10000);
        });
    });
    pipeline->fingerprintsUnavailable.connect(alive, [this, ownerLoop, alive, rootPath](const std::string &error) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, rootPath, error]() {
            m_fingerprintError = std::format("Scan aborted: could not read known tracks under {} ({})", rootPath, error);
            m_pendingRoots.clear();
            m_force = false;
        });
    });
    pipeline->finished.connect(alive,
            [this, ownerLoop, alive, run, delivery = options.delivery](std::int64_t enumerated, std::int64_t indexed, std::int64_t skipped, bool canceled) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, run, delivery, enumerated, indexed, skipped, canceled]() {
            if (!canceled && m_incomplete.empty()) m_store->reconcileAvailability(run, delivery);
            setSettling(true);
            m_store->whenCommitted([this, run, delivery, enumerated, indexed, skipped, canceled] {
                m_scan = nullptr;
                const bool wasStopped = canceled || delivery->state().closed;
                const std::string error = scanError();
                if (run.rootId > 0 || m_store->ownsFilePlacements()) {
                    auto availability = ScanRootAvailability::Unobserved;
                    if (!wasStopped && error.empty()) {
                        if (m_incomplete.empty()) availability = ScanRootAvailability::Available;
                        else if (m_rootUnavailable) availability = ScanRootAvailability::Unavailable;
                    }
                    const std::string stampMsg = !error.empty() ? error : wasStopped ? std::string("Canceled") : m_incomplete;
                    m_store->stampRoot(run, stampMsg, availability);
                }
                m_store->whenCommitted([this, run, enumerated, indexed, skipped, wasStopped] {
                    if (wasStopped) m_pauseFill = true;
                    else {
                        const auto inside = [&](const std::string &folder) { return covers(run.rootPath, folder); };
                        std::erase_if(m_recoveredFolders, inside);
                        if (m_incomplete.empty()) {
                            m_completedRoot = true;
                            std::erase_if(m_incompleteRoots, inside);
                            if (std::ranges::any_of(m_incompleteRoots, [&](const std::string &folder) { return covers(folder, run.rootPath); }))
                                m_recoveredFolders.push_back(run.rootPath);
                        } else if (!std::ranges::contains(m_incompleteRoots, run.rootPath)) {
                            m_incompleteRoots.push_back(run.rootPath);
                        }
                    }
                    m_store->settleBindings(run.id, !wasStopped && scanError().empty() && m_incomplete.empty(),
                        [this, run, enumerated, indexed, skipped, wasStopped] {
                            const auto committed = m_store->ownsFilePlacements() ? m_store->committedCaptures(run.id) : indexed;
                            const auto first = std::exchange(m_recheck, std::nullopt);
                            if (!first && !wasStopped && !m_stopping && scanError().empty() && m_incomplete.empty()
                                && m_store->walkNeedsRecheck()) {
                                // Moves and identical copies need a certified directory.
                                // The second walk finds nothing new and never repeats.
                                m_recheck = ScanCounts{enumerated, committed, skipped};
                                if (m_scanThread.joinable()) m_scanThread.join();
                                m_scanOwned.reset();
                                m_scan = nullptr;
                                m_scanActive = false;
                                setSettling(false);
                                scanDirectory(run.rootPath, run.rootId);
                                return;
                            }
                            if (first) finishScan(run, first->enumerated, first->indexed + committed, first->skipped, wasStopped);
                            else finishScan(run, enumerated, committed, skipped, wasStopped);
                            if (m_scanThread.joinable()) m_scanThread.join();
                            m_scanOwned.reset();
                            m_scanActive = false;
                            m_scan = nullptr;
                            busyChanged(false);
                            if (m_stopping || !m_scanError.empty() || !m_fingerprintError.empty()) endSessionIfIdle();
                            else if (!m_pendingRoots.empty()) startNext();
                            else {
                                m_force = false;
                                // An unavailable folder does not hold back the others. Core settles
                                // a song it cannot open, so there the songs of a missing drive wait.
                                if (m_completedRoot && !wasStopped && !m_persistedFillPaused && !m_store->ownsFilePlacements())
                                    m_pauseFill = false;
                                pumpMetadataFill();
                            }
                        });
                });
            });
        });
    });
    busyChanged(true);
    notice(std::format("Scanning {}", rootPath), 0);
    m_scanThread = std::jthread([pipeline]() { pipeline->run(); });
}

std::string ScanService::scanError() const
{
    if (!m_fingerprintError.empty()) return m_fingerprintError;
    return m_scanError.empty() ? std::string() : std::format("Scan failed: {}", m_scanError);
}

void ScanService::finishScan(const ScanStore::Run &run, std::int64_t enumerated, std::int64_t indexed, std::int64_t skipped, bool canceled)
{
    setSettling(false);
    const std::string error = scanError();
    const auto deferred = m_store->deferredCaptures(run.id);
    m_deferredInSession += deferred;
    finished({enumerated, indexed, skipped, canceled, false, !m_incomplete.empty(), error, false, deferred});
    libraryChanged();
    if (!error.empty()) { notice(error, 10000); return; }
    if (!m_incomplete.empty() && !canceled) {
        notice(m_incomplete, 10000);
        return;
    }
    const int pendingFill = m_pauseFill ? 0 : m_store->pendingCount();
    const std::string summary = canceled
        ? std::format("Scan canceled: {} enumerated, {} unchanged", enumerated, skipped)
        : pendingFill > 0
            ? std::format("Scan complete: {} files ({} changed, {} unchanged), reading metadata for {} in the background",
                  enumerated, indexed, skipped, pendingFill)
            : std::format("Scan complete: {} files ({} changed, {} unchanged)", enumerated, indexed, skipped);
    notice(summary, 10000);
    if (!canceled && !m_pendingRoots.empty()) notice(std::format("Source scan complete: {}", run.rootPath), 3000);
    else if (run.rootId > 0 && !canceled && !m_pauseFill) notice("Source scans complete", 10000);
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

void ScanService::ensureDirectoryScanned(const std::string &directory)
{
    if (directory.empty() || !m_local) return;
    m_priorityDirectory = m_store->ownsFilePlacements()
        ? cleanAbsolutePath(directory) : directory;
    pumpMetadataFill();
}

void ScanService::cancelQueuedPriority()
{
    if (m_priorityRequest.empty()) return;
    ScanOutcome outcome;
    outcome.background = true;
    outcome.canceled = true;
    outcome.priorityRequest = std::exchange(m_priorityRequest, {});
    m_priorityFile.clear();
    finished(outcome);
}

void ScanService::requestPriorityMetadata(const std::string &path, const std::string &request)
{
    cancelQueuedPriority();
    m_priorityFile = path;
    m_priorityRequest = request;
    if (m_stopping || path.empty() || !m_store->ownsFilePlacements()) {
        cancelQueuedPriority();
        return;
    }
    if (m_fill) m_fill->cancel();
    pumpMetadataFill();
}

void ScanService::pumpMetadataFill()
{
    if (!m_stopping && !m_fillActive && !m_priorityRequest.empty()) {
        const std::string path = std::exchange(m_priorityFile, {});
        const std::string request = std::exchange(m_priorityRequest, {});
        startFill({path}, {}, request);
        return;
    }
    if (m_stopping || running() || !m_local) { endSessionIfIdle(); return; }
    if (m_pauseFill || !m_fillError.empty()) { endSessionIfIdle(); return; }
    if (m_store->ownsFilePlacements()) {
        startFill({}, m_priorityDirectory);
        return;
    }
    std::vector<std::string> paths;
    if (!m_priorityDirectory.empty()) {
        paths = m_store->pendingPaths(m_priorityDirectory, 256, m_incompleteRoots, m_recoveredFolders);
        if (paths.empty()) m_priorityDirectory.clear();
    }
    if (paths.empty()) paths = m_store->pendingPaths({}, 512, m_incompleteRoots, m_recoveredFolders);
    if (paths.empty()) { endSessionIfIdle(); return; }
    startMetadataFill(paths);
}

void ScanService::startMetadataFill(const std::vector<std::string> &paths)
{
    if (m_stopping || running() || paths.empty()) return;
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

void ScanService::discardPendingFill(std::function<void(bool ok, std::string error)> done)
{
    if (m_stopping) {
        if (done) done(false, "Scan service is shutting down");
        return;
    }
    if (m_scanActive) {
        if (done) done(false, "Cannot discard pending fill while a scan is running");
        return;
    }
    if (m_fillActive) {
        cancelInternal(/*userInitiated=*/false);
    }
    m_pauseFill = false;
    setFillPausedPersisted(false);
    auto complete = [this, done = std::move(done)](bool ok, std::string error) mutable {
        if (ok) {
            fillStateChanged();
            libraryChanged();
        }
        if (done) done(ok, std::move(error));
    };
    if (m_store) {
        m_store->clearPendingFill(std::move(complete));
    } else {
        complete(true, {});
    }
}

void ScanService::startFill(const std::vector<std::string> &paths, const std::string &priorityDirectory, const std::string &request)
{
    if (m_stopping || m_fillActive || (m_scanActive && request.empty())) return;
    m_fillError.clear();
    beginSession();
    ScanPipeline::Options options;
    options.lowPriority = true;
    options.batchSize = 64;
    options.profile = static_cast<ScanPipeline::Profile>(profile());
    options.delivery = std::make_shared<ScanDelivery>();
    if (m_fillThread.joinable()) m_fillThread.join();
    const std::string hint = paths.empty() ? priorityDirectory : absoluteParentPath(paths.front());
    auto pipeline = std::make_shared<ScanPipeline>(hint, paths, options);
    m_fillActive = true;
    m_fillOwned = pipeline;
    m_fill = pipeline.get();
    auto *ownerLoop = &muzaiten::native::EventLoop::requireCurrent();
    const auto alive = m_alive.token();
    m_fillRun = m_store->attach(pipeline.get(), ScanStore::Kind::MetadataFill, {}, 0, options.delivery, priorityDirectory).id;
    pipeline->fingerprintsUnavailable.connect(alive, [this, ownerLoop, alive](const std::string &error) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, error]() {
            m_fillError = error;
        });
    });
    pipeline->progress.connect(alive, [this, ownerLoop, alive](std::int64_t enumerated, std::int64_t total, std::int64_t processed, const std::string &phase) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, enumerated, total, processed, phase]() {
            ScanProgress value{enumerated, total, processed, 0, phase, true};
            if (phase == "filling" && total > 0)
                value.remaining = m_store->pendingCount();
            progress(value);
        });
    });
    pipeline->finished.connect(alive, [this, ownerLoop, alive, priorityDirectory, request](std::int64_t a, std::int64_t b, std::int64_t c, bool canceled) {
        muzaiten::native::postGuarded(*ownerLoop, alive, [this, priorityDirectory, request, a, b, c, canceled]() {
            m_fill = nullptr;
            setSettling(true);
            m_store->whenCommitted([this, priorityDirectory, request, a, b, c, canceled] {
                const bool isolated = m_store->ownsFilePlacements();
                const bool priorityChanged = m_priorityDirectory != priorityDirectory;
                m_continueFill = m_fillError.empty() && !m_pauseFill && !m_stopping
                    && (!isolated ? !canceled : (!request.empty() || a > 0 || priorityChanged || canceled));
                if (isolated && !m_continueFill && !priorityChanged) m_priorityDirectory.clear();
                m_store->settleBindings(m_fillRun, !m_scanActive && a > 0 && !canceled && m_fillError.empty() && !m_pauseFill,
                    [this, a, b, c, canceled, isolated, request] {
                        finishFill(a, isolated ? m_store->committedCaptures(m_fillRun) : b, c, canceled, request);
                        if (m_fillThread.joinable()) m_fillThread.join();
                        m_fillOwned.reset();
                        m_fillActive = false;
                        m_fill = nullptr;
                        if (m_stopping || (!m_continueFill && m_priorityRequest.empty())) endSessionIfIdle(); else pumpMetadataFill();
                    });
            });
        });
    });
    m_fillThread = std::jthread([pipeline]() { pipeline->run(); });
}

void ScanService::finishFill(std::int64_t enumerated, std::int64_t indexed, std::int64_t skipped, bool canceled, const std::string &request)
{
    setSettling(false);
    const std::string error = m_fillError.empty() ? std::string() : std::format("Metadata fill stopped: {}", m_fillError);
    const bool drained = request.empty() && error.empty() && (m_store->ownsFilePlacements()
        ? !canceled && enumerated == 0 : m_store->pendingPaths({}, 1, {}, {}).empty());
    const auto deferred = m_store->deferredCaptures(m_fillRun);
    m_deferredInSession += deferred;
    finished({enumerated, indexed, skipped, canceled, true, false, error, drained, deferred, request});
    libraryChanged();
    if (!error.empty()) notice(error, 10000);
    else if (drained && m_deferredInSession > 0)
        notice(std::format("{} files await a metadata retry on the next scan", m_deferredInSession), 10000);
    else if (drained) notice("Library metadata complete", 4000);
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
    const std::string raw = settings.setting("scan.excludedDirectories");
    if (raw.empty()) {
        return muzaiten::scanner::defaultExcludedDirectories();
    }
    const auto parsedArr = muzaiten::native::parseJson(raw);
    if (!parsedArr || !parsedArr->is_array()) {
        return muzaiten::scanner::defaultExcludedDirectories();
    }
    std::vector<std::string> parsed;
    parsed.reserve(parsedArr->size());
    for (const auto &val : *parsedArr) {
        if (val.is_string()) {
            parsed.push_back(val.get<std::string>());
        }
    }
    return muzaiten::scanner::normalizeExcludedDirectories(parsed);
}

muzaiten::native::Json ScanService::excludedDirectoriesJson(const SettingsStore &settings)
{
    muzaiten::native::Json out = muzaiten::native::Json::array();
    for (const std::string &pattern : excludedDirectories(settings)) {
        out.push_back(pattern);
    }
    return out;
}

void ScanService::saveExcludedDirectories(SettingsStore &settings, const std::vector<std::string> &patterns,
                                          Database *library)
{
    const auto normalized = muzaiten::scanner::normalizeExcludedDirectories(patterns);
    muzaiten::native::Json arr = muzaiten::native::Json::array();
    for (const std::string &pattern : normalized) {
        arr.push_back(pattern);
    }
    const std::string json = muzaiten::native::dumpJson(arr);
    settings.setSetting("scan.excludedDirectories", json);
    if (library != nullptr) {
        library->setSetting("scan.excludedDirectories", json);
    }
}

void ScanService::resetExcludedDirectories(SettingsStore &settings, Database *library)
{
    settings.removeSetting("scan.excludedDirectories");
    if (library != nullptr) {
        library->removeSetting("scan.excludedDirectories");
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
