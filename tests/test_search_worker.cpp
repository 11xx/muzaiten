#include "StoreFixtureFile.h"
#include "app/AppPaths.h"
#include "db/Database.h"
#include "db/SqlUtilQt.h"
#include "search/IndexCache.h"
#include "native/EventLoop.h"
#include "search/SearchWorker.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QSemaphore>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QThread>
#include <QtTest>

#include <atomic>
#include <future>
#include <memory>

using namespace Search;

namespace {

struct WriterGate {
    QSemaphore entered;
    QSemaphore release;
    std::atomic<int> calls{0};
    bool holdPrepared = false;

    SearchWorker::CacheWriter writer()
    {
        return [this](const QString &path, const CacheSignature &signature,
                      const QVector<SearchRecord> &records, const std::function<bool()> &cancelled) {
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

class WorkerObserver : public QObject {
    Q_OBJECT
public:
    explicit WorkerObserver(SearchWorker *worker)
    {
        auto *loop = &muzaiten::native::EventLoop::requireCurrent();
        const auto token = m_alive.token();
        m_conns.push_back(worker->cacheDecision.connectScoped(token, [this, loop, token](QString reason, qint64 rev) {
            muzaiten::native::postGuarded(*loop, token, [this, reason = std::move(reason), rev]() {
                emit cacheDecision(reason, rev);
            });
        }));
        m_conns.push_back(worker->indexLoaded.connectScoped(token, [this, loop, token](int count) {
            muzaiten::native::postGuarded(*loop, token, [this, count]() { emit indexLoaded(count); });
        }));
        m_conns.push_back(worker->indexGrew.connectScoped(token, [this, loop, token](int count) {
            muzaiten::native::postGuarded(*loop, token, [this, count]() { emit indexGrew(count); });
        }));
        m_conns.push_back(worker->indexRefreshing.connectScoped(token, [this, loop, token]() {
            muzaiten::native::postGuarded(*loop, token, [this]() { emit indexRefreshing(); });
        }));
        m_conns.push_back(worker->indexRefreshed.connectScoped(token, [this, loop, token](int count) {
            muzaiten::native::postGuarded(*loop, token, [this, count]() { emit indexRefreshed(count); });
        }));
        m_conns.push_back(worker->resultsReady.connectScoped(token, [this, loop, token](quint64 queryId, QVector<Search::ScoredResult> results, int total, int hidden) {
            muzaiten::native::postGuarded(*loop, token, [this, queryId, results = std::move(results), total, hidden]() mutable {
                emit resultsReady(queryId, std::move(results), total, hidden);
            });
        }));
        m_conns.push_back(worker->cacheWriteFinished.connectScoped(token, [this, loop, token](bool published) {
            muzaiten::native::postGuarded(*loop, token, [this, published]() { emit cacheWriteFinished(published); });
        }));
    }

signals:
    void cacheDecision(QString reason, qint64 revision);
    void indexLoaded(int count);
    void indexGrew(int count);
    void indexRefreshing();
    void indexRefreshed(int count);
    void resultsReady(quint64 queryId, QVector<Search::ScoredResult> results, int total, int hidden);
    void cacheWriteFinished(bool published);

private:
    muzaiten::native::AliveGuard m_alive;
    std::vector<muzaiten::native::ScopedConnection> m_conns;
};

class WorkerThread {
public:
    explicit WorkerThread(const QString &path, std::shared_ptr<WriterGate> gate = {})
        : gate(std::move(gate))
        , workerOwned(std::make_unique<SearchWorker>(
              StoreFixtureFile::at(path),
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

QByteArray bytes(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return {};
    return file.readAll();
}

} // namespace

class TestSearchWorker : public QObject {
    Q_OBJECT
private:
    std::unique_ptr<QTemporaryDir> m_temp;
    std::unique_ptr<Database> m_db;
    Track m_track;

    QString dbPath() const { return m_temp->filePath(QStringLiteral("library.sqlite")); }
    QString cachePath() const { return IndexCache::defaultPath(); }
    CacheSignature signature() const { return IndexCache::currentSignature(*m_db); }

    bool retag(const QString &title)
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
            track.title = QString::fromUtf8(titles[i % std::size(titles)]) + QLatin1Char(' ') + QString::number(i);
            track.artistName = track.albumArtistName = QString::fromUtf8(titles[(i / 50) % std::size(titles)]);
            track.albumTitle = QString::fromUtf8(titles[(i / 12) % std::size(titles)]);
            track.parentDir = QStringLiteral("/fixture/bulk/%1").arg(i / 12);
            track.filename = QStringLiteral("%1.flac").arg(i);
            track.path = track.parentDir + QLatin1Char('/') + track.filename;
            if (!m_db->upsertTrack(track)) {
                m_db->rollbackTransaction();
                return false;
            }
        }
        return m_db->commitTransaction();
    }

    bool seedCache()
    {
        return IndexCache::write(cachePath(), signature(), m_db->allTracksForSearch());
    }

private slots:
    void initTestCase()
    {
        qRegisterMetaType<QVector<Search::ScoredResult>>();
    }

    void init()
    {
        m_temp = std::make_unique<QTemporaryDir>(QDir(QCoreApplication::applicationDirPath()).filePath(
            QStringLiteral("search-worker-XXXXXX")));
        QVERIFY(m_temp->isValid());
        qputenv("MUZAITEN_STATE_ROOT", m_temp->path().toUtf8());
        qputenv("MUZAITEN_CACHE_DIR", m_temp->filePath(QStringLiteral("cache")).toUtf8());
        m_db = std::make_unique<Database>(QStringLiteral("worker-test-source"));
        QVERIFY2(m_db->open(dbPath()), qPrintable(m_db->lastError()));
        m_track.path = QStringLiteral("/fixture/example.flac");
        m_track.parentDir = QStringLiteral("/fixture");
        m_track.filename = QStringLiteral("example.flac");
        m_track.artistName = m_track.albumArtistName = QStringLiteral("Artist");
        m_track.albumTitle = QStringLiteral("Album");
        QVERIFY(retag(QStringLiteral("Original")));
    }

    void cleanup()
    {
        m_db.reset();
        m_temp.reset();
    }

    void queryCompletesBeforeSerializationAndWarmStartHits()
    {
        auto gate = std::make_shared<WriterGate>();
        {
            WorkerThread running(dbPath(), gate);
            QSignalSpy loaded(&running.observer, &WorkerObserver::indexLoaded);
            QSignalSpy results(&running.observer, &WorkerObserver::resultsReady);
            QSignalSpy finished(&running.observer, &WorkerObserver::cacheWriteFinished);
            QElapsedTimer queryTimer;
            qint64 queryNs = -1;
            connect(&running.observer, &WorkerObserver::indexLoaded, &running.observer, [&running, &queryTimer] {
                queryTimer.start();
                running.worker->submitQuery(1, QStringLiteral("original"), false);
            });
            connect(&running.observer, &WorkerObserver::resultsReady, &running.observer, [&queryTimer, &queryNs] {
                queryNs = queryTimer.nsecsElapsed();
            });
            running.build();
            QTRY_COMPARE(loaded.count(), 1);
            QTRY_VERIFY(gate->entered.available() > 0);
            QVERIFY(gate->entered.tryAcquire());
            QTRY_COMPARE(results.count(), 1);
            QCOMPARE(results.first().at(2).toInt(), 1);
            QCOMPARE(finished.count(), 0);
            QVERIFY(!IndexCache::read(cachePath()).ok);
            QVERIFY(queryNs >= 0);
            qInfo("Query received while serialization held: %.3f ms since submission (QtTest event loop)",
                  static_cast<double>(queryNs) / 1000000.0);
            gate->release.release();
            QTRY_COMPARE(finished.count(), 1);
            QVERIFY(finished.first().first().toBool());
            auto saved = IndexCache::read(cachePath());
            QVERIFY(saved.ok);
            QVERIFY(saved.signature == signature());
            QCOMPARE(saved.records.size(), 1);
            QCOMPARE(saved.records.first().title, QStringLiteral("Original"));
        }
        WorkerThread warm(dbPath(), gate);
        QSignalSpy decision(&warm.observer, &WorkerObserver::cacheDecision);
        QSignalSpy loaded(&warm.observer, &WorkerObserver::indexLoaded);
        QSignalSpy grew(&warm.observer, &WorkerObserver::indexGrew);
        QSignalSpy results(&warm.observer, &WorkerObserver::resultsReady);
        warm.build();
        QTRY_COMPARE(loaded.count(), 1);
        QCOMPARE(decision.first().first().toString(), QStringLiteral("hit"));
        QCOMPARE(grew.count(), 0);
        warm.worker->submitQuery(2, QStringLiteral("original"), false);
        QTRY_COMPARE(results.count(), 1);
        QCOMPARE(results.first().at(2).toInt(), 1);
        QCOMPARE(gate->calls.load(), 1);
    }

    void sourceChangeDuringSerializationDiscardsBytesAndRefreshes()
    {
        QVERIFY(seedCache());
        const auto oldBytes = bytes(cachePath());
        auto gate = std::make_shared<WriterGate>();
        WorkerThread running(dbPath(), gate);
        QSignalSpy refreshed(&running.observer, &WorkerObserver::indexRefreshed);
        QSignalSpy finished(&running.observer, &WorkerObserver::cacheWriteFinished);
        running.build(true);
        QTRY_VERIFY(gate->entered.available() > 0);
        QVERIFY(gate->entered.tryAcquire());
        QVERIFY(retag(QStringLiteral("Retagged")));
        gate->release.release();
        QTRY_VERIFY(gate->entered.available() > 0);
        QVERIFY(gate->entered.tryAcquire());
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(!finished.first().first().toBool());
        QCOMPARE(bytes(cachePath()), oldBytes);
        QTRY_COMPARE(refreshed.count(), 2);
        gate->release.release();
        QTRY_COMPARE(finished.count(), 2);
        QVERIFY(finished.last().first().toBool());
        const auto saved = IndexCache::read(cachePath());
        QVERIFY(saved.ok);
        QVERIFY(saved.signature == signature());
        QCOMPARE(saved.records.first().title, QStringLiteral("Retagged"));
    }

    void supersededPreparedWriteCannotOvertakeLatestBuild()
    {
        QVERIFY(seedCache());
        const auto oldBytes = bytes(cachePath());
        auto gate = std::make_shared<WriterGate>();
        gate->holdPrepared = true;
        WorkerThread running(dbPath(), gate);
        QSignalSpy refreshed(&running.observer, &WorkerObserver::indexRefreshed);
        QSignalSpy finished(&running.observer, &WorkerObserver::cacheWriteFinished);
        QSignalSpy results(&running.observer, &WorkerObserver::resultsReady);
        running.build(true);
        QTRY_VERIFY(gate->entered.available() > 0);
        QVERIFY(gate->entered.tryAcquire());
        QVERIFY(retag(QStringLiteral("Intermediate")));
        running.build(true);
        QTRY_COMPARE(refreshed.count(), 2);
        QVERIFY(retag(QStringLiteral("Latest")));
        running.build(true);
        QTRY_COMPARE(refreshed.count(), 3);
        QCOMPARE(gate->calls.load(), 1);
        running.worker->submitQuery(1, QStringLiteral("latest"), false);
        QTRY_COMPARE(results.count(), 1);
        QCOMPARE(results.first().at(2).toInt(), 1);
        gate->release.release();
        QTRY_VERIFY(gate->entered.available() > 0);
        QVERIFY(gate->entered.tryAcquire());
        QCOMPARE(gate->calls.load(), 2);
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(!finished.first().first().toBool());
        QCOMPARE(bytes(cachePath()), oldBytes);
        gate->release.release();
        QTRY_COMPARE(finished.count(), 2);
        QVERIFY(finished.last().first().toBool());
        const auto saved = IndexCache::read(cachePath());
        QVERIFY(saved.ok);
        QVERIFY(saved.signature == signature());
        QCOMPARE(saved.records.first().title, QStringLiteral("Latest"));
    }

    void clearDiscardsPreparedWriteAndReleasesIndex()
    {
        auto gate = std::make_shared<WriterGate>();
        gate->holdPrepared = true;
        WorkerThread running(dbPath(), gate);
        QSignalSpy finished(&running.observer, &WorkerObserver::cacheWriteFinished);
        QSignalSpy results(&running.observer, &WorkerObserver::resultsReady);
        running.build();
        QTRY_VERIFY(gate->entered.available() > 0);
        QVERIFY(gate->entered.tryAcquire());
        running.sync([&] { running.worker->clearIndex(); });
        running.worker->submitQuery(1, QStringLiteral("original"), false);
        QTRY_COMPARE(results.count(), 1);
        QCOMPARE(results.first().at(2).toInt(), 0);
        gate->release.release();
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(!finished.first().first().toBool());
        QVERIFY(!IndexCache::read(cachePath()).ok);
        QCOMPARE(QDir(QString::fromStdString(AppPaths::cacheDir())).entryList(QDir::Files).size(), 0);
    }

    void canceledStreamDoesNotPersist()
    {
        WorkerThread running(dbPath());
        QSignalSpy grew(&running.observer, &WorkerObserver::indexGrew);
        QSignalSpy loaded(&running.observer, &WorkerObserver::indexLoaded);
        QSignalSpy results(&running.observer, &WorkerObserver::resultsReady);
        auto grewConn = running.worker->indexGrew.connectScoped([&running](int) {
            running.worker->clearIndex();
            running.worker->submitQuery(1, QStringLiteral("original"), false);
        });
        running.build();
        QTRY_COMPARE(results.count(), 1);
        QCOMPARE(grew.count(), 1);
        QCOMPARE(loaded.count(), 0);
        QCOMPARE(results.first().at(2).toInt(), 0);
        QVERIFY(!IndexCache::read(cachePath()).ok);
    }

    void clearDuringParallelFoldSupersedesStream()
    {
        // Three batches (3,000, 3,000, then the rest), each folded across
        // threads. The clear is posted only after the second batch's read is
        // already queued, and before the third batch can be queued, so it is
        // pending while the second batch folds. The stream must stop there:
        // no third batch, no completed index, nothing persisted, and a later
        // build must still read and fold the whole library.
        QVERIFY(seedLibrary(6500));
        WorkerThread running(dbPath());
        QSignalSpy grew(&running.observer, &WorkerObserver::indexGrew);
        QSignalSpy loaded(&running.observer, &WorkerObserver::indexLoaded);
        QSignalSpy results(&running.observer, &WorkerObserver::resultsReady);
        QSignalSpy finished(&running.observer, &WorkerObserver::cacheWriteFinished);
        QSemaphore secondBatchQueued;
        QSemaphore clearPosted;
        std::unique_ptr<QThread> poster(QThread::create([&] {
            secondBatchQueued.acquire();
            running.worker->post([w = running.worker] { w->clearIndex(); });
            clearPosted.release();
        }));
        poster->start();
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
        QVERIFY(poster->wait(30000));
        running.sync({});
        connection.disconnect();
        running.worker->submitQuery(1, QStringLiteral("original"), false);
        QTRY_COMPARE(results.count(), 1);
        QCOMPARE(results.first().at(2).toInt(), 0);
        QCOMPARE(grew.count(), 2);
        QCOMPARE(loaded.count(), 0);
        QCOMPARE(finished.count(), 0);
        QVERIFY(!IndexCache::read(cachePath()).ok);

        running.build();
        QTRY_COMPARE(loaded.count(), 1);
        QCOMPARE(loaded.first().first().toInt(), 6501);
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(finished.first().first().toBool());
        running.worker->submitQuery(2, QStringLiteral("zhangfa chonglai 6496"), false); // pinyin alternates
        QTRY_COMPARE(results.count(), 2);
        QCOMPARE(results.last().at(2).toInt(), 1);
    }

    void failedPersistenceKeepsIndexQueryable()
    {
        SearchWorker::CacheWriter failing = [](const QString &, const CacheSignature &,
                                              const QVector<SearchRecord> &, const std::function<bool()> &) {
            return std::unique_ptr<IndexCache::PreparedWrite>{};
        };
        SearchWorker worker(StoreFixtureFile::at(dbPath()), failing);
        QVector<bool> finished;
        QVector<int> results;
        auto finConn = worker.cacheWriteFinished.connectScoped([&](bool pub) { finished.push_back(pub); });
        auto resConn = worker.resultsReady.connectScoped([&](quint64, QVector<Search::ScoredResult>, int total, int) {
            results.push_back(total);
        });
        worker.buildIndex();
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(!finished.first());
        worker.submitQuery(1, QStringLiteral("original"), false);
        QTRY_COMPARE(results.count(), 1);
        QCOMPARE(results.first(), 1);
        QVERIFY(!IndexCache::read(cachePath()).ok);
    }

    void shutdownCancelsWriterWithoutPublishing()
    {
        QSemaphore entered;
        std::atomic<bool> canceled{false};
        SearchWorker::CacheWriter writer = [&entered, &canceled](
            const QString &path, const CacheSignature &signature,
            const QVector<SearchRecord> &records, const std::function<bool()> &cancelled) {
            auto prepared = IndexCache::prepare(path, signature, records, cancelled);
            entered.release();
            // Yielding only services the cancellation handshake; no delay sets correctness.
            while (!cancelled()) QThread::yieldCurrentThread();
            canceled.store(true);
            return prepared;
        };
        auto worker = std::make_unique<SearchWorker>(StoreFixtureFile::at(dbPath()), writer);
        int loadedCount = 0;
        auto loadConn = worker->indexLoaded.connectScoped([&](int) { ++loadedCount; });
        worker->buildIndex();
        QTRY_COMPARE(loadedCount, 1);
        QTRY_VERIFY(entered.available() > 0);
        QVERIFY(entered.tryAcquire());
        worker.reset();
        QVERIFY(canceled.load());
        QVERIFY(!IndexCache::read(cachePath()).ok);
        QCOMPARE(QDir(QString::fromStdString(AppPaths::cacheDir())).entryList(QDir::Files).size(), 0);
    }

    void supersededBuildKeepsLiveIndexInsteadOfReloadingStaleCache()
    {
        // Disk cache holds "Prebuild" (rev 1); DB moves to "Midstream" (rev 2).
        // While rev 2 streams, another commit advances DB to "Final" (rev 3).
        // After rev 2 finishes, the follow-up refresh must keep "Midstream" live
        // instead of reloading "Prebuild" from disk.
        QVERIFY(retag(QStringLiteral("Prebuild")));
        QVERIFY(seedCache());
        QVERIFY(retag(QStringLiteral("Midstream")));

        WorkerThread running(dbPath());
        QSignalSpy loaded(&running.observer, &WorkerObserver::indexLoaded);
        QSignalSpy refreshed(&running.observer, &WorkerObserver::indexRefreshed);
        QSignalSpy finished(&running.observer, &WorkerObserver::cacheWriteFinished);
        QSignalSpy results(&running.observer, &WorkerObserver::resultsReady);

        int refreshStarts = 0;
        int prebuildDuringFollowup = -1;
        int midstreamDuringFollowup = -1;
        auto resConn = running.worker->resultsReady.connectScoped(
                [&](quint64 queryId, const QVector<Search::ScoredResult> &, int total, int) {
            if (queryId == 101) prebuildDuringFollowup = total;
            if (queryId == 102) midstreamDuringFollowup = total;
        });
        auto refConn = running.worker->indexRefreshing.connectScoped([&] {
            ++refreshStarts;
            if (refreshStarts == 1) {
                // Worker snapshot is already pinned at rev 2; commit rev 3 now.
                Database concurrent(QStringLiteral("worker-midstream-writer"));
                QVERIFY2(concurrent.open(dbPath()), qPrintable(concurrent.lastError()));
                Track updated = m_track;
                updated.title = QStringLiteral("Final");
                QVERIFY2(concurrent.upsertTrack(updated), qPrintable(concurrent.lastError()));
            } else if (refreshStarts == 2) {
                // Immediately after the follow-up refresh begins, query m_index
                // directly on the worker thread before build 2 finishes.
                running.worker->submitQuery(101, QStringLiteral("prebuild"), false);
                running.worker->runQuery(101, QStringLiteral("prebuild"), false);
                running.worker->submitQuery(102, QStringLiteral("midstream"), false);
                running.worker->runQuery(102, QStringLiteral("midstream"), false);
            }
        });

        running.build();
        QTRY_COMPARE(refreshed.count(), 2);
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(finished.first().first().toBool());
        QCOMPARE(refreshStarts, 2);
        QCOMPARE(loaded.count(), 1); // only the initial stale-cache load
        QCOMPARE(prebuildDuringFollowup, 0);
        QCOMPARE(midstreamDuringFollowup, 1);

        running.worker->submitQuery(200, QStringLiteral("final"), false);
        QTRY_VERIFY(std::any_of(results.cbegin(), results.cend(), [](const QList<QVariant> &args) {
            return args.at(0).toULongLong() == 200 && args.at(2).toInt() == 1;
        }));
        const auto saved = IndexCache::read(cachePath());
        QVERIFY(saved.ok);
        QCOMPARE(saved.records.size(), 1);
        QCOMPARE(saved.records.first().title, QStringLiteral("Final"));
    }

    void restoredDatabaseBackupInvalidatesCacheAfterMatchingWrites()
    {
        for (const bool overwriteInPlace : {false, true}) {
            QFile::remove(cachePath());
            QVERIFY(retag(QStringLiteral("Baseline")));
            // Close the DB cleanly so the snapshot file is self-contained.
            m_db.reset();
            QFile::remove(dbPath() + QStringLiteral("-wal"));
            QFile::remove(dbPath() + QStringLiteral("-shm"));
            const QByteArray backupBytes = bytes(dbPath());
            QVERIFY(!backupBytes.isEmpty());

            // Advance branch A by one write and persist a warm cache.
            m_db = std::make_unique<Database>(QStringLiteral("worker-restore-a-%1").arg(int(overwriteInPlace)));
            QVERIFY2(m_db->open(dbPath()), qPrintable(m_db->lastError()));
            QVERIFY(retag(QStringLiteral("BranchA")));
            {
                WorkerThread warm(dbPath());
                QSignalSpy loaded(&warm.observer, &WorkerObserver::indexLoaded);
                QSignalSpy finished(&warm.observer, &WorkerObserver::cacheWriteFinished);
                warm.build();
                QTRY_COMPARE(loaded.count(), 1);
                QTRY_COMPARE(finished.count(), 1);
                QVERIFY(finished.first().first().toBool());
            }
            const auto cachedBefore = IndexCache::read(cachePath());
            QVERIFY(cachedBefore.ok);
            QCOMPARE(cachedBefore.records.first().title, QStringLiteral("BranchA"));

            // Restore the older backup either by replacing the file (new inode)
            // or overwriting it in place (same inode), then perform the exact
            // same single write on branch B.
            m_db.reset();
            QFile::remove(dbPath() + QStringLiteral("-wal"));
            QFile::remove(dbPath() + QStringLiteral("-shm"));
            if (overwriteInPlace) {
                QFile dbFile(dbPath());
                QVERIFY(dbFile.open(QIODevice::WriteOnly | QIODevice::Truncate));
                QCOMPARE(dbFile.write(backupBytes), qint64(backupBytes.size()));
                dbFile.close();
            } else {
                const QString restoredTmp = m_temp->filePath(QStringLiteral("restored.sqlite"));
                QFile::remove(restoredTmp);
                QFile tmpFile(restoredTmp);
                QVERIFY(tmpFile.open(QIODevice::WriteOnly | QIODevice::Truncate));
                QCOMPARE(tmpFile.write(backupBytes), qint64(backupBytes.size()));
                tmpFile.close();
                QVERIFY(QFile::remove(dbPath()));
                QVERIFY(QFile::rename(restoredTmp, dbPath()));
            }

            m_db = std::make_unique<Database>(QStringLiteral("worker-restore-b-%1").arg(int(overwriteInPlace)));
            QVERIFY2(m_db->open(dbPath()), qPrintable(m_db->lastError()));
            QVERIFY(retag(QStringLiteral("BranchB")));
            const CacheSignature afterRestore = signature();
            QVERIFY(afterRestore != cachedBefore.signature);
            QCOMPARE(afterRestore.contentToken.size(), 32);
            QVERIFY(afterRestore.contentToken != cachedBefore.signature.contentToken);
            if (!overwriteInPlace) {
                QVERIFY(afterRestore.databaseId != cachedBefore.signature.databaseId);
            } else {
                QCOMPARE(afterRestore.contentRevision, cachedBefore.signature.contentRevision);
            }

            WorkerThread reopened(dbPath());
            QSignalSpy decision(&reopened.observer, &WorkerObserver::cacheDecision);
            QSignalSpy loaded(&reopened.observer, &WorkerObserver::indexLoaded);
            QSignalSpy refreshed(&reopened.observer, &WorkerObserver::indexRefreshed);
            QSignalSpy finished(&reopened.observer, &WorkerObserver::cacheWriteFinished);
            QSignalSpy results(&reopened.observer, &WorkerObserver::resultsReady);
            reopened.build();
            QTRY_COMPARE(finished.count(), 1);
            QVERIFY(finished.first().first().toBool());
            QVERIFY(!decision.isEmpty());
            QVERIFY(decision.first().first().toString() != QStringLiteral("hit"));
            QVERIFY(loaded.count() + refreshed.count() >= 1);

            reopened.worker->submitQuery(1, QStringLiteral("branchb"), false);
            QTRY_COMPARE(results.count(), 1);
            QCOMPARE(results.first().at(2).toInt(), 1);
            reopened.worker->submitQuery(2, QStringLiteral("brancha"), false);
            QTRY_COMPARE(results.count(), 2);
            QCOMPARE(results.last().at(2).toInt(), 0);
        }
    }

    void sameRevisionRebuildKeepsPendingCacheWriteAlive()
    {
        QFile::remove(cachePath());
        auto gate = std::make_shared<WriterGate>();
        WorkerThread running(dbPath(), gate);
        QSignalSpy loaded(&running.observer, &WorkerObserver::indexLoaded);
        QSignalSpy finished(&running.observer, &WorkerObserver::cacheWriteFinished);

        running.build();
        QTRY_COMPARE(loaded.count(), 1);
        QVERIFY(gate->entered.tryAcquire(1, 5000));

        // Queue a second non-forced build while the database is unchanged and
        // the initial disk-cache write is still in progress.
        running.build();
        QTRY_COMPARE(loaded.count(), 2);

        gate->release.release();
        QTRY_COMPARE(finished.count(), 1);
        QVERIFY(finished.first().first().toBool());
        const auto saved = IndexCache::read(cachePath());
        QVERIFY(saved.ok);
        QCOMPARE(saved.signature, signature());
        QCOMPARE(saved.records.size(), 1);
    }

    void mpdRevisionRepairFixesInvalidStateAndRefreshesTokenOnTriggerRebuild()
    {
        // Corrupt search_mpd_state with a negative revision and a 32-character nonhex token.
        m_db.reset();
        {
            auto raw = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath()));
            QVERIFY(raw.has_value());
            QVERIFY(raw->exec(
                "UPDATE search_mpd_state SET revision=-5, revision_token='zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz' WHERE singleton=1").has_value());
        }
        m_db = std::make_unique<Database>(QStringLiteral("mpd-repair-reopen-1"));
        QVERIFY2(m_db->open(dbPath()), qPrintable(m_db->lastError()));
        const auto repaired = m_db->searchContentState(/*mpdOnly=*/true);
        QCOMPARE(repaired.revision, qint64(0));
        QCOMPARE(repaired.revisionToken.size(), 32);
        QVERIFY(repaired.revisionToken != QStringLiteral("zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"));

        // Dropping an MPD trigger must refresh the token on reopen so stale caches
        // cannot survive untracked edits.
        const QString beforeDropToken = repaired.revisionToken;
        m_db.reset();
        {
            auto raw = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath()));
            QVERIFY(raw.has_value());
            QVERIFY(raw->exec("DROP TRIGGER search_revision_mpd_content_update").has_value());
        }
        m_db = std::make_unique<Database>(QStringLiteral("mpd-repair-reopen-2"));
        QVERIFY2(m_db->open(dbPath()), qPrintable(m_db->lastError()));
        const auto refreshed = m_db->searchContentState(/*mpdOnly=*/true);
        QCOMPARE(refreshed.revision, qint64(1));
        QCOMPARE(refreshed.revisionToken.size(), 32);
        QVERIFY(refreshed.revisionToken != beforeDropToken);

