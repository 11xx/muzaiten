#include "StoreFixtureFile.h"
#include "db/Database.h"
#include "TestSqlUtilQt.h"
#include "scanner/LegacyScanStore.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanIngestService.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>

// The scan ingestion service against a real library file: its writes, their
// order and notifications, failure, a second writer on the file, the WAL brake
// and teardown. The test thread plays the window and the producer.
class ScanIngestServiceTest final : public QObject {
    Q_OBJECT

private slots:
    void init();
    void cleanup();
    void notificationsFollowTheirCommits();
    void rejectedWriteFailsOnceAndClosesTheGate();
    void secondWriterHoldingTheLockDelaysButDoesNotFailABatch();
    void walBrakeHoldsReleaseWhileAReaderPinsTheWal();
    void teardownSkipsQueuedWritesAndClosesTheirGates();
    void canceledWritesWaitingForLockRollBackWithoutPublishing();

private:
    QString databasePath() const { return m_dir->filePath(QStringLiteral("library.sqlite")); }
    muzaiten::native::SqliteDb &fixture() const { return m_fixture->sqliteDb(); }
    int count(const QString &where) const;
    std::vector<Track> placeholders(int first, int count) const;
    std::vector<Track> tagged(int first, int count) const;

    std::unique_ptr<QTemporaryDir> m_dir;
    std::string m_fixtureName;
    std::unique_ptr<Database> m_fixture;
};

namespace {

// The producer's side of the gate: claims the slot as ScanPipeline does.
bool acquire(ScanDelivery &delivery)
{
    const std::atomic_bool cancel = false;
    return delivery.acquire(cancel);
}

bool releasedWithin(const ScanDelivery &delivery, int released, int ms)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < ms) {
        if (delivery.state().released >= released) return true;
        QTest::qWait(5);
    }
    return delivery.state().released >= released;
}

} // namespace

void ScanIngestServiceTest::init()
{
    m_dir = std::make_unique<QTemporaryDir>();
    QVERIFY(m_dir->isValid());
    m_fixtureName = "ingest-fixture-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    m_fixture = std::make_unique<Database>(m_fixtureName);
    QVERIFY2(m_fixture->open(databasePath().toStdString()), m_fixture->lastError().c_str());
}

void ScanIngestServiceTest::cleanup()
{
    m_fixture.reset();
    m_dir.reset();
}

int ScanIngestServiceTest::count(const QString &where) const
{
    auto query = fixture().prepare(SqlUtil::toUtf8(QStringLiteral("SELECT COUNT(*) FROM tracks WHERE ") + where));
    if (!query) return -1;
    auto row = query->step();
    if (!row || !*row) return -1;
    return query->columnInt(0);
}

std::vector<Track> ScanIngestServiceTest::placeholders(int first, int count) const
{
    const QString album = m_dir->filePath(QStringLiteral("music/Artist/Album"));
    std::vector<Track> tracks;
    for (int i = first; i < first + count; ++i) {
        Track track;
        const QString qpath = album + QStringLiteral("/%1.flac").arg(i, 6, 10, QLatin1Char('0'));
        track.path = qpath.toStdString();
        track.parentDir = album.toStdString();
        track.filename = QFileInfo(qpath).fileName().toStdString();
        track.title = "Placeholder title for a reasonably long row " + std::to_string(i);
        track.fileSize = 1000 + i;
        track.fileMtime = 1700000000;
        tracks.push_back(std::move(track));
    }
    return tracks;
}

std::vector<Track> ScanIngestServiceTest::tagged(int first, int count) const
{
    std::vector<Track> tracks = placeholders(first, count);
    for (Track &track : tracks) {
        track.artistName = "Artist";
        track.albumArtistName = "Artist";
        track.albumTitle = "Album";
    }
    return tracks;
}

