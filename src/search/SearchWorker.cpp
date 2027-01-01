#include "search/SearchWorker.h"

#include "core/AllocatorTuning.h"
#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "native/Crypto.h"
#include "native/ScopeGuard.h"
#include "projections/CatalogueCompiler.h"
#include "runtime/CoreErrorClassify.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"
#include "search/SearchSource.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <linux/ioprio.h>
#include <string>
#include <sys/syscall.h>
#include <system_error>
#include <unistd.h>

namespace Search {

namespace {

bool pathExists(const std::string &path)
{
    if (path.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::path(path), ec);
}

void removeFileQuietly(const std::string &path)
{
    if (!path.empty()) {
        ::unlink(path.c_str());
    }
}

void trimMallocHeap()
{
    muzaiten::AllocatorTuning::reclaimUnusedMemory();
}

bool sameCoreScope(const CacheSignature &a, const CacheSignature &b)
{
    return a.valid() && b.valid()
        && a.formatVersion == b.formatVersion
        && a.foldVersion == b.foldVersion
        && a.schemaVersion == b.schemaVersion
        && a.coreGeneration == b.coreGeneration
        && a.coreWriterOrigin == b.coreWriterOrigin
        && a.coreScopeDigest == b.coreScopeDigest;
}

struct SelectedBuildOutcome {
    bool ok = false;
    CacheSignature signature;
    std::shared_ptr<const muzaiten::projections::CatalogueSnapshot> mapped;
    std::vector<SearchRecord> records;
    StoredRatings ratings; // of a list that somebody else built
    std::uint64_t ratingsReadAt = 0; // version of the shared ratings before they were read
    std::optional<Async::Error> error;
};

bool mappedMatchesScope(const muzaiten::projections::CatalogueSnapshot &snap, const CacheSignature &target)
{
    const auto &meta = snap.meta();
    return target.valid()
        && meta.searchCacheFormatVersion == target.formatVersion
        && meta.foldVersion == target.foldVersion
        && meta.schemaVersion == target.schemaVersion
        && snap.coreGeneration() == target.coreGeneration
        && snap.coreWriterOrigin() == target.coreWriterOrigin
        && snap.coreScopeDigest() == target.coreScopeDigest;
}

} // namespace

SearchWorker::SearchWorker(const StoreFile &dbPath, CacheWriter writer,
    std::shared_ptr<const muzaiten::domain::CorePath> core,
    muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent())
    , m_refreshTimer(*m_loop)
    , m_dbPath(dbPath)
    , m_core(std::move(core))
    , m_hasCustomCacheWriter(static_cast<bool>(writer))
    , m_cacheWriter(writer ? std::move(writer) : CacheWriter{
          [](const std::string &path, const CacheSignature &signature,
             const std::vector<SearchRecord> &records, const std::function<bool()> &cancelled) {
              return IndexCache::prepare(path, signature, records, cancelled);
          }})
{
    m_refreshTimer.setSingleShot(true);
    m_refreshTimer.setInterval(150);
    m_refreshTimer.onTimeout([this]() {
        if (m_buildGeneration == m_refreshTimerGeneration
            && m_scopeEpoch.load() == m_refreshTimerEpoch
            && !m_interrupted.load(std::memory_order_acquire)) {
            startBuild(false, true);
        }
    });
}

SearchWorker::~SearchWorker()
{
    m_alive.invalidate();
    m_interrupted.store(true, std::memory_order_release);
    m_refreshTimer.stop();
    cancelSelectedBuild();
    if (m_selectedBuildThread.joinable()) {
        m_selectedBuildThread.join();
    }
    cancelCacheWrite();
    if (m_cacheThread.joinable()) {
        m_cacheThread.join();
    }
    m_coreReader.reset();
    closeSnapshot();
    delete m_db;
}

void SearchWorker::post(muzaiten::native::EventLoop::Task fn)
{
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), std::move(fn));
}

void SearchWorker::setReadBudgets(SelectedSearchSource::Budgets budgets)
{
    std::scoped_lock lock(m_budgetMutex);
    m_readBudgets = budgets;
}

SelectedSearchSource::Budgets SearchWorker::readBudgets() const
{
    std::scoped_lock lock(m_budgetMutex);
    return m_readBudgets;
}

void SearchWorker::emitBuildError(Async::Error error)
{
    if (error.operation.empty()) error.operation = "search_index";
    if (error.code.empty()) error.code = Async::errorKindCode(error.kind);
    if (error.message.empty()) error.message = Async::errorKindLabel(error.kind);
    indexFailed(error);
    indexError(error.message);
}

void SearchWorker::closeSnapshot()
{
    m_cursor.reset();
    if (m_snapshotOpen) {
        m_db->rollbackTransaction();
        m_snapshotOpen = false;
    }
}

void SearchWorker::buildIndex()
{
    startBuild(false, false);
}

void SearchWorker::prepareIndex()
{
    // Whoever plays or browses reads first, as long as nobody searches.
    const auto diskPriority = [](int priority) { (void)::syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, 0, priority); };
    diskPriority(IOPRIO_PRIO_VALUE(IOPRIO_CLASS_BE, 7));
    startBuild(false, false, /*storedOnly=*/true);
    diskPriority(IOPRIO_PRIO_VALUE(IOPRIO_CLASS_NONE, 0));
    releaseIdleMemory();
}

void SearchWorker::rebuildIndex()
{
    startBuild(true, false);
}

