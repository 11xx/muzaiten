#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/AppPaths.h"
#include "app/StoreFile.h"
#include "app/StoreGeneration.h"
#include "db/Database.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Signal.h"
#include "native/SqliteDb.h"
#include "search/IndexCache.h"
#include "search/SearchWorker.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

using namespace Search;

namespace {

StoreFile makeStoreFile(std::string path)
{
    nt::TempDir root("muzaiten-store-gen-");
    nt::ScopedEnv env("MUZAITEN_STATE_ROOT", root.pathString());
    return StoreGeneration::select().inputFile(std::move(path));
}

struct Semaphore {
    std::counting_semaphore<> sem{0};
    std::atomic<int> availableCount{0};

    void release(int n = 1)
    {
        availableCount.fetch_add(n, std::memory_order_release);
        sem.release(n);
    }

    void acquire()
    {
        sem.acquire();
        availableCount.fetch_sub(1, std::memory_order_acq_rel);
    }

    bool tryAcquire()
    {
        if (!sem.try_acquire()) return false;
        availableCount.fetch_sub(1, std::memory_order_acq_rel);
        return true;
    }

    bool tryAcquireFor(int ms)
    {
        if (!sem.try_acquire_for(std::chrono::milliseconds(ms))) return false;
        availableCount.fetch_sub(1, std::memory_order_acq_rel);
        return true;
    }

    int available() const noexcept
    {
        return availableCount.load(std::memory_order_acquire);
    }
};

struct WriterGate {
    Semaphore entered;
    Semaphore release;
    std::atomic<int> calls{0};
    bool holdPrepared = false;

    SearchWorker::CacheWriter writer()
    {
        return [this](const std::string &path, const CacheSignature &signature,
                      const std::vector<SearchRecord> &records, const std::function<bool()> &cancelled) {
            ++calls;
            std::unique_ptr<IndexCache::PreparedWrite> prepared;
            if (holdPrepared) prepared = IndexCache::prepare(path, signature, records, cancelled);
            entered.release();
            release.acquire();
            if (!holdPrepared) prepared = IndexCache::prepare(path, signature, records, cancelled);
            return prepared;
        };
    }
};

class WorkerObserver final {
public:
    explicit WorkerObserver(SearchWorker *worker)
    {
        auto *loop = &muzaiten::native::EventLoop::requireCurrent();
        const auto token = m_alive.token();
        m_conns.push_back(worker->cacheDecision.connectScoped(token, [this, loop, token](std::string reason, std::int64_t rev) {
            muzaiten::native::postGuarded(*loop, token, [this, reason = std::move(reason), rev]() {
                cacheDecision(reason, rev);
            });
        }));
        m_conns.push_back(worker->indexLoaded.connectScoped(token, [this, loop, token](int count) {
            muzaiten::native::postGuarded(*loop, token, [this, count]() { indexLoaded(count); });
        }));
        m_conns.push_back(worker->indexGrew.connectScoped(token, [this, loop, token](int count) {
            muzaiten::native::postGuarded(*loop, token, [this, count]() { indexGrew(count); });
        }));
        m_conns.push_back(worker->indexRefreshing.connectScoped(token, [this, loop, token]() {
            muzaiten::native::postGuarded(*loop, token, [this]() { indexRefreshing(); });
        }));
        m_conns.push_back(worker->indexRefreshed.connectScoped(token, [this, loop, token](int count) {
            muzaiten::native::postGuarded(*loop, token, [this, count]() { indexRefreshed(count); });
        }));
        m_conns.push_back(worker->resultsReady.connectScoped(token, [this, loop, token](std::uint64_t queryId, std::vector<Search::ScoredResult> results, int total, int hidden) {
            muzaiten::native::postGuarded(*loop, token, [this, queryId, results = std::move(results), total, hidden]() mutable {
                resultsReady(queryId, results, total, hidden);
            });
        }));
        m_conns.push_back(worker->cacheWriteFinished.connectScoped(token, [this, loop, token](bool published) {
            muzaiten::native::postGuarded(*loop, token, [this, published]() { cacheWriteFinished(published); });
        }));
    }

    muzaiten::native::Signal<std::string, std::int64_t> cacheDecision;
    muzaiten::native::Signal<int> indexLoaded;
    muzaiten::native::Signal<int> indexGrew;
    muzaiten::native::Signal<> indexRefreshing;
    muzaiten::native::Signal<int> indexRefreshed;
    muzaiten::native::Signal<std::uint64_t, std::vector<Search::ScoredResult>, int, int> resultsReady;
    muzaiten::native::Signal<bool> cacheWriteFinished;

private:
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_conns;
};

class WorkerThread final {
public:
    explicit WorkerThread(const std::string &path, std::shared_ptr<WriterGate> gateArg = {})
        : gate(std::move(gateArg))
        , workerOwned(std::make_unique<SearchWorker>(
              makeStoreFile(path),
              this->gate ? this->gate->writer() : SearchWorker::CacheWriter{},
              std::shared_ptr<const muzaiten::domain::CorePath>{}, &loop))
        , worker(workerOwned.get())
        , observer(worker)
        , thread([this]() {
            loop.run();
            workerOwned.reset();
        })
    {
    }

    ~WorkerThread()
    {
        if (worker != nullptr) {
            sync([this]() { worker->clearIndex(); });
        }
        if (gate) gate->release.release(100);
        loop.post([this]() {
            workerOwned.reset();
            worker = nullptr;
            loop.quit();
        });
        if (thread.joinable()) thread.join();
    }