// Claim: placeholders, tag batches, missing marks and a scan root's stamp are
// committed in submission order on the service's connection, each notification
// arrives after its rows are visible to another connection, and whenCommitted
// runs after every earlier write. Rejects a notification sent before its
// commit, which would refresh views that cannot see the rows yet.
void ScanIngestServiceTest::notificationsFollowTheirCommits()
{
    ScanRoot root;
    const QString rootPathQ = m_dir->filePath(QStringLiteral("music"));
    root.path = rootPathQ.toStdString();
    QVERIFY(QDir().mkpath(rootPathQ));
    QVERIFY(m_fixture->saveScanRoot(root));
    const auto roots = m_fixture->scanRoots();
    const int rootId = roots.empty() ? 0 : roots[0].id;
    QVERIFY(rootId > 0);

    ScanIngestService service(StoreFixtureFile::at(databasePath()));
    auto delivery = std::make_shared<ScanDelivery>();
    const quint64 run = service.newRun();
    QStringList events;
    auto c1 = service.placeholdersCommitted.connectScoped([&](std::uint64_t from, std::size_t rows) {
        QCOMPARE(from, run);
        events.append(QStringLiteral("placeholders %1 visible %2").arg(rows).arg(count(QStringLiteral("metadata_scanned = 0"))));
    });
    auto c2 = service.tracksCommitted.connectScoped([&](std::uint64_t, const std::vector<Track> &tracks) {
        events.append(QStringLiteral("tracks %1 visible %2").arg(tracks.size()).arg(count(QStringLiteral("metadata_scanned = 1"))));
    });
    auto c3 = service.missingMarked.connectScoped([&](std::uint64_t, const std::vector<std::string> &paths) {
        events.append(QStringLiteral("missing %1 visible %2").arg(paths.size()).arg(count(QStringLiteral("missing = 1"))));
    });
    auto c4 = service.failed.connectScoped([&](std::uint64_t, const std::string &error) {
        events.append(QString::fromStdString(error));
    });

    service.beginSession();
    QVERIFY(acquire(*delivery));
    service.submitPlaceholders(run, placeholders(0, 300), delivery);
    QVERIFY(releasedWithin(*delivery, 1, 5000));
    QVERIFY(acquire(*delivery));
    service.submitTracks(run, tagged(0, 100), delivery);
    QVERIFY(releasedWithin(*delivery, 2, 5000));
    QVERIFY(acquire(*delivery));
    service.submitMissing(run, {placeholders(299, 1).front().path, root.path + "/unknown.flac"}, delivery);
    service.stampScanRoot(run, rootId, "Canceled");
    bool barrier = false;
    service.whenCommitted([&] {
        const auto curRoots = m_fixture->scanRoots();
        const QString errStr = curRoots.empty() ? QString() : QString::fromStdString(curRoots[0].lastError);
        events.append(QStringLiteral("barrier stamp %1").arg(errStr));
        barrier = true;
    });
    service.endSession();
    QTRY_VERIFY_WITH_TIMEOUT(barrier, 5000);

    QCOMPARE(events, (QStringList{
        QStringLiteral("placeholders 300 visible 300"),
        QStringLiteral("tracks 100 visible 100"),
        QStringLiteral("missing 1 visible 1"),
        QStringLiteral("barrier stamp Canceled"),
    }));
    QCOMPARE(delivery->state().released, 3);
    QVERIFY(!delivery->state().closed);
    QCOMPARE(m_fixture->albumArtists().size(), std::size_t{1});
}

// Claim: a write the library rejects rolls back, is reported once, closes the
// run's gate as failed, and later writes of that run are skipped and released;
// the service's connection stays usable for the next run. Rejects a failure per
// queued batch, a half-committed tag batch, and a connection left in a
// transaction.
void ScanIngestServiceTest::rejectedWriteFailsOnceAndClosesTheGate()
{
    QVERIFY(fixture().exec(
        "CREATE TRIGGER fail_third BEFORE INSERT ON tracks WHEN NEW.path LIKE '%000002.flac' "
        "BEGIN SELECT RAISE(ABORT, 'injected ingest failure'); END").has_value());

    ScanIngestService service(StoreFixtureFile::at(databasePath()));
    QStringList failures;
    QVector<quint64> committed;
    auto c1 = service.failed.connectScoped([&](std::uint64_t, const std::string &error) {
        failures.append(QString::fromStdString(error));
    });
    auto c2 = service.tracksCommitted.connectScoped([&](std::uint64_t run, const std::vector<Track> &) {
        committed.append(run);
    });

    auto delivery = std::make_shared<ScanDelivery>();
    const quint64 run = service.newRun();
    QVERIFY(acquire(*delivery));
    service.submitTracks(run, tagged(0, 5), delivery);
    // Queued before the failure is known: skipped, released, not reported.
    service.submitTracks(run, tagged(10, 5), delivery);
    service.submitPlaceholders(run, placeholders(20, 5), delivery);
    QTRY_VERIFY_WITH_TIMEOUT(delivery->state().released >= 1, 5000);
    bool drained = false;
    service.whenCommitted([&] { drained = true; });
    QTRY_VERIFY_WITH_TIMEOUT(drained, 5000);

    QCOMPARE(failures.size(), 1);
    QVERIFY2(failures.first().contains(QStringLiteral("injected ingest failure")), qPrintable(failures.first()));
    QVERIFY(delivery->state().closed);
    QVERIFY(delivery->state().failed);
    QVERIFY(committed.isEmpty());
    QCOMPARE(count(QStringLiteral("1")), 0);

    QVERIFY(fixture().exec("DROP TRIGGER fail_third").has_value());
    auto next = std::make_shared<ScanDelivery>();
    const quint64 nextRun = service.newRun();
    QVERIFY(acquire(*next));
    service.submitTracks(nextRun, tagged(0, 5), next);
    QTRY_COMPARE_WITH_TIMEOUT(committed, (QVector<quint64>{nextRun}), 5000);
    QCOMPARE(failures.size(), 1);
    QCOMPARE(count(QStringLiteral("metadata_scanned = 1")), 5);
}