void SearchWorker::startBuild(bool forceRefresh, bool preserveLiveIndex, bool storedOnly)
{
    // Open (or reuse) a DB connection on this worker thread.
    if (!m_db) {
        const std::string connName = "search-worker-" + muzaiten::native::randomUuidV4();
        m_db = new Database(connName);
        if (!m_db->open(m_dbPath.path())) {
            const std::string err = m_db->lastError();
            delete m_db;
            m_db = nullptr;
            if (!storedOnly) emitBuildError(Async::classifyStorageMessage(err, "search_index"));
            return;
        }
    }

    if (m_core) {
        buildSelected(forceRefresh, storedOnly);
        return;
    }
    if (storedOnly) return;

    const bool hadInFlightStream = (m_cursor != nullptr) || m_snapshotOpen;
    if (hadInFlightStream) {
        closeSnapshot();
        m_staging.clear();
    }
    if (!m_db->beginTransaction()) {
        if (hadInFlightStream) {
            ++m_buildGeneration;
            cancelCacheWrite();
        }
        emitBuildError(Async::classifyStorageMessage(m_db->lastError(), "search_index"));
        return;
    }
    m_snapshotOpen = true;
    const CacheSignature current = IndexCache::currentSignature(*m_db);
    if (!current.valid()) {
        closeSnapshot();
        if (hadInFlightStream) {
            ++m_buildGeneration;
            cancelCacheWrite();
        }
        emitBuildError(Async::classifyStorageMessage(
            "Search content revision is unavailable", "search_index"));
        return;
    }
    const auto sameDatabaseScope = [](const CacheSignature &a, const CacheSignature &b) {
        return a.valid() && b.valid() && a.databaseId == b.databaseId
            && a.databasePath == b.databasePath && a.foldVersion == b.foldVersion
            && a.schemaVersion == b.schemaVersion;
    };
    const bool keepLiveIndex = sameDatabaseScope(m_installedSignature, current)
        || (preserveLiveIndex && m_installedSignature.valid());

    if (!forceRefresh && m_installedSignature == current) {
        closeSnapshot();
        if (hadInFlightStream) {
            ++m_buildGeneration;
            if (m_cacheThread.joinable() || m_cacheWritePending) {
                cancelCacheWrite();
                m_cacheWriteSignature = current;
                m_cacheWritePending = true;
                startCacheWrite();
            }
        }
        cacheDecision("hit", current.contentRevision);
        indexLoaded(m_index.size());
        if (IndexCache::currentSignature(*m_db) != current) {
            scheduleRefresh(m_buildGeneration);
        }
        return;
    }

    ++m_buildGeneration;
    cancelCacheWrite();

    const std::string cachePath = IndexCache::defaultPath();
    IndexCache::Loaded cached;
    CacheSignature diskSignature;
    bool haveDiskSignature = false;
    if (keepLiveIndex) {
        if (!forceRefresh) {
            std::vector<SearchRecord> records;
            const bool exactHit = IndexCache::forEachRecord(
                cachePath, &diskSignature,
                [&records](SearchRecord rec) { records.push_back(std::move(rec)); },
                &current);
            haveDiskSignature = diskSignature.valid();
            if (exactHit) {
                cached.ok = true;
                cached.signature = diskSignature;
                cached.records = std::move(records);
            }
        }
    } else {
        cached = IndexCache::read(cachePath);
        haveDiskSignature = cached.ok;
        diskSignature = cached.signature;
    }
    const std::string reason = forceRefresh ? std::string("forced-refresh")
        : haveDiskSignature ? IndexCache::mismatchReason(diskSignature, current)
        : pathExists(cachePath) ? std::string("invalid-cache") : std::string("missing-cache");
    cacheDecision(reason, current.contentRevision);

    if (!forceRefresh && cached.ok && cached.signature == current) {
        // Warm + fresh: load the cache and we're done (no DB read, no fold).
        closeSnapshot();
        m_index.build(std::move(cached.records));
        m_installedSignature = current;
        indexLoaded(m_index.size());
        if (IndexCache::currentSignature(*m_db) != current) {
            scheduleRefresh(m_buildGeneration);
        }
        return;
    }

    // Keep an already-loaded live index intact while refreshing quietly in the
    // background so superseded builds never regress to an older on-disk cache.
    // Otherwise show a stale compatible cache immediately, or stream a cold
    // build into the live index so results appear as the data loads.
    // Pin the stream signature and cursor before emitting indexLoaded /
    // indexRefreshing so synchronous rating updates on those signals observe
    // the active build and do not start a stale disk-cache write.
    m_buildSignature = current;
    m_cursor = m_db->beginTrackSearchStream();
    const std::uint64_t generation = ++m_buildGeneration;
    if (keepLiveIndex) {
        m_buildMode = BuildMode::Background;
        m_staging.clear();
        indexRefreshing();
    } else if (cached.ok && sameDatabaseScope(cached.signature, current)) {
        m_index.build(std::move(cached.records));
        m_installedSignature = cached.signature;
        indexLoaded(m_index.size());
        m_buildMode = BuildMode::Background;
        m_staging.clear();
        indexRefreshing();
    } else {
        m_index.clear();
        m_installedSignature = {};
        m_buildMode = BuildMode::Foreground;
    }

    post([this, generation]() { readChunk(generation); });
}

void SearchWorker::scheduleRefresh(std::uint64_t generation)
{
    m_refreshTimer.stop();
    m_refreshTimerGeneration = generation;
    m_refreshTimerEpoch = m_scopeEpoch.load();
    m_refreshTimer.start(150);
}