    void sync(std::function<void()> fn)
    {
        std::promise<void> p;
        auto f = p.get_future();
        loop.post([fn = std::move(fn), p = std::move(p)]() mutable {
            if (fn) fn();
            p.set_value();
        });
        f.wait();
    }

    void build(bool force = false)
    {
        worker->post([w = worker, force]() {
            if (force) w->rebuildIndex();
            else w->buildIndex();
        });
    }

    std::shared_ptr<WriterGate> gate;
    muzaiten::native::EventLoop loop;
    std::unique_ptr<SearchWorker> workerOwned;
    SearchWorker *worker;
    WorkerObserver observer;
    std::jthread thread;
};

std::vector<std::uint8_t> bytes(const std::filesystem::path &path)
{
    return nt::readFileBytes(path).value_or(std::vector<std::uint8_t>{});
}

std::size_t regularFileCount(const std::filesystem::path &dir)
{
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec)) return 0;
    std::size_t count = 0;
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.is_regular_file(ec)) ++count;
    }
    return count;
}

void removeFileIfExists(const std::filesystem::path &path)
{
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

} // namespace

class TestSearchWorker final {
public:
    NT_SUITE(TestSearchWorker)
        NT_CASE(queryCompletesBeforeSerializationAndWarmStartHits)
        NT_CASE(sourceChangeDuringSerializationDiscardsBytesAndRefreshes)
        NT_CASE(supersededPreparedWriteCannotOvertakeLatestBuild)
        NT_CASE(clearDiscardsPreparedWriteAndReleasesIndex)
        NT_CASE(canceledStreamDoesNotPersist)
        NT_CASE(clearDuringParallelFoldSupersedesStream)
        NT_CASE(failedPersistenceKeepsIndexQueryable)
        NT_CASE(shutdownCancelsWriterWithoutPublishing)
        NT_CASE(supersededBuildKeepsLiveIndexInsteadOfReloadingStaleCache)
        NT_CASE(restoredDatabaseBackupInvalidatesCacheAfterMatchingWrites)
        NT_CASE(sameRevisionRebuildKeepsPendingCacheWriteAlive)
        NT_CASE(mpdRevisionRepairFixesInvalidStateAndRefreshesTokenOnTriggerRebuild)
        NT_CASE(ratingPersistenceDuringBackgroundRefreshDoesNotClobberBuildSignature)
        NT_CASE(releaseIdleMemoryPreservesLiveIndexAndQueries)
        NT_CASE(newerDetailedQueryOvertakesOlderProjection)
        NT_CASE(detailedQueryBacklogFinishesOldestReply)
    NT_END_SUITE()

private:
    std::optional<nt::TempDir> m_temp;
    std::optional<nt::ScopedEnv> m_stateRootEnv;
    std::optional<nt::ScopedEnv> m_cacheDirEnv;
    std::unique_ptr<Database> m_db;
    Track m_track;

    std::string dbPath() const { return m_temp->filePathString("library.sqlite"); }
    std::string cachePathStd() const { return IndexCache::defaultPath(); }
    CacheSignature signature() const { return IndexCache::currentSignature(*m_db); }

    bool retag(const std::string &title)
    {
        m_track.title = title;
        return m_db->upsertTrack(m_track);
    }

    // Tracks with costly mixed-script tags (polyphonic Han, kana with kanji,
    // Hangul) under one transaction, so a 3,000-row batch folds for a while.
    bool seedLibrary(int count)
    {
        static const char *titles[] = {"长发重来还乐", "東京の夜の音楽", "악단광칠 노래", "Sigur Rós Café"};
        if (!m_db->beginTransaction()) return false;
        for (int i = 0; i < count; ++i) {
            Track track;
            track.title = std::string(titles[static_cast<std::size_t>(i) % std::size(titles)]) + ' ' + std::to_string(i);
            track.artistName = track.albumArtistName = std::string(titles[static_cast<std::size_t>(i / 50) % std::size(titles)]);
            track.albumTitle = std::string(titles[static_cast<std::size_t>(i / 12) % std::size(titles)]);
            track.parentDir = "/fixture/bulk/" + std::to_string(i / 12);
            track.filename = std::to_string(i) + ".flac";
            track.path = track.parentDir + '/' + track.filename;
            if (!m_db->upsertTrack(track)) {
                m_db->rollbackTransaction();
                return false;
            }
        }
        return m_db->commitTransaction();
    }

    bool seedCache()
    {
        return IndexCache::write(cachePathStd(), signature(), m_db->allTracksForSearch());
    }

public:
    void init()
    {
        m_temp.emplace(nt::TempDir::createIn(nt::executableDir(), "search-worker-"));
        NT_VERIFY(m_temp->isValid());
        m_stateRootEnv.emplace("MUZAITEN_STATE_ROOT", m_temp->pathString());
        m_cacheDirEnv.emplace("MUZAITEN_CACHE_DIR", m_temp->filePathString("cache"));
        m_db = std::make_unique<Database>("worker-test-source");
        NT_VERIFY2(m_db->open(dbPath()), m_db->lastError());
        m_track = Track{};
        m_track.path = "/fixture/example.flac";
        m_track.parentDir = "/fixture";
        m_track.filename = "example.flac";
        m_track.artistName = m_track.albumArtistName = "Artist";
        m_track.albumTitle = "Album";
        NT_VERIFY(retag("Original"));
    }