// Claim: while another connection holds the library's write lock (the window
// writing a rating), a tag batch waits for it and commits afterwards, and both
// writes are kept. Rejects a batch that reads before taking the lock and then
// fails with SQLITE_BUSY when it tries to write, which would stop the scan.
void ScanIngestServiceTest::secondWriterHoldingTheLockDelaysButDoesNotFailABatch()
{
    ScanIngestService service(StoreFixtureFile::at(databasePath()));
    QStringList failures;
    int committed = 0;
    auto c1 = service.failed.connectScoped([&](std::uint64_t, const std::string &error) {
        failures.append(QString::fromStdString(error));
    });
    auto c2 = service.tracksCommitted.connectScoped([&](std::uint64_t, const std::vector<Track> &) { ++committed; });

    // Opens the service's connection and leaves a row the batch updates.
    auto delivery = std::make_shared<ScanDelivery>();
    const quint64 run = service.newRun();
    QVERIFY(acquire(*delivery));
    service.submitPlaceholders(run, placeholders(0, 5), delivery);
    QVERIFY(releasedWithin(*delivery, 1, 5000));

    QVERIFY(m_fixture->beginImmediateTransaction());
    QVERIFY(acquire(*delivery));
    service.submitTracks(run, tagged(0, 5), delivery);
    QTest::qWait(300);
    QCOMPARE(committed, 0);
    QVERIFY(failures.isEmpty());
    QVERIFY(m_fixture->setUserTrackRating(placeholders(0, 1).front().path, 80));
    QVERIFY2(m_fixture->commitTransaction(), m_fixture->lastError().c_str());

    QTRY_COMPARE_WITH_TIMEOUT(committed, 1, 5000);
    QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QLatin1Char('\n'))));
    QCOMPARE(count(QStringLiteral("metadata_scanned = 1")), 5);
    const Database::TrackRatingSnapshot rating = m_fixture->trackRatingSnapshot(placeholders(0, 1).front().path);
    QVERIFY(rating.hasUserRating);
    QCOMPARE(rating.userRating0To100, 80);
}

// Claim: once the WAL holds more than the brake that a reader keeps from being
// checkpointed, the service holds the release of each committed chunk, so the
// producer stops adding to the file, and lets it go when the reader ends.
// Rejects a WAL that keeps growing behind a long reader.
void ScanIngestServiceTest::walBrakeHoldsReleaseWhileAReaderPinsTheWal()
{
    ScanIngestService::Options options;
    options.walBrakeBytes = 256 * 1024;
    options.walBrakeRetry = std::chrono::milliseconds(20);
    ScanIngestService service(StoreFixtureFile::at(databasePath()), options);
    auto delivery = std::make_shared<ScanDelivery>();
    const quint64 run = service.newRun();
    QVERIFY(acquire(*delivery));
    service.submitPlaceholders(run, placeholders(0, 100), delivery);
    QVERIFY(releasedWithin(*delivery, 1, 5000));

    {
        auto reader = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(databasePath()));
        QVERIFY(reader.has_value());
        QVERIFY(reader->exec("BEGIN").has_value());
        {
            auto pin = reader->prepare("SELECT COUNT(*) FROM tracks");
            QVERIFY(pin.has_value());
            auto r = pin->step();
            QVERIFY(r.has_value() && *r);
        }

        int released = 1;
        bool held = false;
        for (int chunk = 1; chunk < 200 && !held; ++chunk) {
            QVERIFY(acquire(*delivery));
            service.submitPlaceholders(run, placeholders(chunk * 100, 100), delivery);
            held = !releasedWithin(*delivery, released + 1, 1000);
            if (!held) ++released;
        }
        QVERIFY2(held, "the WAL grew without the release being held");
        QVERIFY(service.walBrakeHolds() > 0);
        const qint64 heldWal = QFileInfo(databasePath() + QStringLiteral("-wal")).size();
        QTest::qWait(200);
        QCOMPARE(delivery->state().released, released);
        QCOMPARE(QFileInfo(databasePath() + QStringLiteral("-wal")).size(), heldWal);

        QVERIFY(reader->exec("COMMIT").has_value());
        QVERIFY(releasedWithin(*delivery, released + 1, 5000));
    }
}

