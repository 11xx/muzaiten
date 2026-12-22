#pragma once

#include "app/StoreFile.h"
#include "core/AsyncResult.h"

// Background worker that owns the search index and runs queries off the GUI
// thread.  Lives on its own QThread (same pattern as MpdImportWorker).
//
// Thread affinity: all slots execute on the worker thread (via queued
// connections).  All signals are queued back to the GUI thread.

#include "search/ResultRanker.h"
#include "search/Exclusion.h"
#include "search/IndexCache.h"
#include "search/NarrowingCache.h"
#include "search/SearchIndex.h"
#include "search/SearchQuery.h"
#include "search/SearchSource.h"

#include <QObject>
#include <QString>
#include <QVector>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

class Database;
class TrackSearchCursor;
class QTimerEvent;

namespace muzaiten::domain { class CorePath; class CoreStore; }

namespace Search {

struct DetailedQueryResult {
    quint64 queryId = 0;
    QVector<ScoredResult> results;
    int totalMatches = 0;
    int hiddenMatches = 0;
    int indexedTracks = 0;
    qint64 parseUs = 0;
    qint64 matchUs = 0;
    bool narrowingCacheHit = false;
};

class SearchWorker : public QObject {
    Q_OBJECT
public:
    using CacheWriter = std::function<std::unique_ptr<IndexCache::PreparedWrite>(
        const QString &, const CacheSignature &, const QVector<SearchRecord> &,
        const std::function<bool()> &)>;
    using DetailedQueryCallback = std::function<void(DetailedQueryResult)>;
    // The writer runs on the persistence thread and must honor cancellation.
    explicit SearchWorker(const StoreFile &dbPath, QObject *parent = nullptr, CacheWriter writer = {},
        std::shared_ptr<const muzaiten::domain::CorePath> core = {});
    ~SearchWorker() override;
    // Thread-safe submission: queued queries superseded before execution are skipped.
    void supersedeBuild() { ++m_scopeEpoch; }
    void setReadBudgets(SelectedSearchSource::Budgets budgets);
    SelectedSearchSource::Budgets readBudgets() const;
    void submitQuery(quint64 queryId, const QString &queryString, bool fuzzyMode);
    // Runs one query to completion on the worker thread and posts the timed result
    // back to receiver without being dropped by newer query submissions.
    void submitDetailedQuery(quint64 queryId, const QString &queryString, bool fuzzyMode,
                             QObject *receiver, DetailedQueryCallback callback);

public slots:
    // Rebuild the index from the database. Opens a streaming cursor and pumps
    // it in chunks (see readChunk), so the index fills incrementally and queries
    // can run against a partial index as records arrive — fzf-from-a-pipe style.
    void buildIndex();
    void rebuildIndex();

    // Internal: pull one batch from the streaming cursor and feed it to the
    // build in progress, then re-post itself until the cursor is drained.
    // Re-posting via the event loop lets queued queries interleave between
    // batches. Foreground (cold) builds append to the live index and emit
    // indexGrew() so results stream in; background (cache-refresh) builds fill a
    // staging index silently and swap it in at the end. `generation` guards
    // against a rebuild/clear superseding an in-flight stream.
    void readChunk(quint64 generation);

    // Run a query against the current index.  Emits resultsReady() with the
    // results if queryId matches the latest submitted query (stale results from
    // superseded queries are silently dropped).
    void runQuery(quint64 queryId, const QString &queryString, bool fuzzyMode);

    // Release the in-memory index, freeing memory. The next buildIndex()
    // reloads it from the database.
    void clearIndex();

    // Release SQLite page caches, transient narrowing vectors, and unused
    // allocator pages while keeping the live search index attached.
    void releaseIdleMemory();

    // Update the exclusion rules; compiled once and applied to every query.
    void setExclusions(QVector<Search::ExcludeRule> rules);
    void setDetailedRanking(const RankConfig &config);