    void cleanup()
    {
        m_db.reset();
        m_cacheDirEnv.reset();
        m_stateRootEnv.reset();
        m_temp.reset();
    }

    void queryCompletesBeforeSerializationAndWarmStartHits()
    {
        auto gate = std::make_shared<WriterGate>();
        {
            WorkerThread running(dbPath(), gate);
            nt::SignalSpy loaded(running.observer.indexLoaded);
            nt::SignalSpy results(running.observer.resultsReady);
            nt::SignalSpy finished(running.observer.cacheWriteFinished);
            muzaiten::native::ElapsedTimer queryTimer;
            std::int64_t queryNs = -1;
            auto onLoad = running.observer.indexLoaded.connectScoped([&running, &queryTimer](int) {
                queryTimer.start();
                running.worker->submitQuery(1, "original", false);
            });
            auto onRes = running.observer.resultsReady.connectScoped([&queryTimer, &queryNs](std::uint64_t, const std::vector<Search::ScoredResult> &, int, int) {
                queryNs = queryTimer.nsecsElapsed();
            });
            running.build();
            NT_TRY_COMPARE(loaded.count(), std::size_t{1});
            NT_TRY_VERIFY(gate->entered.available() > 0);
            NT_VERIFY(gate->entered.tryAcquire());
            NT_TRY_COMPARE(results.count(), std::size_t{1});
            NT_COMPARE(std::get<2>(results.first()), 1);
            NT_COMPARE(finished.count(), std::size_t{0});
            NT_VERIFY(!IndexCache::read(cachePathStd()).ok);
            NT_VERIFY(queryNs >= 0);
            std::fprintf(stdout, "Query received while serialization held: %.3f ms since submission (NativeTest event loop)\n",
                static_cast<double>(queryNs) / 1000000.0);
            gate->release.release();
            NT_TRY_COMPARE(finished.count(), std::size_t{1});
            NT_VERIFY(std::get<0>(finished.first()));
            auto saved = IndexCache::read(cachePathStd());
            NT_VERIFY(saved.ok);
            NT_VERIFY(saved.signature == signature());
            NT_COMPARE(saved.records.size(), std::size_t{1});
            NT_COMPARE(saved.records.front().title, std::string("Original"));
        }
        WorkerThread warm(dbPath(), gate);
        nt::SignalSpy decision(warm.observer.cacheDecision);
        nt::SignalSpy loaded(warm.observer.indexLoaded);
        nt::SignalSpy grew(warm.observer.indexGrew);
        nt::SignalSpy results(warm.observer.resultsReady);
        warm.build();
        NT_TRY_COMPARE(loaded.count(), std::size_t{1});
        NT_COMPARE(std::get<0>(decision.first()), std::string("hit"));
        NT_COMPARE(grew.count(), std::size_t{0});
        warm.worker->submitQuery(2, "original", false);
        NT_TRY_COMPARE(results.count(), std::size_t{1});
        NT_COMPARE(std::get<2>(results.first()), 1);
        NT_COMPARE(gate->calls.load(), 1);
    }

    void sourceChangeDuringSerializationDiscardsBytesAndRefreshes()
    {
        NT_VERIFY(seedCache());
        const auto oldBytes = bytes(cachePathStd());
        auto gate = std::make_shared<WriterGate>();
        WorkerThread running(dbPath(), gate);
        nt::SignalSpy refreshed(running.observer.indexRefreshed);
        nt::SignalSpy finished(running.observer.cacheWriteFinished);
        running.build(true);
        NT_TRY_VERIFY(gate->entered.available() > 0);
        NT_VERIFY(gate->entered.tryAcquire());
        NT_VERIFY(retag("Retagged"));
        gate->release.release();
        NT_TRY_VERIFY(gate->entered.available() > 0);
        NT_VERIFY(gate->entered.tryAcquire());
        NT_TRY_COMPARE(finished.count(), std::size_t{1});
        NT_VERIFY(!std::get<0>(finished.first()));
        NT_COMPARE(bytes(cachePathStd()), oldBytes);
        NT_TRY_COMPARE(refreshed.count(), std::size_t{2});
        gate->release.release();
        NT_TRY_COMPARE(finished.count(), std::size_t{2});
        NT_VERIFY(std::get<0>(finished.last()));
        const auto saved = IndexCache::read(cachePathStd());
        NT_VERIFY(saved.ok);
        NT_VERIFY(saved.signature == signature());
        NT_COMPARE(saved.records.front().title, std::string("Retagged"));
    }