CacheSignature SearchWorker::currentLiveSignature()
{
    if (!m_db) return {};
    if (!m_core) return IndexCache::currentSignature(*m_db);
    using namespace muzaiten::domain;
    if (!m_db->beginTransaction()) return {};
    const auto rollback = muzaiten::native::makeScopeGuard([this] { m_db->rollbackTransaction(); });
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!m_coreReader || !m_coreReader->matchesPath(*m_core)) {
            m_coreReader.reset();
            auto opened = CoreStore::openReusableReader(*m_core);
            if (!opened) return {};
            m_coreReader = std::make_unique<CoreStore>(std::move(*opened));
        }
        auto snap = m_coreReader->beginSnapshot(*m_core);
        if (!snap) {
            m_coreReader.reset();
            if (snap.error().code == CoreErrorCode::Cancelled) return {};
            continue;
        }
        try {
            return readSelectedSignature(*m_db, *m_core, *m_coreReader);
        } catch (const std::exception &) {
            return {};
        }
    }
    return {};
}

void SearchWorker::cancelSelectedBuild()
{
    m_selectedBuildPending = false;
    m_selectedBuildPendingForce = false;
    m_pendingBuildRatings.clear();
    if (m_selectedBuildCancelled) m_selectedBuildCancelled->store(true);
}

void SearchWorker::startSelectedBuild(std::uint64_t generation, const CacheSignature &target)
{
    if (m_selectedBuildThread.joinable()) {
        if (m_selectedBuildCancelled) m_selectedBuildCancelled->store(true);
        m_selectedBuildPending = true;
        return;
    }
    const bool fresh = std::exchange(m_selectedBuildPendingForce, false);
    const auto epoch = m_scopeEpoch.load();
    const auto cancelled = std::make_shared<std::atomic<bool>>(false);
    m_selectedBuildCancelled = cancelled;
    m_selectedBuildSignature = target;
    m_pendingBuildRatings.clear();
    auto outcome = std::make_shared<SelectedBuildOutcome>();
    outcome->ratingsReadAt = muzaiten::projections::CatalogueRegistry::deltaFor(
        muzaiten::projections::catalogueProjectionPath(*m_core))->version();
    m_selectedBuildThread = std::jthread(
        [dbPath = m_dbPath.path(), core = m_core, budgets = readBudgets(),
         cancelled, outcome, fresh, this, generation, epoch]() mutable {
            const auto isCancelled = [cancelled, this, epoch] {
                return cancelled->load() || m_scopeEpoch.load() != epoch;
            };
            try {
                if (!isCancelled()) {
                    const std::string connName = "search-build-" + muzaiten::native::randomUuidV4();
                    Database bgDb(connName);
                    if (!bgDb.openReadOnly(dbPath)) {
                        outcome->error = Async::classifyStorageMessage(bgDb.lastError(), "search_index");
                    } else if (!bgDb.beginTransaction()) {
                        outcome->error = Async::classifyStorageMessage(bgDb.lastError(), "search_index");
                    } else {
                        const auto rollback = muzaiten::native::makeScopeGuard([&bgDb] { bgDb.rollbackTransaction(); });
                        // A forced build reads the library again. Any other one can
                        // take what the library list is about to publish.
                        auto compiled = fresh
                            ? muzaiten::projections::compileCatalogueProjection(bgDb, *core, budgets, isCancelled)
                            : muzaiten::projections::sharedCatalogueProjection(bgDb, *core, budgets, isCancelled);
                        outcome->signature = compiled.signature;
                        if (compiled.shared) {
                            const auto store = muzaiten::domain::CoreStore::open(*core);
                            if (!store) throw AsyncStoreRejection(Async::errorFromCore(store.error(), "search_index"));
                            outcome->ratings = readStoredRatings(*store, isCancelled);
                        }
                        if (!outcome->signature.valid()) {
                            outcome->error = Async::classifyStorageMessage(
                                "Selected search content revision is unavailable", "search_index");
                        } else if (compiled.ok && !isCancelled()) {
                            outcome->mapped = std::move(compiled.snapshot);
                            outcome->records = std::move(compiled.fallbackRecords);
                            outcome->ok = true;
                        }
                    }
                }
            } catch (const AsyncStoreRejection &error) {
                if (!isCancelled() && error.error().kind != Async::ErrorKind::Cancelled) outcome->error = error.error();
            } catch (const AsyncStoreFault &error) {
                if (!isCancelled() && error.error().kind != Async::ErrorKind::Cancelled) outcome->error = error.error();
            } catch (const std::exception &error) {
                if (!isCancelled()) {
                    outcome->error = Async::classifyStorageMessage(error.what(), "search_index");
                }
            }
            trimMallocHeap();
            post([this, generation, epoch, cancelled, outcome]() {
                if (m_selectedBuildThread.joinable()) {
                    m_selectedBuildThread.join();
                }
                m_selectedBuildCancelled.reset();
                m_selectedBuildSignature = {};
                const bool wasPending = m_selectedBuildPending;
                const bool pendingForce = m_selectedBuildPendingForce;
                m_selectedBuildPending = false;
                m_selectedBuildPendingForce = false;

                const bool superseded = cancelled->load() || generation != m_buildGeneration
                    || epoch != m_scopeEpoch.load() || m_interrupted.load(std::memory_order_acquire);
                if (!superseded) {
                    if (outcome->ok) {
                        const bool hadIndex = !m_index.isEmpty() && m_installedSignature.valid();
                        if (outcome->mapped) {
                            m_index.attachMapped(std::move(outcome->mapped));
                        } else {
                            m_index.build(std::move(outcome->records));
                        }
                        m_installedSignature = outcome->signature;
                        m_cacheDirty = false;
                        m_lastBuildFailed = false;
                        applyStoredRatings(outcome->ratings, false, outcome->ratingsReadAt);
                        for (const auto &patch : m_pendingBuildRatings) {
                            if (m_index.updateTrackRating(patch.path, patch.rating0To100, patch.recordingSubject))
                                m_cacheDirty = true;
                        }
                        m_pendingBuildRatings.clear();
                        if (hadIndex) indexRefreshed(m_index.size());
                        else indexLoaded(m_index.size());

                        const auto live = currentLiveSignature();
                        if (live == outcome->signature) {
                            m_cacheDirty = false;
                            m_cacheWriteSignature = outcome->signature;
                            m_cacheWritePending = true;
                            startCacheWrite();
                        } else if (live.valid() && live != outcome->signature && !wasPending) {
                            scheduleRefresh(generation);
                        }
                    } else if (outcome->error.has_value()) {
                        m_pendingBuildRatings.clear();
                        m_lastBuildFailed = true;
                        emitBuildError(*outcome->error);
                    }
                } else {
                    m_pendingBuildRatings.clear();
                }
                outcome->mapped.reset();
                outcome->records = std::vector<SearchRecord>{};
                trimMallocHeap();
                if (wasPending && epoch == m_scopeEpoch.load()
                    && !m_interrupted.load(std::memory_order_acquire)) {
                    buildSelected(pendingForce);
                }
            });
        });
}