    // Patch a track rating in place inside the resident index (and optionally
    // rewrite the on-disk cache) without re-reading Core or SQLite.
    void updateTrackRating(const QString &path, int rating0To100, const QString &recordingSubject = {},
                           bool persistCache = true);

signals:
    void ratingsUpdated();
    void cacheWriteFinished(bool published);
    void cacheDecision(QString reason, qint64 revision);
    void indexGrew(int trackCount);   // a cold-build batch landed — queries can run on the partial index
    void indexLoaded(int trackCount); // index queryable: cold build done, or a (possibly stale) cache loaded
    void indexRefreshing();           // a quiet background cache-refresh build has begun
    void indexRefreshed(int trackCount); // background refresh done; live index swapped to the fresh data
    void indexError(const QString &error);
    void indexFailed(const Async::Error &error);
    void resultsReady(quint64 queryId, QVector<Search::ScoredResult> results,
                      int totalMatches, int hiddenMatches);

protected:
    void timerEvent(QTimerEvent *event) override;

private:
    // Whether the in-flight stream feeds the live index (cold start, streams in
    // visibly) or a staging index swapped in on completion (background refresh
    // while the cached index keeps serving queries).
    enum class BuildMode { Foreground, Background };

    void finishBuild(quint64 generation);
    void startBuild(bool forceRefresh, bool preserveLiveIndex = false);
    void closeSnapshot();
    void buildSelected(bool forceRefresh);
    void cancelSelectedBuild();
    void startSelectedBuild(quint64 generation, const CacheSignature &target);
    CacheSignature currentLiveSignature();
    void scheduleRefresh(quint64 generation);
    void emitBuildError(Async::Error error);
    void cancelCacheWrite();
    void startCacheWrite();
    bool m_snapshotOpen = false;
    bool m_lastBuildFailed = false;
    mutable std::mutex m_budgetMutex;
    SelectedSearchSource::Budgets m_readBudgets;
    int m_refreshTimerId = 0;
    quint64 m_refreshTimerGeneration = 0;
    quint64 m_refreshTimerEpoch = 0;

    StoreFile   m_dbPath;
    std::shared_ptr<const muzaiten::domain::CorePath> m_core;
    std::unique_ptr<muzaiten::domain::CoreStore> m_coreReader;
    std::atomic<quint64> m_scopeEpoch{0};
    CacheSignature m_installedSignature;
    SearchIndex m_index;       // live, queryable index
    SearchIndex m_staging;     // background-refresh build target, swapped into m_index when done
    ExclusionSet m_excludes;
    ResultRanker m_detailedRanker;
    NarrowingCache m_narrowingCache;
    quint64 m_exclusionVersion = 0;
    std::atomic<quint64> m_latestQueryId{0};
    Database *m_db = nullptr;  // opened on the worker thread in buildIndex()

    // Streaming build state. m_buildGeneration bumps on every build/clear so
    // stale chunk events from a superseded stream abort.
    quint64 m_buildGeneration = 0;
    BuildMode m_buildMode = BuildMode::Foreground;
    CacheSignature m_buildSignature;      // signature pinned by the in-flight streaming build
    CacheSignature m_cacheWriteSignature; // signature to stamp the next queued disk cache write
    std::unique_ptr<TrackSearchCursor> m_cursor;

    struct PendingRatingPatch {
        QString path;
        int rating0To100 = -1;
        QString recordingSubject;
    };
    std::jthread m_selectedBuildThread;
    std::shared_ptr<std::atomic<bool>> m_selectedBuildCancelled;
    CacheSignature m_selectedBuildSignature;
    bool m_selectedBuildPending = false;
    bool m_selectedBuildPendingForce = false;
    QVector<PendingRatingPatch> m_pendingBuildRatings;

    bool m_hasCustomCacheWriter = false;
    CacheWriter m_cacheWriter;
    std::jthread m_cacheThread;
    std::shared_ptr<std::atomic<bool>> m_cacheCancelled;
    // Only the active writer holds a COW record snapshot. A pending write uses
    // the live index when the active writer exits, so rebuilds cannot queue copies.
    bool m_cacheWritePending = false;
    bool m_cacheDirty = false;
};

} // namespace Search