        // Missing MPD trigger with revision at INT64_MAX must reset cleanly to 0
        // with a fresh token rather than overflowing to INT64_MIN.
        const QString beforeOverflowToken = refreshed.revisionToken;
        m_db.reset();
        {
            auto raw = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(dbPath()));
            QVERIFY(raw.has_value());
            QVERIFY(raw->exec(
                "UPDATE search_mpd_state SET revision=9223372036854775807 WHERE singleton=1").has_value());
            QVERIFY(raw->exec("DROP TRIGGER search_revision_mpd_content_update").has_value());
        }
        m_db = std::make_unique<Database>(QStringLiteral("mpd-repair-reopen-3"));
        QVERIFY2(m_db->open(dbPath()), qPrintable(m_db->lastError()));
        const auto resetAfterMax = m_db->searchContentState(/*mpdOnly=*/true);
        QCOMPARE(resetAfterMax.revision, qint64(0));
        QCOMPARE(resetAfterMax.revisionToken.size(), 32);
        QVERIFY(resetAfterMax.revisionToken != beforeOverflowToken);
    }

    void ratingPersistenceDuringBackgroundRefreshDoesNotClobberBuildSignature()
    {
        QFile::remove(cachePath());
        QVERIFY(seedLibrary(3200));

        // Seed an on-disk cache for revision 1.
        {
            WorkerThread primer(dbPath());
            QSignalSpy finished(&primer.observer, &WorkerObserver::cacheWriteFinished);
            primer.build();
            QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 15000);
            QVERIFY(finished.first().first().toBool());
        }

        // Advance the database revision so the next build loads the stale cache
        // immediately and launches a multi-chunk background refresh.
        QVERIFY(retag(QStringLiteral("RefreshedTitle")));
        const CacheSignature targetSig = signature();

        WorkerThread worker(dbPath());
        QSignalSpy loaded(&worker.observer, &WorkerObserver::indexLoaded);
        QSignalSpy refreshing(&worker.observer, &WorkerObserver::indexRefreshing);
        QSignalSpy refreshed(&worker.observer, &WorkerObserver::indexRefreshed);
        QSignalSpy finished(&worker.observer, &WorkerObserver::cacheWriteFinished);

        // Queue a persistent rating edit immediately on indexRefreshing, while
        // the background refresh stream is in flight.
        auto refConn = worker.worker->indexRefreshing.connectScoped([&worker, path = m_track.path] {
            worker.worker->updateTrackRating(path, 80, {}, /*persistCache=*/true);
        });

        worker.build();
        QTRY_COMPARE_WITH_TIMEOUT(loaded.count(), 1, 15000);
        QTRY_COMPARE_WITH_TIMEOUT(refreshing.count(), 1, 15000);
        QTRY_COMPARE_WITH_TIMEOUT(refreshed.count(), 1, 15000);
        QTRY_COMPARE_WITH_TIMEOUT(finished.count(), 1, 15000);
        QVERIFY(finished.first().first().toBool());

        // Give any spurious extra refresh a window to fire, then assert only one
        // refresh and one cache write occurred and disk matches targetSig.
        QTest::qWait(150);
        QCOMPARE(refreshing.count(), 1);
        QCOMPARE(refreshed.count(), 1);
        QCOMPARE(finished.count(), 1);
        const auto saved = IndexCache::read(cachePath());
        QVERIFY(saved.ok);
        QCOMPARE(saved.signature, targetSig);
    }

    void releaseIdleMemoryPreservesLiveIndexAndQueries()
    {
        QVERIFY(seedLibrary(64));
        WorkerThread worker(dbPath());
        QSignalSpy loaded(&worker.observer, &WorkerObserver::indexLoaded);
        QSignalSpy results(&worker.observer, &WorkerObserver::resultsReady);

        worker.build();
        QTRY_COMPARE_WITH_TIMEOUT(loaded.count(), 1, 15000);
        QVERIFY(loaded.first().first().toInt() >= 64);

        worker.worker->submitQuery(1, QStringLiteral("Sigur"), false);
        QTRY_COMPARE_WITH_TIMEOUT(results.count(), 1, 5000);
        const int beforeTotal = results.last().at(2).toInt();
        QVERIFY(beforeTotal > 0);

        worker.sync([&worker]() { worker.worker->releaseIdleMemory(); });

        worker.worker->submitQuery(2, QStringLiteral("Sigur"), false);
        QTRY_COMPARE_WITH_TIMEOUT(results.count(), 2, 5000);
        QCOMPARE(results.last().at(2).toInt(), beforeTotal);
    }
};

QTEST_GUILESS_MAIN(TestSearchWorker)
#include "test_search_worker.moc"