void SearchWorker::buildSelected(bool forceRefresh, bool storedOnly)
{
    const auto epoch = m_scopeEpoch.load();
    const auto cancelled = [this, epoch] {
        return m_scopeEpoch.load() != epoch || m_interrupted.load(std::memory_order_acquire);
    };
    // A warmed index serves nobody before this check finds it current. Without
    // it the worker goes on like one that was never prepared.
    const bool prepared = !storedOnly && std::exchange(m_prepared, false);
    const auto drop = [this, prepared] {
        if (!prepared) return;
        m_index.clear();
        m_installedSignature = {};
        m_cacheDirty = false;
    };
    auto dropUnchecked = muzaiten::native::makeScopeGuard(drop);
    if (cancelled()) return;

    CacheSignature current;
    StoredRatings storedRatings;
    std::string stamp;
    std::shared_ptr<const muzaiten::projections::CatalogueSnapshot> mapped;
    try {
        using namespace muzaiten::domain;
        if (!m_db->beginTransaction()) {
            if (storedOnly) return;
            m_lastBuildFailed = true;
            emitBuildError(Async::classifyStorageMessage(m_db->lastError(), "search_index"));
            return;
        }
        const auto rollback = muzaiten::native::makeScopeGuard([this] { m_db->rollbackTransaction(); });
        if (!m_coreReader || !m_coreReader->matchesPath(*m_core)) {
            m_coreReader.reset();
            auto opened = CoreStore::openReusableReader(*m_core);
            if (!opened) throw AsyncStoreRejection(Async::errorFromCore(opened.error(), "search_index"));
            m_coreReader = std::make_unique<CoreStore>(std::move(*opened));
        }
        const auto overlayBefore = muzaiten::projections::CatalogueRegistry::deltaFor(
            muzaiten::projections::catalogueProjectionPath(*m_core))->version();
        auto snap = m_coreReader->beginSnapshot(*m_core);
        if (!snap) {
            m_coreReader.reset();
            auto opened = CoreStore::openReusableReader(*m_core);
            if (!opened) throw AsyncStoreRejection(Async::errorFromCore(opened.error(), "search_index"));
            m_coreReader = std::make_unique<CoreStore>(std::move(*opened));
            snap = m_coreReader->beginSnapshot(*m_core);
            if (!snap) throw AsyncStoreRejection(Async::errorFromCore(snap.error(), "search_index"));
        }
        current = readSelectedSignature(*m_db, *m_core, *m_coreReader);
        if (!current.valid()) {
            throw AsyncStoreRejection(Async::classifyStorageMessage(
                "Selected search content revision is unavailable", "search_index"));
        }
        // A forced build reads the ratings itself, and a warmed index holds them
        // all when Core was not written since.
        const auto written = m_coreReader->committedWriteStamp();
        const bool ratingsHeld = prepared && current == m_installedSignature && written && *written == m_preparedStamp;
        if (!forceRefresh && !ratingsHeld) storedRatings = readStoredRatings(*m_coreReader, cancelled);
        if (written) stamp = *written;
        // Read while the snapshot of that revision is open.
        if (!forceRefresh && current != m_installedSignature)
            mapped = muzaiten::projections::currentCatalogue(*m_db, *m_core, *m_coreReader, cancelled,
                                                              nullptr, overlayBefore);
    } catch (const AsyncStoreRejection &error) {
        if (!storedOnly && !cancelled() && error.error().kind != Async::ErrorKind::Cancelled) {
            m_lastBuildFailed = true;
            emitBuildError(error.error());
        }
        return;
    } catch (const AsyncStoreFault &error) {
        if (!storedOnly && !cancelled() && error.error().kind != Async::ErrorKind::Cancelled) {
            m_lastBuildFailed = true;
            emitBuildError(error.error());
        }
        return;
    } catch (const std::exception &error) {
        if (!storedOnly && !cancelled()) {
            m_lastBuildFailed = true;
            emitBuildError(Async::classifyStorageMessage(error.what(), "search_index"));
        }
        return;
    }

    if (cancelled()) return;
    if (storedOnly && m_prepared && current == m_installedSignature) {
        applyStoredRatings(storedRatings, false);
        m_preparedStamp = std::move(stamp);
        return;
    }
    if (storedOnly && (!mapped || mapped->stamp() != muzaiten::projections::catalogueStampFromSignature(current))) return;
    dropUnchecked.dismiss();
    if (prepared && !forceRefresh && current == m_installedSignature) {
        // The mapped file holds everything the older format did.
        if (!m_hasCustomCacheWriter) removeFileQuietly(scopedCachePath(m_core.get()));
        persistRatings();
    } else {
        drop();
    }

    if (!forceRefresh && current == m_installedSignature && !m_selectedBuildThread.joinable() && !m_selectedBuildPending) {
        m_lastBuildFailed = false;
        applyStoredRatings(storedRatings, true);
        cacheDecision("hit", current.catalogueRevision);
        indexLoaded(m_index.size());
        return;
    }
    if (!forceRefresh && m_selectedBuildThread.joinable() && m_selectedBuildSignature == current && !m_selectedBuildPendingForce) {
        return;
    }

    const bool keepLiveIndex = sameCoreScope(m_installedSignature, current) && !m_index.isEmpty();
    const std::uint64_t generation = ++m_buildGeneration;
    cancelCacheWrite();
    const std::string path = scopedCachePath(m_core.get());
    const std::string catPath = muzaiten::projections::catalogueProjectionPath(*m_core);
    const std::string expectedStamp = muzaiten::projections::catalogueStampFromSignature(current);

    // If a legacy search-index-<gen>.cache file exists on disk with an explicit
    // mismatching or corrupt header (e.g. a stale or tampered cache), do not
    // bypass it with an older catalogue.idx fast hit.
    bool legacyDisagrees = false;
    if (!forceRefresh && pathExists(path)) {
        CacheSignature legacySig;
        const bool headerOk = IndexCache::readHeaderSignature(path, &legacySig);
        // An older revision of the same scope is no disagreement: the
        // catalogue moves on without rewriting this file.
        legacyDisagrees = !headerOk || !sameCoreScope(legacySig, current)
            || legacySig.catalogueRevision > current.catalogueRevision;
    }

    if (!forceRefresh && !legacyDisagrees && !expectedStamp.empty()) {
        if (mapped && mapped->stamp() == expectedStamp) {
            cancelSelectedBuild();
            // The mapped file holds everything the older format did.
            if (!storedOnly && !m_hasCustomCacheWriter) removeFileQuietly(path);
            const bool hadIndex = !m_index.isEmpty() && m_installedSignature.valid();
            m_index.attachMapped(std::move(mapped));
            m_installedSignature = current;
            m_cacheDirty = false;
            m_lastBuildFailed = false;
            m_prepared = storedOnly;
            if (storedOnly) m_preparedStamp = std::move(stamp);
            applyStoredRatings(storedRatings, !storedOnly);
            if (storedOnly) return;
            cacheDecision("hit", current.catalogueRevision);
            if (hadIndex) indexRefreshed(m_index.size());
            else indexLoaded(m_index.size());
            return;
        }
    }
    if (storedOnly) return;

    // Try compatible stale catalogue.idx before falling back to zstd IndexCache.
    if (!forceRefresh && !keepLiveIndex && !legacyDisagrees) {
        auto staleMapped = muzaiten::projections::CatalogueSnapshot::open(catPath, {});
        if (staleMapped && mappedMatchesScope(*staleMapped, current)) {
            CacheSignature staleSig = current;
            staleSig.catalogueRevision = staleMapped->meta().catalogueRevision;
            cacheDecision(IndexCache::mismatchReason(staleSig, current), current.catalogueRevision);
            m_index.attachMapped(std::move(staleMapped));
            m_installedSignature = staleSig;
            m_cacheDirty = false;
            m_lastBuildFailed = false;
            applyStoredRatings(storedRatings, false);
            indexLoaded(m_index.size());
            indexRefreshing();
            m_selectedBuildPendingForce = m_selectedBuildPendingForce || forceRefresh;
            startSelectedBuild(generation, current);
            return;
        }
    }

    IndexCache::Loaded cached;
    CacheSignature diskSignature;
    bool haveDiskSignature = false;
    if (keepLiveIndex) {
        if (!forceRefresh) {
            std::vector<SearchRecord> records;
            const bool exactHit = IndexCache::forEachRecord(
                path, &diskSignature,
                [&records](SearchRecord rec) { records.push_back(std::move(rec)); },
                &current, IndexCache::ReadMode::Interned, cancelled);
            haveDiskSignature = diskSignature.valid();
            if (exactHit) {
                cached.ok = true;
                cached.signature = diskSignature;
                cached.records = std::move(records);
            }
        }
    } else if (!forceRefresh) {
        cached = IndexCache::read(path, cancelled);
        haveDiskSignature = cached.ok;
        diskSignature = cached.signature;
    }
    if (cancelled()) return;

    const std::string reason = forceRefresh ? std::string("forced-refresh")
        : haveDiskSignature ? IndexCache::mismatchReason(diskSignature, current)
        : pathExists(path) ? std::string("invalid-cache") : std::string("missing-cache");
    cacheDecision(reason, current.catalogueRevision);

    if (!forceRefresh && cached.ok && cached.signature == current) {
        cancelSelectedBuild();
        const bool hadIndex = !m_index.isEmpty() && m_installedSignature.valid();
        m_index.build(std::move(cached.records));
        m_installedSignature = current;
        m_cacheDirty = false;
        m_lastBuildFailed = false;
        applyStoredRatings(storedRatings, true);
        if (hadIndex) indexRefreshed(m_index.size());
        else indexLoaded(m_index.size());
        return;
    }

    if (keepLiveIndex) {
        indexRefreshing();
    } else if (!forceRefresh && cached.ok && sameCoreScope(cached.signature, current)) {
        // Serve a compatible stale on-disk cache immediately while the fresh
        // Core snapshot builds off the query thread.
        m_index.build(std::move(cached.records));
        m_installedSignature = cached.signature;
        m_cacheDirty = false;
        m_lastBuildFailed = false;
        applyStoredRatings(storedRatings, false);
        indexLoaded(m_index.size());
        indexRefreshing();
    }

    m_selectedBuildPendingForce = m_selectedBuildPendingForce || forceRefresh;
    startSelectedBuild(generation, current);
}