// Claim: destroying the service skips the writes still queued, closing their
// gates, and a committed batch whose notification never reached the owner
// closes its gate instead of leaving the producer waiting for a release.
void ScanIngestServiceTest::teardownSkipsQueuedWritesAndClosesTheirGates()
{
    auto first = std::make_shared<ScanDelivery>();
    auto second = std::make_shared<ScanDelivery>();
    std::atomic_bool locked = false;
    std::thread holder;
    const auto joinHolder = qScopeGuard([&holder] {
        if (holder.joinable()) holder.join();
    });
    {
        ScanIngestService service(StoreFixtureFile::at(databasePath()));
        // Keeps the first batch waiting on the write lock while the second
        // queues behind it, until after the service has begun stopping.
        holder = std::thread([path = databasePath(), &locked] {
            if (auto connection = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path))) {
                (void)connection->exec("BEGIN IMMEDIATE");
                locked = true;
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
                (void)connection->exec("COMMIT");
            }
        });
        QTRY_VERIFY(locked.load());
        QVERIFY(acquire(*first));
        service.submitTracks(service.newRun(), tagged(0, 5), first);
        QVERIFY(acquire(*second));
        service.submitTracks(service.newRun(), tagged(10, 5), second);
        QTest::qWait(50);
        QCOMPARE(first->state().released, 0);
        // Destroyed before its event loop could deliver the first batch's
        // notification.
    }
    holder.join();
    QCOMPARE(count(QStringLiteral("metadata_scanned = 1")), 5);
    QVERIFY(first->state().closed);
    QVERIFY(!first->state().failed);
    QCOMPARE(first->state().released, 1);
    QVERIFY(second->state().closed);
    QCOMPARE(second->state().released, 1);
    QCOMPARE(count(QStringLiteral("path LIKE '%000010.flac'")), 0);
}