    void supersededPreparedWriteCannotOvertakeLatestBuild()
    {
        NT_VERIFY(seedCache());
        const auto oldBytes = bytes(cachePathStd());
        auto gate = std::make_shared<WriterGate>();
        gate->holdPrepared = true;
        WorkerThread running(dbPath(), gate);
        nt::SignalSpy refreshed(running.observer.indexRefreshed);
        nt::SignalSpy finished(running.observer.cacheWriteFinished);
        nt::SignalSpy results(running.observer.resultsReady);
        running.build(true);
        NT_TRY_VERIFY(gate->entered.available() > 0);
        NT_VERIFY(gate->entered.tryAcquire());
        NT_VERIFY(retag("Intermediate"));
        running.build(true);
        NT_TRY_COMPARE(refreshed.count(), std::size_t{2});
        NT_VERIFY(retag("Latest"));
        running.build(true);
        NT_TRY_COMPARE(refreshed.count(), std::size_t{3});
        NT_COMPARE(gate->calls.load(), 1);
        running.worker->submitQuery(1, "latest", false);
        NT_TRY_COMPARE(results.count(), std::size_t{1});
        NT_COMPARE(std::get<2>(results.first()), 1);
        gate->release.release();
        NT_TRY_VERIFY(gate->entered.available() > 0);
        NT_VERIFY(gate->entered.tryAcquire());
        NT_COMPARE(gate->calls.load(), 2);
        NT_TRY_COMPARE(finished.count(), std::size_t{1});
        NT_VERIFY(!std::get<0>(finished.first()));
        NT_COMPARE(bytes(cachePathStd()), oldBytes);
        gate->release.release();
        NT_TRY_COMPARE(finished.count(), std::size_t{2});
        NT_VERIFY(std::get<0>(finished.last()));
        const auto saved = IndexCache::read(cachePathStd());
        NT_VERIFY(saved.ok);
        NT_VERIFY(saved.signature == signature());
        NT_COMPARE(saved.records.front().title, std::string("Latest"));
    }

    void clearDiscardsPreparedWriteAndReleasesIndex()
    {
        auto gate = std::make_shared<WriterGate>();
        gate->holdPrepared = true;
        WorkerThread running(dbPath(), gate);
        nt::SignalSpy finished(running.observer.cacheWriteFinished);
        nt::SignalSpy results(running.observer.resultsReady);
        running.build();
        NT_TRY_VERIFY(gate->entered.available() > 0);
        NT_VERIFY(gate->entered.tryAcquire());
        running.sync([&] { running.worker->clearIndex(); });
        running.worker->submitQuery(1, "original", false);
        NT_TRY_COMPARE(results.count(), std::size_t{1});
        NT_COMPARE(std::get<2>(results.first()), 0);
        gate->release.release();
        NT_TRY_COMPARE(finished.count(), std::size_t{1});
        NT_VERIFY(!std::get<0>(finished.first()));
        NT_VERIFY(!IndexCache::read(cachePathStd()).ok);
        NT_COMPARE(regularFileCount(AppPaths::cacheDir()), std::size_t{0});
    }

    void canceledStreamDoesNotPersist()
    {
        WorkerThread running(dbPath());
        nt::SignalSpy grew(running.observer.indexGrew);
        nt::SignalSpy loaded(running.observer.indexLoaded);
        nt::SignalSpy results(running.observer.resultsReady);
        auto grewConn = running.worker->indexGrew.connectScoped([&running](int) {
            running.worker->clearIndex();
            running.worker->submitQuery(1, "original", false);
        });
        running.build();
        NT_TRY_COMPARE(results.count(), std::size_t{1});
        NT_COMPARE(grew.count(), std::size_t{1});
        NT_COMPARE(loaded.count(), std::size_t{0});
        NT_COMPARE(std::get<2>(results.first()), 0);
        NT_VERIFY(!IndexCache::read(cachePathStd()).ok);
    }

    void clearDuringParallelFoldSupersedesStream()
    {
        // Three batches (3,000, 3,000, then the rest), each folded across
        // threads. The clear is posted only after the second batch's read is
        // already queued, and before the third batch can be queued, so it is
        // pending while the second batch folds. The stream must stop there:
        // no third batch, no completed index, nothing persisted, and a later
        // build must still read and fold the whole library.
        NT_VERIFY(seedLibrary(6500));
        WorkerThread running(dbPath());
        nt::SignalSpy grew(running.observer.indexGrew);
        nt::SignalSpy loaded(running.observer.indexLoaded);
        nt::SignalSpy results(running.observer.resultsReady);
        nt::SignalSpy finished(running.observer.cacheWriteFinished);
        Semaphore secondBatchQueued;
        Semaphore clearPosted;
        std::atomic<bool> posterDone{false};
        std::thread poster([&] {
            secondBatchQueued.acquire();
            running.worker->post([w = running.worker] { w->clearIndex(); });
            clearPosted.release();
            posterDone.store(true);
        });
        int batches = 0;
        auto connection = running.worker->indexGrew.connectScoped([&](int) {
            if (++batches == 1) {
                // Runs after this batch's handler returns, by which point the
                // second batch's read is already queued.
                running.worker->post([&] { secondBatchQueued.release(); });
            } else {
                clearPosted.acquire(); // the clear precedes any third batch in the queue
            }
        });
        running.build();
        NT_VERIFY(nt::waitFor([&] { return posterDone.load(); }, 30000));
        poster.join();
        running.sync({});
        connection.disconnect();
        running.worker->submitQuery(1, "original", false);
        NT_TRY_COMPARE(results.count(), std::size_t{1});
        NT_COMPARE(std::get<2>(results.first()), 0);
        NT_COMPARE(grew.count(), std::size_t{2});
        NT_COMPARE(loaded.count(), std::size_t{0});
        NT_COMPARE(finished.count(), std::size_t{0});
        NT_VERIFY(!IndexCache::read(cachePathStd()).ok);

        running.build();
        NT_TRY_COMPARE(loaded.count(), std::size_t{1});
        NT_COMPARE(std::get<0>(loaded.first()), 6501);
        NT_TRY_COMPARE(finished.count(), std::size_t{1});
        NT_VERIFY(std::get<0>(finished.first()));
        running.worker->submitQuery(2, "zhangfa chonglai 6496", false); // pinyin alternates
        NT_TRY_COMPARE(results.count(), std::size_t{2});
        NT_COMPARE(std::get<2>(results.last()), 1);
    }

