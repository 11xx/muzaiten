#include "search/SearchWorker.h"

#include "db/AsyncStoreWorker.h"
#include "db/Database.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"
#include "search/SearchSource.h"

#include <QMutexLocker>
#include <QUuid>
#include <QFileInfo>
#include <QThread>

namespace Search {

SearchWorker::SearchWorker(const StoreFile &dbPath, QObject *parent, CacheWriter writer,
    std::shared_ptr<const muzaiten::domain::CorePath> core)
    : QObject(parent)
    , m_dbPath(dbPath)
    , m_core(std::move(core))
    , m_cacheWriter(writer ? std::move(writer) : CacheWriter{
          [](const QString &path, const CacheSignature &signature,
             const QVector<SearchRecord> &records, const std::function<bool()> &cancelled) {
              return IndexCache::prepare(path, signature, records, cancelled);
          }})
{
}

SearchWorker::~SearchWorker()
{
    cancelCacheWrite();
    if (m_cacheThread) {
        m_cacheThread->wait();
        delete m_cacheThread;
    }
    closeSnapshot();
    delete m_db;
}

void SearchWorker::setReadBudgets(SelectedSearchSource::Budgets budgets)
{
    QMutexLocker lock(&m_budgetMutex);
    m_readBudgets = budgets;
}

SelectedSearchSource::Budgets SearchWorker::readBudgets() const
{
    QMutexLocker lock(&m_budgetMutex);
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
                                     .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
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
            if (m_cacheThread || m_cacheWritePending) {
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
        : QFileInfo::exists(cachePath) ? QStringLiteral("invalid-cache") : QStringLiteral("missing-cache");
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
    QMetaObject::invokeMethod(this, [this, generation] {
        if (m_buildGeneration == generation) startBuild(false, true);
    }, Qt::QueuedConnection);
}

void SearchWorker::buildSelected(bool forceRefresh)
{
    const auto epoch = m_scopeEpoch.load();
    const auto cancelled = [this, epoch] {
        return m_scopeEpoch.load() != epoch || QThread::currentThread()->isInterruptionRequested();
    };
    if (cancelled()) return;
    if (!m_db->beginTransaction()) {
        m_lastBuildFailed = true;
        emitBuildError(Async::classifyStorageMessage(m_db->lastError(), QStringLiteral("search_index")));
        return;
    }
    m_snapshotOpen = true;
    const SelectedSearchSource::Budgets budgets = readBudgets();
    try {
        const SelectedSearchSource source(*m_db, *m_core, budgets);
        const auto current = source.signature();
        if (!current.valid()) {
            throw AsyncStoreRejection(Async::classifyStorageMessage(
                QStringLiteral("Selected search content revision is unavailable"), QStringLiteral("search_index")));
        }
        if (!forceRefresh && current == m_installedSignature) {
            closeSnapshot();
            if (cancelled()) return;
            if (liveSignature(*m_db, m_core.get()) != current) {
                scheduleRefresh(m_buildGeneration);
                return;
            }
            m_lastBuildFailed = false;
            emit cacheDecision(QStringLiteral("hit"), current.catalogueRevision);
            emit indexLoaded(m_index.size());
            return;
        }
        const quint64 generation = ++m_buildGeneration;
        cancelCacheWrite();
        const QString path = scopedCachePath(m_core.get());
        auto cached = forceRefresh ? IndexCache::Loaded{} : IndexCache::read(path, cancelled);
        const QString reason = forceRefresh ? QStringLiteral("forced-refresh") : cached.ok
            ? IndexCache::mismatchReason(cached.signature, current)
            : QFileInfo::exists(path) ? QStringLiteral("invalid-cache") : QStringLiteral("missing-cache");
        if (cancelled()) {
            closeSnapshot();
            return;
        }
        emit cacheDecision(reason, current.catalogueRevision);
        const bool hit = cached.ok && cached.signature == current;
        auto records = hit ? std::move(cached.records) : source.read(cancelled);
        closeSnapshot();
        if (cancelled()) return;
        if (liveSignature(*m_db, m_core.get()) != current) {
            scheduleRefresh(generation);
            return;
        }
        const bool hadIndex = !m_index.isEmpty() && m_installedSignature.valid();
        m_index.build(std::move(records));
        m_installedSignature = current;
        m_cacheDirty = false;
        m_lastBuildFailed = false;
        if (hadIndex && forceRefresh) emit indexRefreshed(m_index.size());
        else emit indexLoaded(m_index.size());
        if (!hit) {
            m_cacheWriteSignature = current;
            m_cacheWritePending = true;
            startCacheWrite();
        }
    } catch (const AsyncStoreRejection &error) {
        closeSnapshot();
        if (!cancelled() && error.error().kind != Async::ErrorKind::Cancelled) {
            m_lastBuildFailed = true;
            emitBuildError(error.error());
        }
    } catch (const AsyncStoreFault &error) {
        closeSnapshot();
        if (!cancelled() && error.error().kind != Async::ErrorKind::Cancelled) {
            m_lastBuildFailed = true;
            emitBuildError(error.error());
        }
    } catch (const std::exception &error) {
        closeSnapshot();
        if (!cancelled()) {
            m_lastBuildFailed = true;
            emitBuildError(Async::classifyStorageMessage(QString::fromUtf8(error.what()), QStringLiteral("search_index")));
        }
    }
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
    if (m_cacheThread || !m_cacheWritePending) return;
    m_cacheWritePending = false;
    const quint64 generation = m_buildGeneration;
    const CacheSignature signature = m_cacheWriteSignature;
    const auto epoch = m_scopeEpoch.load();
    const auto cancelled = std::make_shared<std::atomic<bool>>(false);
    m_cacheCancelled = cancelled;
    auto prepared = std::make_shared<std::unique_ptr<IndexCache::PreparedWrite>>();
    m_cacheThread = QThread::create(
        [writer = m_cacheWriter, path = scopedCachePath(m_core.get()), signature,
         records = m_index.records(), cancelled, prepared, this, epoch]() mutable {
            *prepared = writer(path, signature, records, [cancelled, this, epoch] {
                return cancelled->load() || m_scopeEpoch.load() != epoch;
            });
            records = QVector<SearchRecord>{};
        });
    connect(m_cacheThread, &QThread::finished, this,
            [this, generation, signature, cancelled, prepared, epoch] {
        m_cacheThread->wait();
        delete m_cacheThread;
        m_cacheThread = nullptr;
        m_cacheCancelled.reset();
        bool published = false;
        if (!cancelled->load() && generation == m_buildGeneration && epoch == m_scopeEpoch.load()
            && !QThread::currentThread()->isInterruptionRequested()) {
            const auto live = liveSignature(*m_db, m_core.get());
            if (!live.valid()) {
                emitBuildError(Async::classifyStorageMessage(
                    QStringLiteral("Search content revision is unavailable"), QStringLiteral("search_index")));
            } else if (live == signature) {
                if (*prepared) published = (*prepared)->publish();
            } else if (!m_cursor) {
                scheduleRefresh(generation);
            }
        }
        prepared->reset();
        emit cacheWriteFinished(published);
        startCacheWrite();
    }, Qt::QueuedConnection);
    m_cacheThread->start();
}

void SearchWorker::clearIndex()
{
    ++m_buildGeneration; // abort any in-flight stream
    cancelCacheWrite();
    closeSnapshot();
    m_staging.clear();
    m_index.clear();
    m_installedSignature = {};
    m_buildSignature = {};
    m_cacheWriteSignature = {};
    m_cacheDirty = false;
    m_lastBuildFailed = false;
}

void SearchWorker::setExclusions(QVector<Search::ExcludeRule> rules)
{
    m_excludes = compileExcludes(rules);
    ++m_exclusionVersion;
}

void SearchWorker::updateTrackRating(const QString &path, int rating0To100, const QString &recordingSubject,
                                     bool persistCache)
{
    const bool changed = m_index.updateTrackRating(path, rating0To100, recordingSubject);
    if (changed) {
        m_cacheDirty = true;
        emit ratingsUpdated();
    }
    if (persistCache && m_cacheDirty && m_installedSignature.valid() && !m_cursor) {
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

void SearchWorker::runQuery(quint64 queryId, const QString &queryString, bool fuzzyMode)
{
    if (m_core && !m_lastBuildFailed && m_installedSignature.valid()
        && liveSignature(*m_db, m_core.get()) != m_installedSignature) {
        buildIndex();
        return;
    }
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
        if (m_core && !m_lastBuildFailed && liveSignature(*m_db, m_core.get()) != m_installedSignature) {
            buildIndex();
            return;
        }
        emit resultsReady(queryId, std::move(results), totalMatches, hiddenMatches);
    }
}

} // namespace Search