// Claim: a scan write that passes admission and blocks in BEGIN IMMEDIATE while
// another SQLite writer holds the lock revalidates its delivery gate after
// acquiring the lock. If the gate closed during the wait, the transaction rolls
// back without writing rows or publishing committed signals; an uncanceled
// control waiting on the same lock commits and publishes cleanly.
void ScanIngestServiceTest::canceledWritesWaitingForLockRollBackWithoutPublishing()
{
    LegacyScanStore store(StoreFixtureFile::at(databasePath()), *m_fixture, StoreFile{});
    QStringList failures;
    QList<std::vector<std::string>> missingEvents;
    int placeholderEvents = 0;
    int tagEvents = 0;
    auto c1 = store.failed.connectScoped([&](std::uint64_t, const std::string &error) {
        failures.append(QString::fromStdString(error));
    });
    auto c2 = store.missingCommitted.connectScoped([&](const std::vector<std::string> &paths) {
        missingEvents.append(paths);
    });
    auto c3 = store.placeholdersCommitted.connectScoped([&](std::uint64_t, std::size_t) { ++placeholderEvents; });
    auto c4 = store.tracksCommitted.connectScoped([&](std::uint64_t, const std::vector<Track> &) { ++tagEvents; });

    store.beginSession();

    const std::string musicDirStd = m_dir->filePath(QStringLiteral("music")).toStdString();
    // Seed initial tracks through the store so the ingest connection is open.
    const std::vector<Track> initial = tagged(0, 3);
    const ScanStore::Run seedRun{1, ScanStore::Kind::Directory, musicDirStd, 0, {}};
    auto seedDelivery = std::make_shared<ScanDelivery>();
    store.configurePipeline(nullptr, seedRun, seedDelivery);
    QVERIFY(acquire(*seedDelivery));
    store.submitTracks(seedRun, initial, seedDelivery);
    QVERIFY(releasedWithin(*seedDelivery, 1, 5000));
    QCOMPARE(count(QStringLiteral("metadata_scanned = 1")), 3);
    QCOMPARE(count(QStringLiteral("missing = 1")), 0);
    tagEvents = 0;

    const std::vector<std::string> targetPaths{initial.at(0).path, initial.at(1).path};
    const auto drainStore = [&] {
        bool drained = false;
        store.whenCommitted([&] { drained = true; });
        QTRY_VERIFY_WITH_TIMEOUT(drained, 5000);
    };

    // 1. Missing-marking command canceled while waiting for the SQLite write lock.
    {
        const ScanStore::Run canceledRun{2, ScanStore::Kind::Directory, musicDirStd, 0, {}};
        auto delivery = std::make_shared<ScanDelivery>();
        store.configurePipeline(nullptr, canceledRun, delivery);
        QVERIFY(m_fixture->beginImmediateTransaction());
        QVERIFY(acquire(*delivery));
        store.submitMissing(canceledRun, targetPaths, delivery);
        QTest::qWait(200);
        QCOMPARE(delivery->state().released, 0);
        QVERIFY(missingEvents.isEmpty());

        store.cancelRun(canceledRun.id);
        QVERIFY(delivery->state().closed);
        QVERIFY2(m_fixture->commitTransaction(), m_fixture->lastError().c_str());
        QVERIFY(releasedWithin(*delivery, 1, 5000));
        drainStore();

        QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QLatin1Char('\n'))));
        QVERIFY(missingEvents.isEmpty());
        QCOMPARE(count(QStringLiteral("missing = 1")), 0);
    }

    // 2. Placeholder and tag batches canceled while waiting for the SQLite write lock.
    {
        const ScanStore::Run canceledPlaceholders{3, ScanStore::Kind::Directory, musicDirStd, 0, {}};
        auto delivery = std::make_shared<ScanDelivery>();
        store.configurePipeline(nullptr, canceledPlaceholders, delivery);
        QVERIFY(m_fixture->beginImmediateTransaction());
        QVERIFY(acquire(*delivery));
        store.submitPlaceholders(canceledPlaceholders, placeholders(10, 3), delivery);
        QTest::qWait(200);
        QCOMPARE(delivery->state().released, 0);

        store.cancelRun(canceledPlaceholders.id);
        QVERIFY2(m_fixture->commitTransaction(), m_fixture->lastError().c_str());
        QVERIFY(releasedWithin(*delivery, 1, 5000));
        drainStore();

        QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QLatin1Char('\n'))));
        QCOMPARE(placeholderEvents, 0);
        QCOMPARE(count(QStringLiteral("path LIKE '%000010.flac'")), 0);
    }
    {
        const ScanStore::Run canceledTags{4, ScanStore::Kind::Directory, musicDirStd, 0, {}};
        auto delivery = std::make_shared<ScanDelivery>();
        store.configurePipeline(nullptr, canceledTags, delivery);
        QVERIFY(m_fixture->beginImmediateTransaction());
        QVERIFY(acquire(*delivery));
        store.submitTracks(canceledTags, tagged(20, 3), delivery);
        QTest::qWait(200);
        QCOMPARE(delivery->state().released, 0);

        store.cancelRun(canceledTags.id);
        QVERIFY2(m_fixture->commitTransaction(), m_fixture->lastError().c_str());
        QVERIFY(releasedWithin(*delivery, 1, 5000));
        drainStore();

        QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QLatin1Char('\n'))));
        QCOMPARE(tagEvents, 0);
        QCOMPARE(count(QStringLiteral("path LIKE '%000020.flac'")), 0);
    }

    // 3. Uncanceled control waiting on the same write lock still marks missing cleanly.
    {
        const ScanStore::Run controlRun{5, ScanStore::Kind::Directory, musicDirStd, 0, {}};
        auto delivery = std::make_shared<ScanDelivery>();
        store.configurePipeline(nullptr, controlRun, delivery);
        QVERIFY(m_fixture->beginImmediateTransaction());
        QVERIFY(acquire(*delivery));
        store.submitMissing(controlRun, targetPaths, delivery);
        QTest::qWait(200);
        QCOMPARE(delivery->state().released, 0);
        QVERIFY2(m_fixture->commitTransaction(), m_fixture->lastError().c_str());
        QVERIFY(releasedWithin(*delivery, 1, 5000));
        drainStore();

        QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QLatin1Char('\n'))));
        QCOMPARE(missingEvents.size(), 1);
        std::vector<std::string> published = missingEvents.first();
        std::sort(published.begin(), published.end());
        std::vector<std::string> expected = targetPaths;
        std::sort(expected.begin(), expected.end());
        QCOMPARE(published, expected);
        QCOMPARE(count(QStringLiteral("missing = 1")), 2);
    }

    store.endSession();
    store.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(store.isStopped(), 5000);
}

QTEST_GUILESS_MAIN(ScanIngestServiceTest)
#include "test_scan_ingest_service.moc"