    void failedPersistenceKeepsIndexQueryable()
    {
        SearchWorker::CacheWriter failing = [](const std::string &, const CacheSignature &,
                                              const std::vector<SearchRecord> &, const std::function<bool()> &) {
            return std::unique_ptr<IndexCache::PreparedWrite>{};
        };
        SearchWorker worker(makeStoreFile(dbPath()), failing);
        std::vector<bool> finished;
        std::vector<int> results;
        auto finConn = worker.cacheWriteFinished.connectScoped([&](bool pub) { finished.push_back(pub); });
        auto resConn = worker.resultsReady.connectScoped([&](std::uint64_t, std::vector<Search::ScoredResult>, int total, int) {
            results.push_back(total);
        });
        worker.buildIndex();
        NT_TRY_COMPARE(finished.size(), std::size_t{1});
        NT_VERIFY(!finished.front());
        worker.submitQuery(1, "original", false);
        NT_TRY_COMPARE(results.size(), std::size_t{1});
        NT_COMPARE(results.front(), 1);
        NT_VERIFY(!IndexCache::read(cachePathStd()).ok);
    }

    void shutdownCancelsWriterWithoutPublishing()
    {
        Semaphore entered;
        std::atomic<bool> canceled{false};
        SearchWorker::CacheWriter writer = [&entered, &canceled](
            const std::string &path, const CacheSignature &signature,
            const std::vector<SearchRecord> &records, const std::function<bool()> &cancelled) {
            auto prepared = IndexCache::prepare(path, signature, records, cancelled);
            entered.release();
            // Yielding only services the cancellation handshake; no delay sets correctness.
            while (!cancelled()) std::this_thread::yield();
            canceled.store(true);
            return prepared;
        };
        auto worker = std::make_unique<SearchWorker>(makeStoreFile(dbPath()), writer);
        int loadedCount = 0;
        auto loadConn = worker->indexLoaded.connectScoped([&](int) { ++loadedCount; });
        worker->buildIndex();
        NT_TRY_COMPARE(loadedCount, 1);
        NT_TRY_VERIFY(entered.available() > 0);
        NT_VERIFY(entered.tryAcquire());
        worker.reset();
        NT_VERIFY(canceled.load());
        NT_VERIFY(!IndexCache::read(cachePathStd()).ok);
        NT_COMPARE(regularFileCount(AppPaths::cacheDir()), std::size_t{0});
    }

    void supersededBuildKeepsLiveIndexInsteadOfReloadingStaleCache()
    {
        // Disk cache holds "Prebuild" (rev 1); DB moves to "Midstream" (rev 2).
        // While rev 2 streams, another commit advances DB to "Final" (rev 3).
        // After rev 2 finishes, the follow-up refresh must keep "Midstream" live
        // instead of reloading "Prebuild" from disk.
        NT_VERIFY(retag("Prebuild"));
        NT_VERIFY(seedCache());
        NT_VERIFY(retag("Midstream"));

        WorkerThread running(dbPath());
        nt::SignalSpy loaded(running.observer.indexLoaded);
        nt::SignalSpy refreshed(running.observer.indexRefreshed);
        nt::SignalSpy finished(running.observer.cacheWriteFinished);
        nt::SignalSpy results(running.observer.resultsReady);

        int refreshStarts = 0;
        int prebuildDuringFollowup = -1;
        int midstreamDuringFollowup = -1;
        auto resConn = running.worker->resultsReady.connectScoped(
            [&](std::uint64_t queryId, const std::vector<Search::ScoredResult> &, int total, int) {
                if (queryId == 101) prebuildDuringFollowup = total;
                if (queryId == 102) midstreamDuringFollowup = total;
            });
        auto refConn = running.worker->indexRefreshing.connectScoped([&] {
            ++refreshStarts;
            if (refreshStarts == 1) {
                // Worker snapshot is already pinned at rev 2; commit rev 3 now.
                Database concurrent("worker-midstream-writer");
                NT_VERIFY2(concurrent.open(dbPath()), concurrent.lastError());
                Track updated = m_track;
                updated.title = "Final";
                NT_VERIFY2(concurrent.upsertTrack(updated), concurrent.lastError());
            } else if (refreshStarts == 2) {
                // Immediately after the follow-up refresh begins, query m_index
                // directly on the worker thread before build 2 finishes.
                running.worker->submitQuery(101, "prebuild", false);
                running.worker->runQuery(101, "prebuild", false);
                running.worker->submitQuery(102, "midstream", false);
                running.worker->runQuery(102, "midstream", false);
            }
        });

        running.build();
        NT_TRY_COMPARE(refreshed.count(), std::size_t{2});
        NT_TRY_COMPARE(finished.count(), std::size_t{1});
        NT_VERIFY(std::get<0>(finished.first()));
        NT_COMPARE(refreshStarts, 2);
        NT_COMPARE(loaded.count(), std::size_t{1}); // only the initial stale-cache load
        NT_COMPARE(prebuildDuringFollowup, 0);
        NT_COMPARE(midstreamDuringFollowup, 1);

        running.worker->submitQuery(200, "final", false);
        NT_TRY_VERIFY(std::any_of(results.begin(), results.end(), [](const auto &args) {
            return std::get<0>(args) == 200U && std::get<2>(args) == 1;
        }));
        const auto saved = IndexCache::read(cachePathStd());
        NT_VERIFY(saved.ok);
        NT_COMPARE(saved.records.size(), std::size_t{1});
        NT_COMPARE(saved.records.front().title, std::string("Final"));
    }