void SearchWorker::readChunk(std::uint64_t generation)
{
    if (generation != m_buildGeneration || !m_cursor) {
        return; // superseded by a newer build/clear
    }
    constexpr int kChunk = 3000; // bounds per-batch work so queries stay snappy
    std::vector<SearchRecord> batch;
    const bool more = m_cursor->nextBatch(kChunk, batch);
    if (!m_cursor->lastError().empty()) {
        const std::string error = m_cursor->lastError();
        closeSnapshot();
        m_staging.clear();
        emitBuildError(Async::classifyStorageMessage(error, "search_index"));
        return;
    }
    if (!batch.empty()) {
        if (m_buildMode == BuildMode::Foreground) {
            m_index.append(std::move(batch));
            indexGrew(m_index.size());
        } else {
            m_staging.append(std::move(batch)); // silent until the swap
        }
    }
    if (more) {
        post([this, generation]() { readChunk(generation); });
    } else {
        finishBuild(generation);
    }
}

void SearchWorker::finishBuild(std::uint64_t generation)
{
    if (generation != m_buildGeneration) return;
    closeSnapshot();
    if (m_buildMode == BuildMode::Background) {
        m_index = std::move(m_staging); // atomic swap (worker is single-threaded)
        m_staging.clear();
        m_installedSignature = m_buildSignature;
        m_cacheDirty = false;
        indexRefreshed(m_index.size());
    } else {
        m_installedSignature = m_buildSignature;
        m_cacheDirty = false;
        indexLoaded(m_index.size());
    }
    if (generation == m_buildGeneration) {
        const auto live = liveSignature(*m_db, m_core.get());
        if (!live.valid()) {
            emitBuildError(Async::classifyStorageMessage(
                "Search content revision is unavailable", "search_index"));
        } else if (live == m_buildSignature) {
            cancelCacheWrite();
            m_cacheWriteSignature = m_buildSignature;
            m_cacheWritePending = true;
            startCacheWrite();
        } else {
            scheduleRefresh(generation);
        }
    }
}

