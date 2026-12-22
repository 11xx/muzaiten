#include "search/SearchWorker.h"

#include "core/AllocatorTuning.h"
#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "native/Crypto.h"
#include "projections/CatalogueCompiler.h"
#include "runtime/CoreErrorClassify.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"
#include "search/SearchSource.h"

#include <QPointer>
#include "native/ScopeGuard.h"
#include <QThread>
#include <QTimerEvent>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace Search {

namespace {

std::string encodePath(const QString &path)
{
    const QByteArray utf8 = path.toUtf8();
    return std::string(utf8.constData(), static_cast<std::size_t>(utf8.size()));
}

bool pathExists(const QString &path)
{
    if (path.isEmpty()) return false;
    std::error_code ec;
    return std::filesystem::exists(std::filesystem::path(encodePath(path)), ec);
}

void removeFileQuietly(const QString &path)
{
    if (!path.isEmpty()) {
        ::unlink(encodePath(path).c_str());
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
    QVector<SearchRecord> records;
    std::optional<Async::Error> error;
};

bool mappedMatchesScope(const muzaiten::projections::CatalogueSnapshot &snap, const CacheSignature &target)
{
    const auto &meta = snap.meta();
    return target.valid()
        && meta.searchCacheFormatVersion == target.formatVersion
        && meta.foldVersion == target.foldVersion
        && meta.schemaVersion == target.schemaVersion
        && snap.coreGeneration() == target.coreGeneration.toStdString()
        && snap.coreWriterOrigin() == target.coreWriterOrigin.toStdString()
        && snap.coreScopeDigest() == target.coreScopeDigest.toStdString();
}

} // namespace

SearchWorker::SearchWorker(const StoreFile &dbPath, QObject *parent, CacheWriter writer,
    std::shared_ptr<const muzaiten::domain::CorePath> core)
    : QObject(parent)
    , m_dbPath(dbPath)
    , m_core(std::move(core))
    , m_hasCustomCacheWriter(static_cast<bool>(writer))
    , m_cacheWriter(writer ? std::move(writer) : CacheWriter{
          [](const QString &path, const CacheSignature &signature,
             const QVector<SearchRecord> &records, const std::function<bool()> &cancelled) {
              return IndexCache::prepare(path, signature, records, cancelled);
          }})
{
}

SearchWorker::~SearchWorker()
{
    if (m_refreshTimerId != 0) {
        killTimer(m_refreshTimerId);
        m_refreshTimerId = 0;
    }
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
    if (error.operation.isEmpty()) error.operation = QStringLiteral("search_index");
    if (error.code.isEmpty()) error.code = Async::errorKindCode(error.kind);
    if (error.message.isEmpty()) error.message = Async::errorKindLabel(error.kind);
    emit indexFailed(error);
    emit indexError(error.message);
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

void SearchWorker::rebuildIndex()
{
    startBuild(true, false);
}

void SearchWorker::startBuild(bool forceRefresh, bool preserveLiveIndex)
{
    // Open (or reuse) a DB connection on this worker thread.
    if (!m_db) {
        const QString connName = QStringLiteral("search-worker-%1")
                                     .arg(QString::fromStdString(muzaiten::native::randomUuidV4()));
        m_db = new Database(connName);
        if (!m_db->open(m_dbPath.path())) {
            const QString err = m_db->lastError();
            delete m_db;
            m_db = nullptr;
            emitBuildError(Async::classifyStorageMessage(err, QStringLiteral("search_index")));
            return;
        }
    }

    if (m_core) {
        buildSelected(forceRefresh);
        return;
    }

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
        emitBuildError(Async::classifyStorageMessage(m_db->lastError(), QStringLiteral("search_index")));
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
            QStringLiteral("Search content revision is unavailable"), QStringLiteral("search_index")));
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
        emit cacheDecision(QStringLiteral("hit"), current.contentRevision);
        emit indexLoaded(m_index.size());
        if (IndexCache::currentSignature(*m_db) != current) {
            scheduleRefresh(m_buildGeneration);
        }
        return;
    }

    ++m_buildGeneration;
    cancelCacheWrite();

    const QString cachePath = IndexCache::defaultPath();
    IndexCache::Loaded cached;
    CacheSignature diskSignature;
    bool haveDiskSignature = false;
    if (keepLiveIndex) {
        if (!forceRefresh) {
            QVector<SearchRecord> records;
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
    const QString reason = forceRefresh ? QStringLiteral("forced-refresh")
        : haveDiskSignature ? IndexCache::mismatchReason(diskSignature, current)
        : pathExists(cachePath) ? QStringLiteral("invalid-cache") : QStringLiteral("missing-cache");
    emit cacheDecision(reason, current.contentRevision);

    if (!forceRefresh && cached.ok && cached.signature == current) {
        // Warm + fresh: load the cache and we're done — no DB read, no fold.
        closeSnapshot();
        m_index.build(std::move(cached.records));
        m_installedSignature = current;
        emit indexLoaded(m_index.size());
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
    const quint64 generation = ++m_buildGeneration;
    if (keepLiveIndex) {
        m_buildMode = BuildMode::Background;
        m_staging.clear();
        emit indexRefreshing();
    } else if (cached.ok && sameDatabaseScope(cached.signature, current)) {
        m_index.build(std::move(cached.records));
        m_installedSignature = cached.signature;
        emit indexLoaded(m_index.size());
        m_buildMode = BuildMode::Background;
        m_staging.clear();
        emit indexRefreshing();
    } else {
        m_index.clear();
        m_installedSignature = {};
        m_buildMode = BuildMode::Foreground;
    }

    QMetaObject::invokeMethod(this, "readChunk", Qt::QueuedConnection, Q_ARG(quint64, generation));
}

void SearchWorker::scheduleRefresh(quint64 generation)
{
    if (m_refreshTimerId != 0) {
        killTimer(m_refreshTimerId);
        m_refreshTimerId = 0;
    }
    m_refreshTimerGeneration = generation;
    m_refreshTimerEpoch = m_scopeEpoch.load();
    m_refreshTimerId = startTimer(150);
}

void SearchWorker::timerEvent(QTimerEvent *event)
{
    if (event != nullptr && event->timerId() == m_refreshTimerId) {
        killTimer(m_refreshTimerId);
        m_refreshTimerId = 0;
        if (m_buildGeneration == m_refreshTimerGeneration
            && m_scopeEpoch.load() == m_refreshTimerEpoch
            && !QThread::currentThread()->isInterruptionRequested()) {
            startBuild(false, true);
        }
        return;
    }
    QObject::timerEvent(event);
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

void SearchWorker::startSelectedBuild(quint64 generation, const CacheSignature &target)
{
    if (m_selectedBuildThread.joinable()) {
        if (m_selectedBuildCancelled) m_selectedBuildCancelled->store(true);
        m_selectedBuildPending = true;
        return;
    }
    m_selectedBuildPendingForce = false;
    const auto epoch = m_scopeEpoch.load();
    const auto cancelled = std::make_shared<std::atomic<bool>>(false);
    m_selectedBuildCancelled = cancelled;
    m_selectedBuildSignature = target;
    m_pendingBuildRatings.clear();
    auto outcome = std::make_shared<SelectedBuildOutcome>();
    m_selectedBuildThread = std::jthread(
        [dbPath = m_dbPath.path(), core = m_core, budgets = readBudgets(),
         cancelled, outcome, this, generation, epoch]() mutable {
            const auto isCancelled = [cancelled, this, epoch] {
                return cancelled->load() || m_scopeEpoch.load() != epoch;
            };
            try {
                if (!isCancelled()) {
                    const QString connName = QStringLiteral("search-build-%1")
                        .arg(QString::fromStdString(muzaiten::native::randomUuidV4()));
                    Database bgDb(connName);
                    if (!bgDb.openReadOnly(dbPath)) {
                        outcome->error = Async::classifyStorageMessage(bgDb.lastError(), QStringLiteral("search_index"));
                    } else if (!bgDb.beginTransaction()) {
                        outcome->error = Async::classifyStorageMessage(bgDb.lastError(), QStringLiteral("search_index"));
                    } else {
                        const auto rollback = muzaiten::native::makeScopeGuard([&bgDb] { bgDb.rollbackTransaction(); });
                        auto compiled = muzaiten::projections::compileCatalogueProjection(
                            bgDb, *core, budgets, isCancelled, /*writeProjectionFile=*/true);
                        outcome->signature = compiled.signature;
                        if (!outcome->signature.valid()) {
                            outcome->error = Async::classifyStorageMessage(
                                QStringLiteral("Selected search content revision is unavailable"), QStringLiteral("search_index"));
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
                    outcome->error = Async::classifyStorageMessage(
                        QString::fromUtf8(error.what()), QStringLiteral("search_index"));
                }
            }
            trimMallocHeap();
            QMetaObject::invokeMethod(this, [this, generation, epoch, cancelled, outcome]() {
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
                    || epoch != m_scopeEpoch.load() || QThread::currentThread()->isInterruptionRequested();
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
                        for (const auto &patch : m_pendingBuildRatings) {
                            if (m_index.updateTrackRating(patch.path, patch.rating0To100, patch.recordingSubject))
                                m_cacheDirty = true;
                        }
                        m_pendingBuildRatings.clear();
                        if (hadIndex) emit indexRefreshed(m_index.size());
                        else emit indexLoaded(m_index.size());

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
                outcome->records = QVector<SearchRecord>{};
                trimMallocHeap();
                if (wasPending && epoch == m_scopeEpoch.load()
                    && !QThread::currentThread()->isInterruptionRequested()) {
                    buildSelected(pendingForce);
                }
            }, Qt::QueuedConnection);
        });
}

void SearchWorker::buildSelected(bool forceRefresh)
{
    const auto epoch = m_scopeEpoch.load();
    const auto cancelled = [this, epoch] {
        return m_scopeEpoch.load() != epoch || QThread::currentThread()->isInterruptionRequested();
    };
    if (cancelled()) return;

    CacheSignature current;
    try {
        using namespace muzaiten::domain;
        if (!m_db->beginTransaction()) {
            m_lastBuildFailed = true;
            emitBuildError(Async::classifyStorageMessage(m_db->lastError(), QStringLiteral("search_index")));
            return;
        }
        const auto rollback = muzaiten::native::makeScopeGuard([this] { m_db->rollbackTransaction(); });
        if (!m_coreReader || !m_coreReader->matchesPath(*m_core)) {
            m_coreReader.reset();
            auto opened = CoreStore::openReusableReader(*m_core);
            if (!opened) throw AsyncStoreRejection(Async::errorFromCore(opened.error(), QStringLiteral("search_index")));
            m_coreReader = std::make_unique<CoreStore>(std::move(*opened));
        }
        auto snap = m_coreReader->beginSnapshot(*m_core);
        if (!snap) {
            m_coreReader.reset();
            auto opened = CoreStore::openReusableReader(*m_core);
            if (!opened) throw AsyncStoreRejection(Async::errorFromCore(opened.error(), QStringLiteral("search_index")));
            m_coreReader = std::make_unique<CoreStore>(std::move(*opened));
            snap = m_coreReader->beginSnapshot(*m_core);
            if (!snap) throw AsyncStoreRejection(Async::errorFromCore(snap.error(), QStringLiteral("search_index")));
        }
        current = readSelectedSignature(*m_db, *m_core, *m_coreReader);
        if (!current.valid()) {
            throw AsyncStoreRejection(Async::classifyStorageMessage(
                QStringLiteral("Selected search content revision is unavailable"), QStringLiteral("search_index")));
        }
    } catch (const AsyncStoreRejection &error) {
        if (!cancelled() && error.error().kind != Async::ErrorKind::Cancelled) {
            m_lastBuildFailed = true;
            emitBuildError(error.error());
        }
        return;
    } catch (const AsyncStoreFault &error) {
        if (!cancelled() && error.error().kind != Async::ErrorKind::Cancelled) {
            m_lastBuildFailed = true;
            emitBuildError(error.error());
        }
        return;
    } catch (const std::exception &error) {
        if (!cancelled()) {
            m_lastBuildFailed = true;
            emitBuildError(Async::classifyStorageMessage(QString::fromUtf8(error.what()), QStringLiteral("search_index")));
        }
        return;
    }

    if (cancelled()) return;

    if (!forceRefresh && current == m_installedSignature && !m_selectedBuildThread.joinable() && !m_selectedBuildPending) {
        m_lastBuildFailed = false;
        emit cacheDecision(QStringLiteral("hit"), current.catalogueRevision);
        emit indexLoaded(m_index.size());
        return;
    }
    if (!forceRefresh && m_selectedBuildThread.joinable() && m_selectedBuildSignature == current && !m_selectedBuildPendingForce) {
        return;
    }

    const bool keepLiveIndex = sameCoreScope(m_installedSignature, current) && !m_index.isEmpty();
    const quint64 generation = ++m_buildGeneration;
    cancelCacheWrite();
    const QString path = scopedCachePath(m_core.get());
    const QString catPath = muzaiten::projections::catalogueProjectionPath(*m_core);
    const std::string expectedStamp = muzaiten::projections::catalogueStampFromSignature(current);

    // If a legacy search-index-<gen>.cache file exists on disk with an explicit
    // mismatching or corrupt header (e.g. a stale or tampered cache), do not
    // bypass it with an older catalogue.idx fast hit.
    bool legacyDisagrees = false;
    if (!forceRefresh && pathExists(path)) {
        CacheSignature legacySig;
        const bool headerOk = IndexCache::readHeaderSignature(path, &legacySig);
        legacyDisagrees = !headerOk || legacySig != current;
    }

    if (!forceRefresh && !legacyDisagrees && !expectedStamp.empty()) {
        auto mapped = muzaiten::projections::CatalogueRegistry::openCached(catPath, expectedStamp);
        if (mapped) {
            cancelSelectedBuild();
            const bool hadIndex = !m_index.isEmpty() && m_installedSignature.valid();
            m_index.attachMapped(std::move(mapped));
            m_installedSignature = current;
            m_cacheDirty = false;
            m_lastBuildFailed = false;
            emit cacheDecision(QStringLiteral("hit"), current.catalogueRevision);
            if (hadIndex) emit indexRefreshed(m_index.size());
            else emit indexLoaded(m_index.size());
            return;
        }
    }

    // Try compatible stale catalogue.idx before falling back to zstd IndexCache.
    if (!forceRefresh && !keepLiveIndex && !legacyDisagrees) {
        auto staleMapped = muzaiten::projections::CatalogueSnapshot::open(catPath, {});
        if (staleMapped && mappedMatchesScope(*staleMapped, current)) {
            CacheSignature staleSig = current;
            staleSig.catalogueRevision = staleMapped->meta().catalogueRevision;
            emit cacheDecision(IndexCache::mismatchReason(staleSig, current), current.catalogueRevision);
            m_index.attachMapped(std::move(staleMapped));
            m_installedSignature = staleSig;
            m_cacheDirty = false;
            m_lastBuildFailed = false;
            emit indexLoaded(m_index.size());
            emit indexRefreshing();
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
            QVector<SearchRecord> records;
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

    const QString reason = forceRefresh ? QStringLiteral("forced-refresh")
        : haveDiskSignature ? IndexCache::mismatchReason(diskSignature, current)
        : pathExists(path) ? QStringLiteral("invalid-cache") : QStringLiteral("missing-cache");
    emit cacheDecision(reason, current.catalogueRevision);

    if (!forceRefresh && cached.ok && cached.signature == current) {
        cancelSelectedBuild();
        const bool hadIndex = !m_index.isEmpty() && m_installedSignature.valid();
        m_index.build(std::move(cached.records));
        m_installedSignature = current;
        m_cacheDirty = false;
        m_lastBuildFailed = false;
        if (hadIndex) emit indexRefreshed(m_index.size());
        else emit indexLoaded(m_index.size());
        return;
    }

    if (keepLiveIndex) {
        emit indexRefreshing();
    } else if (!forceRefresh && cached.ok && sameCoreScope(cached.signature, current)) {
        // Serve a compatible stale on-disk cache immediately while the fresh
        // Core snapshot builds off the query thread.
        m_index.build(std::move(cached.records));
        m_installedSignature = cached.signature;
        m_cacheDirty = false;
        m_lastBuildFailed = false;
        emit indexLoaded(m_index.size());
        emit indexRefreshing();
    }

    m_selectedBuildPendingForce = m_selectedBuildPendingForce || forceRefresh;
    startSelectedBuild(generation, current);
}

void SearchWorker::readChunk(quint64 generation)
{
    if (generation != m_buildGeneration || !m_cursor) {
        return; // superseded by a newer build/clear
    }
    constexpr int kChunk = 3000; // bounds per-batch work so queries stay snappy
    QVector<SearchRecord> batch;
    const bool more = m_cursor->nextBatch(kChunk, batch);
    if (!m_cursor->lastError().isEmpty()) {
        const QString error = m_cursor->lastError();
        closeSnapshot();
        m_staging.clear();
        emitBuildError(Async::classifyStorageMessage(error, QStringLiteral("search_index")));
        return;
    }
    if (!batch.isEmpty()) {
        if (m_buildMode == BuildMode::Foreground) {
            m_index.append(std::move(batch));
            emit indexGrew(m_index.size());
        } else {
            m_staging.append(std::move(batch)); // silent until the swap
        }
    }
    if (more) {
        QMetaObject::invokeMethod(this, "readChunk", Qt::QueuedConnection, Q_ARG(quint64, generation));
    } else {
        finishBuild(generation);
    }
}

void SearchWorker::finishBuild(quint64 generation)
{
    if (generation != m_buildGeneration) return;
    closeSnapshot();
    if (m_buildMode == BuildMode::Background) {
        m_index = std::move(m_staging); // atomic swap (worker is single-threaded)
        m_staging.clear();
        m_installedSignature = m_buildSignature;
        m_cacheDirty = false;
        emit indexRefreshed(m_index.size());
    } else {
        m_installedSignature = m_buildSignature;
        m_cacheDirty = false;
        emit indexLoaded(m_index.size());
    }
    if (generation == m_buildGeneration) {
        const auto live = liveSignature(*m_db, m_core.get());
        if (!live.valid()) {
            emitBuildError(Async::classifyStorageMessage(
                QStringLiteral("Search content revision is unavailable"), QStringLiteral("search_index")));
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
    const quint64 generation = m_buildGeneration;
    const CacheSignature signature = m_cacheWriteSignature;
    const auto epoch = m_scopeEpoch.load();
    const auto cancelled = std::make_shared<std::atomic<bool>>(false);
    m_cacheCancelled = cancelled;
    auto prepared = std::make_shared<std::unique_ptr<IndexCache::PreparedWrite>>();
    if (m_index.isMapped() && !m_hasCustomCacheWriter) {
        auto mapped = m_index.mappedSnapshot();
        auto overrides = m_index.mappedRatingOverrides();
        const QString catPath = m_core ? muzaiten::projections::catalogueProjectionPath(*m_core) : QString{};
        const QString stagedCatPath = catPath.isEmpty()
            ? QString{}
            : catPath + QStringLiteral(".ratings-staged-") + QString::fromStdString(muzaiten::native::randomUuidV4());
        auto updatedMapped = std::make_shared<std::shared_ptr<const muzaiten::projections::CatalogueSnapshot>>();
        m_cacheThread = std::jthread(
            [path = scopedCachePath(m_core.get()), catPath, stagedCatPath, signature, mapped = std::move(mapped),
             overrides = std::move(overrides), cancelled, prepared, updatedMapped, this, generation, epoch]() mutable {
                const auto isCancelled = [cancelled, this, epoch] {
                    return cancelled->load() || m_scopeEpoch.load() != epoch;
                };
                if (!overrides.isEmpty() && !stagedCatPath.isEmpty() && !isCancelled()) {
                    if (mapped->writeUpdatedRatings(stagedCatPath, overrides, isCancelled)) {
                        *updatedMapped = muzaiten::projections::CatalogueSnapshot::open(stagedCatPath, mapped->stamp());
                        if (!*updatedMapped) {
                            removeFileQuietly(stagedCatPath);
                        }
                    } else {
                        removeFileQuietly(stagedCatPath);
                    }
                }
                if (!isCancelled()) {
                    *prepared = IndexCache::prepareFromGenerator(
                        path, signature, static_cast<quint64>(mapped->trackCount()),
                        [&mapped, &overrides](quint64 idx) {
                            const int key = static_cast<int>(idx);
                            const auto it = overrides.constFind(key);
                            std::optional<int> ratingOv;
                            if (it != overrides.cend()) ratingOv = it.value();
                            return mapped->materializeSearchRecord(static_cast<std::uint32_t>(idx), ratingOv);
                        },
                        isCancelled);
                }
                mapped.reset();
                trimMallocHeap();
                QMetaObject::invokeMethod(this, [this, generation, signature, cancelled, prepared, updatedMapped, catPath, stagedCatPath, epoch]() {
                    if (m_cacheThread.joinable()) {
                        m_cacheThread.join();
                    }
                    m_cacheCancelled.reset();
                    bool published = false;
                    bool catPromoted = false;
                    if (!cancelled->load() && generation == m_buildGeneration && epoch == m_scopeEpoch.load()
                        && !QThread::currentThread()->isInterruptionRequested()) {
                        const auto live = currentLiveSignature();
                        if (!live.valid()) {
                            emitBuildError(Async::classifyStorageMessage(
                                QStringLiteral("Search content revision is unavailable"), QStringLiteral("search_index")));
                        } else if (live == signature) {
                            if (*updatedMapped && !catPath.isEmpty() && !stagedCatPath.isEmpty()) {
                                const std::string srcEnc = encodePath(stagedCatPath);
                                const std::string dstEnc = encodePath(catPath);
                                if (::rename(srcEnc.c_str(), dstEnc.c_str()) == 0) {
                                    catPromoted = true;
                                    // Preserve CatalogueDelta live radio flags: rating-only
                                    // rewrites do not persist flag edits.
                                    muzaiten::projections::CatalogueRegistry::publishCached(
                                        catPath, *updatedMapped, std::nullopt, /*clearDelta=*/false);
                                    if (m_index.isMapped() && m_installedSignature == signature) {
                                        // Keep any newer rating edits made while the write ran.
                                        const auto pendingOverrides = m_index.mappedRatingOverrides();
                                        m_index.attachMapped(*updatedMapped);
                                        for (auto it = pendingOverrides.cbegin(); it != pendingOverrides.cend(); ++it) {
                                            const auto idx = static_cast<std::uint32_t>(it.key());
                                            if (idx < (*updatedMapped)->trackCount()
                                                && (*updatedMapped)->tracks()[idx].effectiveRating != it.value()) {
                                                const auto p = (*updatedMapped)->qstring((*updatedMapped)->tracks()[idx].path);
                                                m_index.updateTrackRating(p, it.value());
                                            }
                                        }
                                    }
                                }
                            }
                            if (*prepared) published = (*prepared)->publish();
                        } else if (!m_cursor && !m_selectedBuildThread.joinable()) {
                            scheduleRefresh(generation);
                        }
                    }
                    if (!catPromoted && !stagedCatPath.isEmpty()) {
                        removeFileQuietly(stagedCatPath);
                    }
                    updatedMapped->reset();
                    prepared->reset();
                    trimMallocHeap();
                    emit cacheWriteFinished(published);
                    startCacheWrite();
                }, Qt::QueuedConnection);
            });
        return;
    }
    m_cacheThread = std::jthread(
        [writer = m_cacheWriter, path = scopedCachePath(m_core.get()), signature,
         records = m_index.records(), cancelled, prepared, this, generation, epoch]() mutable {
            *prepared = writer(path, signature, records, [cancelled, this, epoch] {
                return cancelled->load() || m_scopeEpoch.load() != epoch;
            });
            records = QVector<SearchRecord>{};
            trimMallocHeap();
            QMetaObject::invokeMethod(this, [this, generation, signature, cancelled, prepared, epoch]() {
                if (m_cacheThread.joinable()) {
                    m_cacheThread.join();
                }
                m_cacheCancelled.reset();
                bool published = false;
                if (!cancelled->load() && generation == m_buildGeneration && epoch == m_scopeEpoch.load()
                    && !QThread::currentThread()->isInterruptionRequested()) {
                    const auto live = currentLiveSignature();
                    if (!live.valid()) {
                        emitBuildError(Async::classifyStorageMessage(
                            QStringLiteral("Search content revision is unavailable"), QStringLiteral("search_index")));
                    } else if (live == signature) {
                        if (*prepared) published = (*prepared)->publish();
                    } else if (!m_cursor && !m_selectedBuildThread.joinable()) {
                        scheduleRefresh(generation);
                    }
                }
                prepared->reset();
                trimMallocHeap();
                emit cacheWriteFinished(published);
                startCacheWrite();
            }, Qt::QueuedConnection);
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

void SearchWorker::setExclusions(QVector<Search::ExcludeRule> rules)
{
    m_excludes = compileExcludes(rules);
    ++m_exclusionVersion;
}

void SearchWorker::setDetailedRanking(const RankConfig &config)
{
    setExclusions(config.excludes);
    m_detailedRanker.setConfig(config);
}

void SearchWorker::updateTrackRating(const QString &path, int rating0To100, const QString &recordingSubject,
                                     bool persistCache)
{
    if (m_core) {
        auto delta = muzaiten::projections::CatalogueRegistry::deltaFor(
            muzaiten::projections::catalogueProjectionPath(*m_core));
        if (!path.isEmpty()) {
            const QByteArray u = path.toUtf8();
            delta->setRatingByPath(std::string_view(u.constData(), static_cast<std::size_t>(u.size())),
                                   rating0To100, true);
        }
        if (!recordingSubject.isEmpty()) {
            const QByteArray u = recordingSubject.toUtf8();
            delta->setRatingByRecording(std::string_view(u.constData(), static_cast<std::size_t>(u.size())),
                                        rating0To100, true);
        }
    }
    if (m_selectedBuildThread.joinable()) {
        m_pendingBuildRatings.push_back({path, rating0To100, recordingSubject});
    }
    const bool changed = m_index.updateTrackRating(path, rating0To100, recordingSubject);
    if (changed) {
        m_cacheDirty = true;
        emit ratingsUpdated();
    }
    if (persistCache && m_cacheDirty && m_installedSignature.valid() && !m_cursor && !m_selectedBuildThread.joinable()) {
        m_cacheDirty = false;
        m_cacheWriteSignature = m_installedSignature;
        cancelCacheWrite();
        m_cacheWritePending = true;
        startCacheWrite();
    }
}

void SearchWorker::submitQuery(quint64 queryId, const QString &queryString, bool fuzzyMode)
{
    m_latestQueryId.store(queryId);
    QMetaObject::invokeMethod(this, [this, queryId, queryString, fuzzyMode]() {
        if (m_latestQueryId.load() == queryId) runQuery(queryId, queryString, fuzzyMode);
    }, Qt::QueuedConnection);
}

void SearchWorker::submitDetailedQuery(quint64 queryId, const QString &queryString, bool fuzzyMode,
                                       QObject *receiver, DetailedQueryCallback callback)
{
    QPointer<QObject> guard(receiver);
    QMetaObject::invokeMethod(this, [this, queryId, queryString, fuzzyMode, guard,
                                     callback = std::move(callback)]() mutable {
        DetailedQueryResult out;
        out.queryId = queryId;
        out.indexedTracks = m_index.size();
        const auto t0 = std::chrono::steady_clock::now();
        const SearchQuery q = SearchQuery::parse(queryString);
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
        if (!guard || !callback) return;
        QMetaObject::invokeMethod(guard.data(), [guard, callback = std::move(callback),
                                                 out = std::move(out)]() mutable {
            if (guard && callback) callback(std::move(out));
        }, Qt::QueuedConnection);
    }, Qt::QueuedConnection);
}

void SearchWorker::runQuery(quint64 queryId, const QString &queryString, bool fuzzyMode)
{
    if (m_index.isEmpty()) {
        emit resultsReady(queryId, {}, 0, 0);
        return;
    }

    const SearchQuery q = SearchQuery::parse(queryString);
    int totalMatches = 0;
    int hiddenMatches = 0;
    QVector<ScoredResult> results = m_narrowingCache.run(
        m_index, q, fuzzyMode, m_excludes, m_exclusionVersion, &totalMatches,
        [this, queryId] { return m_latestQueryId.load() != queryId; }, &hiddenMatches);

    // Only emit if this is still the most recent query
    if (m_latestQueryId.load() == queryId) {
        emit resultsReady(queryId, std::move(results), totalMatches, hiddenMatches);
    }
}

} // namespace Search