    void restoredDatabaseBackupInvalidatesCacheAfterMatchingWrites()
    {
        for (const bool overwriteInPlace : {false, true}) {
            removeFileIfExists(cachePathStd());
            NT_VERIFY(retag("Baseline"));
            // Close the DB cleanly so the snapshot file is self-contained.
            m_db.reset();
            removeFileIfExists(dbPath() + "-wal");
            removeFileIfExists(dbPath() + "-shm");
            const auto backupBytes = bytes(dbPath());
            NT_VERIFY(!backupBytes.empty());

            // Advance branch A by one write and persist a warm cache.
            m_db = std::make_unique<Database>("worker-restore-a-" + std::to_string(int(overwriteInPlace)));
            NT_VERIFY2(m_db->open(dbPath()), m_db->lastError());
            NT_VERIFY(retag("BranchA"));
            {
                WorkerThread warm(dbPath());
                nt::SignalSpy loaded(warm.observer.indexLoaded);
                nt::SignalSpy finished(warm.observer.cacheWriteFinished);
                warm.build();
                NT_TRY_COMPARE(loaded.count(), std::size_t{1});
                NT_TRY_COMPARE(finished.count(), std::size_t{1});
                NT_VERIFY(std::get<0>(finished.first()));
            }
            const auto cachedBefore = IndexCache::read(cachePathStd());
            NT_VERIFY(cachedBefore.ok);
            NT_COMPARE(cachedBefore.records.front().title, std::string("BranchA"));

            // Restore the older backup either by replacing the file (new inode)
            // or overwriting it in place (same inode), then perform the exact
            // same single write on branch B.
            m_db.reset();
            removeFileIfExists(dbPath() + "-wal");
            removeFileIfExists(dbPath() + "-shm");
            if (overwriteInPlace) {
                NT_VERIFY(nt::writeFile(dbPath(), backupBytes));
            } else {
                const std::filesystem::path restoredTmp = m_temp->filePath("restored.sqlite");
                removeFileIfExists(restoredTmp);
                NT_VERIFY(nt::writeFile(restoredTmp, backupBytes));
                std::error_code ec;
                NT_VERIFY(std::filesystem::remove(dbPath(), ec) && !ec);
                std::filesystem::rename(restoredTmp, dbPath(), ec);
                NT_VERIFY(!ec);
            }

            m_db = std::make_unique<Database>("worker-restore-b-" + std::to_string(int(overwriteInPlace)));
            NT_VERIFY2(m_db->open(dbPath()), m_db->lastError());
            NT_VERIFY(retag("BranchB"));
            const CacheSignature afterRestore = signature();
            NT_VERIFY(afterRestore != cachedBefore.signature);
            NT_COMPARE(afterRestore.contentToken.size(), std::size_t{32});
            NT_VERIFY(afterRestore.contentToken != cachedBefore.signature.contentToken);
            if (!overwriteInPlace) {
                NT_VERIFY(afterRestore.databaseId != cachedBefore.signature.databaseId);
            } else {
                NT_COMPARE(afterRestore.contentRevision, cachedBefore.signature.contentRevision);
            }

            WorkerThread reopened(dbPath());
            nt::SignalSpy decision(reopened.observer.cacheDecision);
            nt::SignalSpy loaded(reopened.observer.indexLoaded);
            nt::SignalSpy refreshed(reopened.observer.indexRefreshed);
            nt::SignalSpy finished(reopened.observer.cacheWriteFinished);
            nt::SignalSpy results(reopened.observer.resultsReady);
            reopened.build();
            NT_TRY_COMPARE(finished.count(), std::size_t{1});
            NT_VERIFY(std::get<0>(finished.first()));
            NT_VERIFY(!decision.empty());
            NT_VERIFY(std::get<0>(decision.first()) != "hit");
            NT_VERIFY(loaded.count() + refreshed.count() >= 1);

            reopened.worker->submitQuery(1, "branchb", false);
            NT_TRY_COMPARE(results.count(), std::size_t{1});
            NT_COMPARE(std::get<2>(results.first()), 1);
            reopened.worker->submitQuery(2, "brancha", false);
            NT_TRY_COMPARE(results.count(), std::size_t{2});
            NT_COMPARE(std::get<2>(results.last()), 0);
        }
    }

    void sameRevisionRebuildKeepsPendingCacheWriteAlive()
    {
        removeFileIfExists(cachePathStd());
        auto gate = std::make_shared<WriterGate>();
        WorkerThread running(dbPath(), gate);
        nt::SignalSpy loaded(running.observer.indexLoaded);
        nt::SignalSpy finished(running.observer.cacheWriteFinished);

        running.build();
        NT_TRY_COMPARE(loaded.count(), std::size_t{1});
        NT_VERIFY(gate->entered.tryAcquireFor(5000));

        // Queue a second non-forced build while the database is unchanged and
        // the initial disk-cache write is still in progress.
        running.build();
        NT_TRY_COMPARE(loaded.count(), std::size_t{2});

        gate->release.release();
        NT_TRY_COMPARE(finished.count(), std::size_t{1});
        NT_VERIFY(std::get<0>(finished.first()));
        const auto saved = IndexCache::read(cachePathStd());
        NT_VERIFY(saved.ok);
        NT_COMPARE(saved.signature, signature());
        NT_COMPARE(saved.records.size(), std::size_t{1});
    }