void SearchWorker::cancelCacheWrite()
{
    m_cacheWritePending = false;
    if (m_cacheCancelled) m_cacheCancelled->store(true);
}

void SearchWorker::startCacheWrite()
{
    if (m_cacheThread.joinable() || !m_cacheWritePending) return;
    m_cacheWritePending = false;
    const std::uint64_t generation = m_buildGeneration;
    const CacheSignature signature = m_cacheWriteSignature;
    const auto epoch = m_scopeEpoch.load();
    const auto cancelled = std::make_shared<std::atomic<bool>>(false);
    m_cacheCancelled = cancelled;
    // A mapped index is already on disk. Only rating edits are left to save, and
    // the older format is written for indexes that cannot be mapped.
    if (m_index.isMapped() && !m_hasCustomCacheWriter) {
        auto mapped = m_index.mappedSnapshot();
        auto overrides = m_index.mappedRatingOverrides();
        const std::string catPath = m_core ? muzaiten::projections::catalogueProjectionPath(*m_core) : std::string{};
        const std::string stagedCatPath = catPath.empty()
            ? std::string{}
            : catPath + ".ratings-staged-" + muzaiten::native::randomUuidV4();
        auto updatedMapped = std::make_shared<std::shared_ptr<const muzaiten::projections::CatalogueSnapshot>>();
        m_cacheThread = std::jthread(
            [path = scopedCachePath(m_core.get()), catPath, stagedCatPath, signature, mapped = std::move(mapped),
             overrides = std::move(overrides), cancelled, updatedMapped, this, generation, epoch]() mutable {
                const auto isCancelled = [cancelled, this, epoch] {
                    return cancelled->load() || m_scopeEpoch.load() != epoch;
                };
                if (!overrides.empty() && !stagedCatPath.empty() && !isCancelled()) {
                    if (mapped->writeUpdatedRatings(stagedCatPath, overrides, isCancelled)) {
                        *updatedMapped = muzaiten::projections::CatalogueSnapshot::open(stagedCatPath, mapped->stamp());
                        if (!*updatedMapped) {
                            removeFileQuietly(stagedCatPath);
                        }
                    } else {
                        removeFileQuietly(stagedCatPath);
                    }
                }
                const bool ratingsPending = !overrides.empty();
                mapped.reset();
                trimMallocHeap();
                post([this, path, generation, signature, cancelled, ratingsPending, updatedMapped, catPath, stagedCatPath, epoch]() {
                    if (m_cacheThread.joinable()) {
                        m_cacheThread.join();
                    }
                    m_cacheCancelled.reset();
                    bool published = false;
                    bool catPromoted = false;
                    if (!cancelled->load() && generation == m_buildGeneration && epoch == m_scopeEpoch.load()
                        && !m_interrupted.load(std::memory_order_acquire)) {
                        const auto live = currentLiveSignature();
                        if (!live.valid()) {
                            emitBuildError(Async::classifyStorageMessage(
                                "Search content revision is unavailable", "search_index"));
                        } else if (live == signature) {
                            if (*updatedMapped && !catPath.empty() && !stagedCatPath.empty()) {
                                if (::rename(stagedCatPath.c_str(), catPath.c_str()) == 0) {
                                    catPromoted = true;
                                    // Preserve CatalogueDelta live radio flags: rating-only
                                    // rewrites do not persist flag edits.
                                    muzaiten::projections::CatalogueRegistry::publishCached(
                                        catPath, *updatedMapped, std::nullopt, /*clearDelta=*/false);
                                    if (m_index.isMapped() && m_installedSignature == signature) {
                                        // Keep any newer rating edits made while the write ran.
                                        const auto pendingOverrides = m_index.mappedRatingOverrides();
                                        m_index.attachMapped(*updatedMapped);
                                        for (const auto &[idxKey, ratingVal] : pendingOverrides) {
                                            const auto idx = static_cast<std::uint32_t>(idxKey);
                                            if (idx < (*updatedMapped)->trackCount()
                                                && (*updatedMapped)->tracks()[idx].effectiveRating != ratingVal) {
                                                const auto p = (*updatedMapped)->str((*updatedMapped)->tracks()[idx].path);
                                                m_index.updateTrackRating(p, ratingVal);
                                            }
                                        }
                                    }
                                }
                            }
                            published = catPromoted || !ratingsPending;
                            if (published) removeFileQuietly(path);
                        } else if (!m_cursor && !m_selectedBuildThread.joinable()) {
                            scheduleRefresh(generation);
                        }
                    }
                    if (!catPromoted && !stagedCatPath.empty()) {
                        removeFileQuietly(stagedCatPath);
                    }
                    updatedMapped->reset();
                    trimMallocHeap();
                    cacheWriteFinished(published);
                    startCacheWrite();
                });
            });
        return;
    }
    auto prepared = std::make_shared<std::unique_ptr<IndexCache::PreparedWrite>>();
    m_cacheThread = std::jthread(
        [writer = m_cacheWriter, path = scopedCachePath(m_core.get()), signature,
         records = m_index.records(), cancelled, prepared, this, generation, epoch]() mutable {
            *prepared = writer(path, signature, records, [cancelled, this, epoch] {
                return cancelled->load() || m_scopeEpoch.load() != epoch;
            });
            records = std::vector<SearchRecord>{};
            trimMallocHeap();
            post([this, generation, signature, cancelled, prepared, epoch]() {
                if (m_cacheThread.joinable()) {
                    m_cacheThread.join();
                }
                m_cacheCancelled.reset();
                bool published = false;
                if (!cancelled->load() && generation == m_buildGeneration && epoch == m_scopeEpoch.load()
                    && !m_interrupted.load(std::memory_order_acquire)) {
                    const auto live = currentLiveSignature();
                    if (!live.valid()) {
                        emitBuildError(Async::classifyStorageMessage(
                            "Search content revision is unavailable", "search_index"));
                    } else if (live == signature) {
                        if (*prepared) published = (*prepared)->publish();
                    } else if (!m_cursor && !m_selectedBuildThread.joinable()) {
                        scheduleRefresh(generation);
                    }
                }
                prepared->reset();
                trimMallocHeap();
                cacheWriteFinished(published);
                startCacheWrite();
            });
        });
}

