#pragma once

#include "app/StoreFile.h"
#include "core/AsyncResult.h"
#include "native/EventLoop.h"
#include "native/Signal.h"

// Background worker that owns the search index and runs queries off the GUI
// thread. Lives on its own EventLoop thread.

#include "search/Exclusion.h"
#include "search/IndexCache.h"
#include "search/NarrowingCache.h"
#include "search/ResultRanker.h"
#include "search/SearchIndex.h"
#include "search/SearchQuery.h"
#include "search/SearchSource.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

class Database;
class TrackSearchCursor;

namespace muzaiten::domain { class CorePath; class CoreStore; }

namespace Search {

struct DetailedQueryResult {
    std::uint64_t queryId = 0;
    std::vector<ScoredResult> results;
    int totalMatches = 0;
    int hiddenMatches = 0;
    int indexedTracks = 0;
    std::int64_t parseUs = 0;
    std::int64_t matchUs = 0;
    bool narrowingCacheHit = false;
};

class SearchWorker {
public:
    using CacheWriter = std::function<std::unique_ptr<IndexCache::PreparedWrite>(
        const std::string &, const CacheSignature &, const std::vector<SearchRecord> &,
        const std::function<bool()> &)>;
    using DetailedQueryCallback = std::function<void(DetailedQueryResult)>;
    // One bounded step of work on a ranked result, run on the worker thread.
    // Returns true once nothing is left to do; the result is delivered then.
    using DetailedQueryStep = std::function<bool(DetailedQueryResult &, const SearchQuery &)>;

    // The writer runs on the persistence thread and must honor cancellation.
    explicit SearchWorker(const StoreFile &dbPath, CacheWriter writer = {},
        std::shared_ptr<const muzaiten::domain::CorePath> core = {},
        muzaiten::native::EventLoop *loop = nullptr);
    ~SearchWorker();

    SearchWorker(const SearchWorker &) = delete;
    SearchWorker &operator=(const SearchWorker &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }
    [[nodiscard]] muzaiten::native::EventLoop &eventLoop() const noexcept { return *m_loop; }

    // Posts a task onto the worker's event loop, guarded by aliveToken().
    void post(muzaiten::native::EventLoop::Task fn);
    void requestInterruption() { m_interrupted.store(true, std::memory_order_release); }

    // Thread-safe submission: queued queries superseded before execution are skipped.
    void supersedeBuild() { ++m_scopeEpoch; }
    void setReadBudgets(SelectedSearchSource::Budgets budgets);
    SelectedSearchSource::Budgets readBudgets() const;
    void submitQuery(std::uint64_t queryId, const std::string &queryString, bool fuzzyMode);
    // Runs one query to completion on the worker thread and posts the timed result
    // back to the caller's EventLoop while receiver (if non-empty) is alive.
    // project, when set, runs step by step before delivery. A query submitted
    // meanwhile is matched and projected first, so replies can arrive out of
    // submission order; every query is still answered in full.
    void submitDetailedQuery(std::uint64_t queryId, const std::string &queryString, bool fuzzyMode,
                             muzaiten::native::AliveToken receiver, DetailedQueryCallback callback,
                             DetailedQueryStep project = {});

    // Rebuild the index from the database. Opens a streaming cursor and pumps
    // it in chunks (see readChunk), so the index fills incrementally and queries
    // can run against a partial index as records arrive.
    void buildIndex();
    void rebuildIndex();
    // Warms the stored catalogue before anybody searches. Builds and writes
    // nothing and reports nothing: only the next buildIndex() says whether the
    // index is current, and drops it when it is not.
    void prepareIndex();

    // Internal: pull one batch from the streaming cursor and feed it to the
    // build in progress, then re-post itself until the cursor is drained.
    void readChunk(std::uint64_t generation);

    // Run a query against the current index. Emits resultsReady() with the
    // results if queryId matches the latest submitted query (stale results from
    // superseded queries are silently dropped).
    void runQuery(std::uint64_t queryId, const std::string &queryString, bool fuzzyMode);

    // Release the in-memory index, freeing memory. The next buildIndex()
    // reloads it from the database.
    void clearIndex();

    // Release SQLite page caches, transient narrowing vectors, and unused
    // allocator pages while keeping the live search index attached.
    void releaseIdleMemory();

    // Update the exclusion rules; compiled once and applied to every query.
    void setExclusions(std::vector<Search::ExcludeRule> rules);
    void setDetailedRanking(const RankConfig &config);

    // Patch a track rating in place inside the resident index (and optionally
    // rewrite the on-disk cache) without re-reading Core or SQLite.
    void updateTrackRating(const std::string &path, int rating0To100, const std::string &recordingSubject = {},
                           bool persistCache = true);