    void mpdRevisionRepairFixesInvalidStateAndRefreshesTokenOnTriggerRebuild()
    {
        // Corrupt search_mpd_state with a negative revision and a 32-character nonhex token.
        m_db.reset();
        {
            auto raw = muzaiten::native::SqliteDb::open(dbPath());
            NT_VERIFY(raw.has_value());
            NT_VERIFY(raw->exec(
                "UPDATE search_mpd_state SET revision=-5, revision_token='zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz' WHERE singleton=1").has_value());
        }
        m_db = std::make_unique<Database>("mpd-repair-reopen-1");
        NT_VERIFY2(m_db->open(dbPath()), m_db->lastError());
        const auto repaired = m_db->searchContentState(/*mpdOnly=*/true);
        NT_COMPARE(repaired.revision, std::int64_t{0});
        NT_COMPARE(repaired.revisionToken.size(), std::size_t{32});
        NT_VERIFY(repaired.revisionToken != "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz");

        // Dropping an MPD trigger must refresh the token on reopen so stale caches
        // cannot survive untracked edits.
        const std::string beforeDropToken = repaired.revisionToken;
        m_db.reset();
        {
            auto raw = muzaiten::native::SqliteDb::open(dbPath());
            NT_VERIFY(raw.has_value());
            NT_VERIFY(raw->exec("DROP TRIGGER search_revision_mpd_content_update").has_value());
        }
        m_db = std::make_unique<Database>("mpd-repair-reopen-2");
        NT_VERIFY2(m_db->open(dbPath()), m_db->lastError());
        const auto refreshed = m_db->searchContentState(/*mpdOnly=*/true);
        NT_COMPARE(refreshed.revision, std::int64_t{1});
        NT_COMPARE(refreshed.revisionToken.size(), std::size_t{32});
        NT_VERIFY(refreshed.revisionToken != beforeDropToken);

        // Missing MPD trigger with revision at INT64_MAX must reset cleanly to 0
        // with a fresh token rather than overflowing to INT64_MIN.
        const std::string beforeOverflowToken = refreshed.revisionToken;
        m_db.reset();
        {
            auto raw = muzaiten::native::SqliteDb::open(dbPath());
            NT_VERIFY(raw.has_value());
            NT_VERIFY(raw->exec(
                "UPDATE search_mpd_state SET revision=9223372036854775807 WHERE singleton=1").has_value());
            NT_VERIFY(raw->exec("DROP TRIGGER search_revision_mpd_content_update").has_value());
        }
        m_db = std::make_unique<Database>("mpd-repair-reopen-3");
        NT_VERIFY2(m_db->open(dbPath()), m_db->lastError());
        const auto resetAfterMax = m_db->searchContentState(/*mpdOnly=*/true);
        NT_COMPARE(resetAfterMax.revision, std::int64_t{0});
        NT_COMPARE(resetAfterMax.revisionToken.size(), std::size_t{32});
        NT_VERIFY(resetAfterMax.revisionToken != beforeOverflowToken);
    }

    void ratingPersistenceDuringBackgroundRefreshDoesNotClobberBuildSignature()
    {
        removeFileIfExists(cachePathStd());
        NT_VERIFY(seedLibrary(3200));

        // Seed an on-disk cache for revision 1.
        {
            WorkerThread primer(dbPath());
            nt::SignalSpy finished(primer.observer.cacheWriteFinished);
            primer.build();
            NT_TRY_COMPARE_WITH_TIMEOUT(finished.count(), std::size_t{1}, 15000);
            NT_VERIFY(std::get<0>(finished.first()));
        }

        // Advance the database revision so the next build loads the stale cache
        // immediately and launches a multi-chunk background refresh.
        NT_VERIFY(retag("RefreshedTitle"));
        const CacheSignature targetSig = signature();

        WorkerThread worker(dbPath());
        nt::SignalSpy loaded(worker.observer.indexLoaded);
        nt::SignalSpy refreshing(worker.observer.indexRefreshing);
        nt::SignalSpy refreshed(worker.observer.indexRefreshed);
        nt::SignalSpy finished(worker.observer.cacheWriteFinished);

        // Queue a persistent rating edit immediately on indexRefreshing, while
        // the background refresh stream is in flight.
        auto refConn = worker.worker->indexRefreshing.connectScoped([&worker, path = m_track.path] {
            worker.worker->updateTrackRating(path, 80, {}, /*persistCache=*/true);
        });

        worker.build();
        NT_TRY_COMPARE_WITH_TIMEOUT(loaded.count(), std::size_t{1}, 15000);
        NT_TRY_COMPARE_WITH_TIMEOUT(refreshing.count(), std::size_t{1}, 15000);
        NT_TRY_COMPARE_WITH_TIMEOUT(refreshed.count(), std::size_t{1}, 15000);
        NT_TRY_COMPARE_WITH_TIMEOUT(finished.count(), std::size_t{1}, 15000);
        NT_VERIFY(std::get<0>(finished.first()));

        // Give any spurious extra refresh a window to fire, then assert only one
        // refresh and one cache write occurred and disk matches targetSig.
        NT_WAIT(150);
        NT_COMPARE(refreshing.count(), std::size_t{1});
        NT_COMPARE(refreshed.count(), std::size_t{1});
        NT_COMPARE(finished.count(), std::size_t{1});
        const auto saved = IndexCache::read(cachePathStd());
        NT_VERIFY(saved.ok);
        NT_COMPARE(saved.signature, targetSig);
    }