void SearchWorker::clearIndex()
{
    ++m_buildGeneration; // abort any in-flight stream
    cancelSelectedBuild();
    cancelCacheWrite();
    closeSnapshot();
    m_coreReader.reset();
    m_staging.clear();
    m_index.clear();
    m_installedSignature = {};
    m_buildSignature = {};
    m_cacheWriteSignature = {};
    m_cacheDirty = false;
    m_lastBuildFailed = false;
    trimMallocHeap();
}

void SearchWorker::releaseIdleMemory()
{
    if (m_coreReader) {
        m_coreReader->shrinkMemory();
    }
    if (m_db && !m_snapshotOpen) {
        m_db->shrinkCacheMemory();
    }
    m_narrowingCache = {};
    trimMallocHeap();
}

void SearchWorker::setExclusions(std::vector<Search::ExcludeRule> rules)
{
    m_excludes = compileExcludes(rules);
    ++m_exclusionVersion;
}

void SearchWorker::setDetailedRanking(const RankConfig &config)
{
    setExclusions(config.excludes);
    m_detailedRanker.setConfig(config);
}

void SearchWorker::updateTrackRating(const std::string &path, int rating0To100, const std::string &recordingSubject,
                                     bool persistCache)
{
    if (m_core) {
        auto delta = muzaiten::projections::CatalogueRegistry::deltaFor(
            muzaiten::projections::catalogueProjectionPath(*m_core));
        if (!path.empty()) {
            delta->setRatingByPath(path, rating0To100, true);
        }
        if (!recordingSubject.empty()) {
            delta->setRatingByRecording(recordingSubject, rating0To100, true);
        }
    }
    if (m_selectedBuildThread.joinable()) {
        m_pendingBuildRatings.push_back({path, rating0To100, recordingSubject});
    }
    const bool changed = m_index.updateTrackRating(path, rating0To100, recordingSubject);
    if (changed) {
        m_cacheDirty = true;
        ratingsUpdated();
    }
    if (persistCache) persistRatings();
}