    muzaiten::native::Signal<> ratingsUpdated;
    muzaiten::native::Signal<bool> cacheWriteFinished;
    muzaiten::native::Signal<std::string, std::int64_t> cacheDecision;
    muzaiten::native::Signal<int> indexGrew;
    muzaiten::native::Signal<int> indexLoaded;
    muzaiten::native::Signal<> indexRefreshing;
    muzaiten::native::Signal<int> indexRefreshed;
    muzaiten::native::Signal<const std::string &> indexError;
    muzaiten::native::Signal<const Async::Error &> indexFailed;
    muzaiten::native::Signal<std::uint64_t, std::vector<Search::ScoredResult>, int, int> resultsReady;

private:
    enum class BuildMode { Foreground, Background };

    // A matched query whose projection or delivery is outstanding.
    struct DetailedReply {
        SearchQuery query;
        DetailedQueryResult result;
        DetailedQueryStep project;
        DetailedQueryCallback callback;
        muzaiten::native::AliveToken receiver;
        muzaiten::native::EventLoop *callerLoop = nullptr;
    };
    void finishDetailedQueries();
    void finishBuild(std::uint64_t generation);
    void startBuild(bool forceRefresh, bool preserveLiveIndex = false, bool storedOnly = false);
    void closeSnapshot();
    void buildSelected(bool forceRefresh, bool storedOnly = false);
    void cancelSelectedBuild();
    void startSelectedBuild(std::uint64_t generation, const CacheSignature &target);
    CacheSignature currentLiveSignature();
    void scheduleRefresh(std::uint64_t generation);
    void emitBuildError(Async::Error error);
    // Edits of the shared ratings that are newer than `readAt` stay there.
    void applyStoredRatings(const StoredRatings &ratings, bool persist,
                            std::uint64_t readAt = std::numeric_limits<std::uint64_t>::max());
    void persistRatings();
    void cancelCacheWrite();
    void startCacheWrite();

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::NativeTimer m_refreshTimer;
    std::atomic<bool> m_interrupted{false};
    bool m_snapshotOpen = false;
    bool m_lastBuildFailed = false;
    mutable std::mutex m_budgetMutex;
    SelectedSearchSource::Budgets m_readBudgets;
    std::uint64_t m_refreshTimerGeneration = 0;
    std::uint64_t m_refreshTimerEpoch = 0;

    StoreFile m_dbPath;
    std::shared_ptr<const muzaiten::domain::CorePath> m_core;
    std::unique_ptr<muzaiten::domain::CoreStore> m_coreReader;
    std::atomic<std::uint64_t> m_scopeEpoch{0};
    CacheSignature m_installedSignature;
    bool m_prepared = false; // m_index is a warmed one that no build has checked
    std::string m_preparedStamp; // the last Core write that the warmed ratings hold
    SearchIndex m_index;       // live, queryable index
    SearchIndex m_staging;     // background-refresh build target, swapped into m_index when done
    ExclusionSet m_excludes;
    ResultRanker m_detailedRanker;
    NarrowingCache m_narrowingCache;
    std::uint64_t m_exclusionVersion = 0;
    std::atomic<std::uint64_t> m_latestQueryId{0};
    std::atomic<std::uint64_t> m_detailedSubmitted{0};
    std::uint64_t m_detailedStarted = 0;         // worker thread only
    std::vector<DetailedReply> m_detailedReplies; // worker thread only, newest last
    Database *m_db = nullptr;  // opened on the worker thread in buildIndex()

    // Streaming build state. m_buildGeneration bumps on every build/clear so
    // stale chunk events from a superseded stream abort.
    std::uint64_t m_buildGeneration = 0;
    BuildMode m_buildMode = BuildMode::Foreground;
    CacheSignature m_buildSignature;      // signature pinned by the in-flight streaming build
    CacheSignature m_cacheWriteSignature; // signature to stamp the next queued disk cache write
    std::unique_ptr<TrackSearchCursor> m_cursor;

    struct PendingRatingPatch {
        std::string path;
        int rating0To100 = -1;
        std::string recordingSubject;
    };
    std::jthread m_selectedBuildThread;
    std::shared_ptr<std::atomic<bool>> m_selectedBuildCancelled;
    CacheSignature m_selectedBuildSignature;
    bool m_selectedBuildPending = false;
    bool m_selectedBuildPendingForce = false;
    std::vector<PendingRatingPatch> m_pendingBuildRatings;

    bool m_hasCustomCacheWriter = false;
    CacheWriter m_cacheWriter;
    std::jthread m_cacheThread;
    std::shared_ptr<std::atomic<bool>> m_cacheCancelled;
    // Only the active writer holds a record snapshot. A pending write uses
    // the live index when the active writer exits, so rebuilds cannot queue copies.
    bool m_cacheWritePending = false;
    bool m_cacheDirty = false;
    muzaiten::native::AliveGuard m_alive;
};

} // namespace Search