    void releaseIdleMemoryPreservesLiveIndexAndQueries()
    {
        NT_VERIFY(seedLibrary(64));
        WorkerThread worker(dbPath());
        nt::SignalSpy loaded(worker.observer.indexLoaded);
        nt::SignalSpy results(worker.observer.resultsReady);

        worker.build();
        NT_TRY_COMPARE_WITH_TIMEOUT(loaded.count(), std::size_t{1}, 15000);
        NT_VERIFY(std::get<0>(loaded.first()) >= 64);

        worker.worker->submitQuery(1, "Sigur", false);
        NT_TRY_COMPARE_WITH_TIMEOUT(results.count(), std::size_t{1}, 5000);
        const int beforeTotal = std::get<2>(results.last());
        NT_VERIFY(beforeTotal > 0);

        worker.sync([&worker]() { worker.worker->releaseIdleMemory(); });

        worker.worker->submitQuery(2, "Sigur", false);
        NT_TRY_COMPARE_WITH_TIMEOUT(results.count(), std::size_t{2}, 5000);
        NT_COMPARE(std::get<2>(results.last()), beforeTotal);
    }

    // A projection runs in steps on the worker. A query submitted during one is
    // answered first, and the older query still gets its complete result.
    void newerDetailedQueryOvertakesOlderProjection()
    {
        NT_VERIFY(seedLibrary(64));
        WorkerThread worker(dbPath());
        nt::SignalSpy loaded(worker.observer.indexLoaded);
        worker.build();
        NT_TRY_COMPARE_WITH_TIMEOUT(loaded.count(), std::size_t{1}, 15000);

        std::binary_semaphore entered{0};
        std::binary_semaphore proceed{0};
        std::atomic<int> olderSteps{0};
        std::atomic<int> newerSteps{0};
        std::vector<std::uint64_t> order;
        int olderTotal = 0;
        std::size_t olderRows = 0;
        const auto caller = std::this_thread::get_id();
        std::atomic<bool> badStep{false};
        muzaiten::native::AliveGuard alive;

        worker.worker->submitDetailedQuery(
            1, "Sigur", false, alive.token(),
            [&](DetailedQueryResult result) {
                order.push_back(result.queryId);
                olderTotal = result.totalMatches;
                olderRows = result.results.size();
            },
            [&](DetailedQueryResult &, const SearchQuery &query) {
                if (std::this_thread::get_id() == caller || query.terms.size() != 1) badStep = true;
                if (++olderSteps == 1) {
                    entered.release();
                    proceed.acquire();
                }
                return olderSteps.load() == 3;
            });
        entered.acquire();
        worker.worker->submitDetailedQuery(
            2, "Sigur", false, alive.token(),
            [&](DetailedQueryResult result) { order.push_back(result.queryId); },
            [&](DetailedQueryResult &, const SearchQuery &) { return ++newerSteps == 2; });
        proceed.release();

        NT_TRY_COMPARE_WITH_TIMEOUT(order.size(), std::size_t{2}, 5000);
        NT_COMPARE(order, (std::vector<std::uint64_t>{2, 1}));
        NT_COMPARE(olderSteps.load(), 3);
        NT_COMPARE(newerSteps.load(), 2);
        NT_VERIFY(!badStep.load());
        NT_VERIFY(olderTotal > 0);
        NT_COMPARE(olderRows, static_cast<std::size_t>(olderTotal));
    }

    // Queries that keep arriving do not hold back the oldest reply for ever.
    void detailedQueryBacklogFinishesOldestReply()
    {
        NT_VERIFY(seedLibrary(8));
        WorkerThread worker(dbPath());
        nt::SignalSpy loaded(worker.observer.indexLoaded);
        worker.build();
        NT_TRY_COMPARE_WITH_TIMEOUT(loaded.count(), std::size_t{1}, 15000);

        constexpr std::size_t queries = 40;
        std::mutex mutex;
        std::vector<std::uint64_t> order; // guarded by mutex: most replies land on the worker
        std::atomic<std::uint64_t> submitted{0};
        const std::function<void()> submit = [&] {
            const std::uint64_t id = ++submitted;
            worker.worker->submitDetailedQuery(
                id, "Sigur", false, {},
                [&](DetailedQueryResult result) {
                    std::scoped_lock lock(mutex);
                    order.push_back(result.queryId);
                },
                [&, step = 0](DetailedQueryResult &, const SearchQuery &) mutable {
                    // Another query is always waiting while this one is prepared.
                    if (submitted < queries) submit();
                    return ++step == 4;
                });
        };
        worker.sync(submit); // so every reply arrives on the worker's loop, in order
        const auto answered = [&] {
            std::scoped_lock lock(mutex);
            return order.size();
        };
        NT_TRY_COMPARE_WITH_TIMEOUT(answered(), queries, 15000);
        const auto oldest = std::ranges::find(order, std::uint64_t{1});
        NT_VERIFY(oldest - order.begin() < 12);
    }
};

NT_MAIN(TestSearchWorker)