void SearchWorker::applyStoredRatings(const StoredRatings &ratings, bool persist, std::uint64_t readAt)
{
    if (m_index.isMapped()) {
        muzaiten::projections::CatalogueRegistry::deltaFor(muzaiten::projections::catalogueProjectionPath(*m_core))
            ->applyStoredRatings(*m_index.mappedSnapshot(), ratings, readAt);
    }
    if (!m_index.applyStoredRatings(ratings)) return;
    m_cacheDirty = true;
    if (!m_prepared) ratingsUpdated();
    if (persist) persistRatings();
}

void SearchWorker::persistRatings()
{
    if (!m_cacheDirty || !m_installedSignature.valid() || m_cursor || m_selectedBuildThread.joinable()) return;
    m_cacheDirty = false;
    m_cacheWriteSignature = m_installedSignature;
    cancelCacheWrite();
    m_cacheWritePending = true;
    startCacheWrite();
}

void SearchWorker::submitQuery(std::uint64_t queryId, const std::string &queryString, bool fuzzyMode)
{
    m_latestQueryId.store(queryId);
    post([this, queryId, queryString, fuzzyMode]() {
        if (m_latestQueryId.load() == queryId) runQuery(queryId, queryString, fuzzyMode);
    });
}

void SearchWorker::submitDetailedQuery(std::uint64_t queryId, const std::string &queryString, bool fuzzyMode,
                                       muzaiten::native::AliveToken receiver, DetailedQueryCallback callback,
                                       DetailedQueryStep project)
{
    auto *callerLoop = &muzaiten::native::EventLoop::requireCurrent();
    m_detailedSubmitted.fetch_add(1, std::memory_order_acq_rel);
    post([this, queryId, queryString, fuzzyMode, receiver = std::move(receiver), callerLoop,
          callback = std::move(callback), project = std::move(project)]() mutable {
        ++m_detailedStarted;
        DetailedQueryResult out;
        out.queryId = queryId;
        out.indexedTracks = m_index.size();
        const auto t0 = std::chrono::steady_clock::now();
        SearchQuery q = SearchQuery::parse(queryString);
        const auto t1 = std::chrono::steady_clock::now();
        out.parseUs = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
        if (!m_index.isEmpty()) {
            out.results = m_narrowingCache.run(
                m_index, q, fuzzyMode, m_excludes, m_exclusionVersion,
                &out.totalMatches, {}, &out.hiddenMatches, &out.narrowingCacheHit);
            m_detailedRanker.sort(out.results);
        }
        const auto t2 = std::chrono::steady_clock::now();
        out.matchUs = std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1).count();
        if (callback) {
            m_detailedReplies.push_back(DetailedReply{std::move(q), std::move(out), std::move(project),
                                                      std::move(callback), std::move(receiver), callerLoop});
        }
        finishDetailedQueries();
    });
}

void SearchWorker::finishDetailedQueries()
{
    // Newest first. Each held reply keeps a whole page, so past the limit the
    // oldest is finished before another query is matched: no reply waits forever
    // and the held pages stay few.
    constexpr std::size_t kMaxHeldReplies = 8;
    while (!m_detailedReplies.empty()) {
        const bool backlog = m_detailedReplies.size() > kMaxHeldReplies;
        const auto next = backlog ? m_detailedReplies.begin() : std::prev(m_detailedReplies.end());
        DetailedReply &reply = *next;
        const bool wanted = reply.receiver.isEmpty() || reply.receiver.alive();
        if (wanted && reply.project && !reply.project(reply.result, reply.query)) {
            // A query already queued on this loop calls back here once matched,
            // so yielding to it cannot strand the replies that remain.
            if (!backlog && m_detailedSubmitted.load(std::memory_order_acquire) != m_detailedStarted) return;
            continue;
        }
        auto deliver = [callback = std::move(reply.callback), result = std::move(reply.result)]() mutable {
            callback(std::move(result));
        };
        if (!reply.receiver.isEmpty()) {
            muzaiten::native::postGuarded(*reply.callerLoop, reply.receiver, std::move(deliver));
        } else {
            reply.callerLoop->post(std::move(deliver));
        }
        m_detailedReplies.erase(next);
    }
}

void SearchWorker::runQuery(std::uint64_t queryId, const std::string &queryString, bool fuzzyMode)
{
    if (m_index.isEmpty()) {
        resultsReady(queryId, {}, 0, 0);
        return;
    }

    const SearchQuery q = SearchQuery::parse(queryString);
    int totalMatches = 0;
    int hiddenMatches = 0;
    std::vector<ScoredResult> results = m_narrowingCache.run(
        m_index, q, fuzzyMode, m_excludes, m_exclusionVersion, &totalMatches,
        [this, queryId] { return m_latestQueryId.load() != queryId; }, &hiddenMatches);

    // Only emit if this is still the most recent query
    if (m_latestQueryId.load() == queryId) {
        resultsReady(queryId, std::move(results), totalMatches, hiddenMatches);
    }
}

} // namespace Search
