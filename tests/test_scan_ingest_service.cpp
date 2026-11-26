#include "StoreFixtureFile.h"
#include "db/Database.h"
#include "scanner/LegacyScanStore.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanIngestService.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QScopeGuard>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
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
    QSqlDatabase fixture() const { return QSqlDatabase::database(m_fixtureName); }
    int count(const QString &where) const;
    QVector<Track> placeholders(int first, int count) const;
    QVector<Track> tagged(int first, int count) const;

    std::unique_ptr<QTemporaryDir> m_dir;
    QString m_fixtureName;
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
    m_fixtureName = QStringLiteral("ingest-fixture-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    m_fixture = std::make_unique<Database>(m_fixtureName);
    QVERIFY2(m_fixture->open(databasePath()), qPrintable(m_fixture->lastError()));
}

void ScanIngestServiceTest::cleanup()
{
    m_fixture.reset();
    m_dir.reset();
}

int ScanIngestServiceTest::count(const QString &where) const
{
    QSqlQuery query(fixture());
    if (!query.exec(QStringLiteral("SELECT COUNT(*) FROM tracks WHERE ") + where) || !query.next()) return -1;
    return query.value(0).toInt();
}

QVector<Track> ScanIngestServiceTest::placeholders(int first, int count) const
{
    const QString album = m_dir->filePath(QStringLiteral("music/Artist/Album"));
    QVector<Track> tracks;
    for (int i = first; i < first + count; ++i) {
        Track track;
        track.path = album + QStringLiteral("/%1.flac").arg(i, 6, 10, QLatin1Char('0'));
        track.parentDir = album;
        track.filename = QFileInfo(track.path).fileName();
        track.title = QStringLiteral("Placeholder title for a reasonably long row %1").arg(i);
        track.fileSize = 1000 + i;
        track.fileMtime = 1700000000;
        tracks.append(track);
    }
    return tracks;
}

QVector<Track> ScanIngestServiceTest::tagged(int first, int count) const
{
    QVector<Track> tracks = placeholders(first, count);
    for (Track &track : tracks) {
        track.artistName = QStringLiteral("Artist");
        track.albumArtistName = QStringLiteral("Artist");
        track.albumTitle = QStringLiteral("Album");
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
    root.path = m_dir->filePath(QStringLiteral("music"));
    QVERIFY(QDir().mkpath(root.path));
    QVERIFY(m_fixture->saveScanRoot(root));
    const int rootId = m_fixture->scanRoots().value(0).id;
    QVERIFY(rootId > 0);

    ScanIngestService service(StoreFixtureFile::at(databasePath()));
    auto delivery = std::make_shared<ScanDelivery>();
    const quint64 run = service.newRun();
    QStringList events;
    connect(&service, &ScanIngestService::placeholdersCommitted, this, [&](quint64 from, qsizetype rows) {
        QCOMPARE(from, run);
        events.append(QStringLiteral("placeholders %1 visible %2").arg(rows).arg(count(QStringLiteral("metadata_scanned = 0"))));
    });
    connect(&service, &ScanIngestService::tracksCommitted, this, [&](quint64, const QVector<Track> &tracks) {
        events.append(QStringLiteral("tracks %1 visible %2").arg(tracks.size()).arg(count(QStringLiteral("metadata_scanned = 1"))));
    });
    connect(&service, &ScanIngestService::missingMarked, this, [&](quint64, const QStringList &paths) {
        events.append(QStringLiteral("missing %1 visible %2").arg(paths.size()).arg(count(QStringLiteral("missing = 1"))));
    });
    connect(&service, &ScanIngestService::failed, this, [&](quint64, const QString &error) { events.append(error); });

    service.beginSession();
    QVERIFY(acquire(*delivery));
    service.submitPlaceholders(run, placeholders(0, 300), delivery);
    QVERIFY(releasedWithin(*delivery, 1, 5000));
    QVERIFY(acquire(*delivery));
    service.submitTracks(run, tagged(0, 100), delivery);
    QVERIFY(releasedWithin(*delivery, 2, 5000));
    QVERIFY(acquire(*delivery));
    service.submitMissing(run, {placeholders(299, 1).first().path, root.path + QStringLiteral("/unknown.flac")}, delivery);
    service.stampScanRoot(run, rootId, QStringLiteral("Canceled"));
    bool barrier = false;
    service.whenCommitted([&] {
        events.append(QStringLiteral("barrier stamp %1").arg(m_fixture->scanRoots().value(0).lastError));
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
    QCOMPARE(m_fixture->albumArtists().size(), 1);
}

// Claim: a write the library rejects rolls back, is reported once, closes the
// run's gate as failed, and later writes of that run are skipped and released;
// the service's connection stays usable for the next run. Rejects a failure per
// queued batch, a half-committed tag batch, and a connection left in a
// transaction.
void ScanIngestServiceTest::rejectedWriteFailsOnceAndClosesTheGate()
{
    QSqlQuery fault(fixture());
    QVERIFY(fault.exec(QStringLiteral(
        "CREATE TRIGGER fail_third BEFORE INSERT ON tracks WHEN NEW.path LIKE '%000002.flac' "
        "BEGIN SELECT RAISE(ABORT, 'injected ingest failure'); END")));

    ScanIngestService service(StoreFixtureFile::at(databasePath()));
    QStringList failures;
    QVector<quint64> committed;
    connect(&service, &ScanIngestService::failed, this, [&](quint64, const QString &error) { failures.append(error); });
    connect(&service, &ScanIngestService::tracksCommitted, this, [&](quint64 run, const QVector<Track> &) { committed.append(run); });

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

    QVERIFY(fault.exec(QStringLiteral("DROP TRIGGER fail_third")));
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
    connect(&service, &ScanIngestService::failed, this, [&](quint64, const QString &error) { failures.append(error); });
    connect(&service, &ScanIngestService::tracksCommitted, this, [&](quint64, const QVector<Track> &) { ++committed; });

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
    QVERIFY(m_fixture->setUserTrackRating(placeholders(0, 1).first().path, 80));
    QVERIFY2(m_fixture->commitTransaction(), qPrintable(m_fixture->lastError()));

    QTRY_COMPARE_WITH_TIMEOUT(committed, 1, 5000);
    QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QLatin1Char('\n'))));
    QCOMPARE(count(QStringLiteral("metadata_scanned = 1")), 5);
    const Database::TrackRatingSnapshot rating = m_fixture->trackRatingSnapshot(placeholders(0, 1).first().path);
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

    const QString readerName = QStringLiteral("ingest-reader-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    {
        QSqlDatabase reader = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), readerName);
        reader.setDatabaseName(databasePath());
        QVERIFY(reader.open());
        QSqlQuery pin(reader);
        QVERIFY(pin.exec(QStringLiteral("BEGIN")));
        QVERIFY(pin.exec(QStringLiteral("SELECT COUNT(*) FROM tracks")) && pin.next());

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

        pin.finish();
        QVERIFY(pin.exec(QStringLiteral("COMMIT")));
        QVERIFY(releasedWithin(*delivery, released + 1, 5000));
        reader.close();
    }
    QSqlDatabase::removeDatabase(readerName);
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
            const QString name = QStringLiteral("ingest-holder-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
            {
                QSqlDatabase connection = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
                connection.setDatabaseName(path);
                if (connection.open()) {
                    QSqlQuery query(connection);
                    query.exec(QStringLiteral("BEGIN IMMEDIATE"));
                    locked = true;
                    std::this_thread::sleep_for(std::chrono::milliseconds(400));
                    query.exec(QStringLiteral("COMMIT"));
                }
                connection.close();
            }
            QSqlDatabase::removeDatabase(name);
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
    QList<QStringList> missingEvents;
    int placeholderEvents = 0;
    int tagEvents = 0;
    connect(&store, &ScanStore::failed, this, [&](quint64, const QString &error) { failures.append(error); });
    connect(&store, &ScanStore::missingCommitted, this, [&](const QStringList &paths) { missingEvents.append(paths); });
    connect(&store, &ScanStore::placeholdersCommitted, this, [&](quint64, qsizetype) { ++placeholderEvents; });
    connect(&store, &ScanStore::tracksCommitted, this, [&](quint64, const QVector<Track> &) { ++tagEvents; });

    store.beginSession();

    // Seed initial tracks through the store so the ingest connection is open.
    const QVector<Track> initial = tagged(0, 3);
    const ScanStore::Run seedRun{1, ScanStore::Kind::Directory, m_dir->filePath(QStringLiteral("music")), 0, {}};
    auto seedDelivery = std::make_shared<ScanDelivery>();
    store.configurePipeline(nullptr, seedRun, seedDelivery);
    QVERIFY(acquire(*seedDelivery));
    store.submitTracks(seedRun, initial, seedDelivery);
    QVERIFY(releasedWithin(*seedDelivery, 1, 5000));
    QCOMPARE(count(QStringLiteral("metadata_scanned = 1")), 3);
    QCOMPARE(count(QStringLiteral("missing = 1")), 0);
    tagEvents = 0;

    const QStringList targetPaths{initial.at(0).path, initial.at(1).path};
    const auto drainStore = [&] {
        bool drained = false;
        store.whenCommitted([&] { drained = true; });
        QTRY_VERIFY_WITH_TIMEOUT(drained, 5000);
    };

    // 1. Missing-marking command canceled while waiting for the SQLite write lock.
    {
        const ScanStore::Run canceledRun{2, ScanStore::Kind::Directory, m_dir->filePath(QStringLiteral("music")), 0, {}};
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
        QVERIFY2(m_fixture->commitTransaction(), qPrintable(m_fixture->lastError()));
        QVERIFY(releasedWithin(*delivery, 1, 5000));
        drainStore();

        QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QLatin1Char('\n'))));
        QVERIFY(missingEvents.isEmpty());
        QCOMPARE(count(QStringLiteral("missing = 1")), 0);
    }

    // 2. Placeholder and tag batches canceled while waiting for the SQLite write lock.
    {
        const ScanStore::Run canceledPlaceholders{3, ScanStore::Kind::Directory, m_dir->filePath(QStringLiteral("music")), 0, {}};
        auto delivery = std::make_shared<ScanDelivery>();
        store.configurePipeline(nullptr, canceledPlaceholders, delivery);
        QVERIFY(m_fixture->beginImmediateTransaction());
        QVERIFY(acquire(*delivery));
        store.submitPlaceholders(canceledPlaceholders, placeholders(10, 3), delivery);
        QTest::qWait(200);
        QCOMPARE(delivery->state().released, 0);

        store.cancelRun(canceledPlaceholders.id);
        QVERIFY2(m_fixture->commitTransaction(), qPrintable(m_fixture->lastError()));
        QVERIFY(releasedWithin(*delivery, 1, 5000));
        drainStore();

        QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QLatin1Char('\n'))));
        QCOMPARE(placeholderEvents, 0);
        QCOMPARE(count(QStringLiteral("path LIKE '%000010.flac'")), 0);
    }
    {
        const ScanStore::Run canceledTags{4, ScanStore::Kind::Directory, m_dir->filePath(QStringLiteral("music")), 0, {}};
        auto delivery = std::make_shared<ScanDelivery>();
        store.configurePipeline(nullptr, canceledTags, delivery);
        QVERIFY(m_fixture->beginImmediateTransaction());
        QVERIFY(acquire(*delivery));
        store.submitTracks(canceledTags, tagged(20, 3), delivery);
        QTest::qWait(200);
        QCOMPARE(delivery->state().released, 0);

        store.cancelRun(canceledTags.id);
        QVERIFY2(m_fixture->commitTransaction(), qPrintable(m_fixture->lastError()));
        QVERIFY(releasedWithin(*delivery, 1, 5000));
        drainStore();

        QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QLatin1Char('\n'))));
        QCOMPARE(tagEvents, 0);
        QCOMPARE(count(QStringLiteral("path LIKE '%000020.flac'")), 0);
    }

    // 3. Uncanceled control waiting on the same write lock still marks missing cleanly.
    {
        const ScanStore::Run controlRun{5, ScanStore::Kind::Directory, m_dir->filePath(QStringLiteral("music")), 0, {}};
        auto delivery = std::make_shared<ScanDelivery>();
        store.configurePipeline(nullptr, controlRun, delivery);
        QVERIFY(m_fixture->beginImmediateTransaction());
        QVERIFY(acquire(*delivery));
        store.submitMissing(controlRun, targetPaths, delivery);
        QTest::qWait(200);
        QCOMPARE(delivery->state().released, 0);
        QVERIFY2(m_fixture->commitTransaction(), qPrintable(m_fixture->lastError()));
        QVERIFY(releasedWithin(*delivery, 1, 5000));
        drainStore();

        QVERIFY2(failures.isEmpty(), qPrintable(failures.join(QLatin1Char('\n'))));
        QCOMPARE(missingEvents.size(), 1);
        QStringList published = missingEvents.first();
        published.sort();
        QStringList expected = targetPaths;
        expected.sort();
        QCOMPARE(published, expected);
        QCOMPARE(count(QStringLiteral("missing = 1")), 2);
    }

    store.endSession();
    store.shutdown();
    QTRY_VERIFY_WITH_TIMEOUT(store.isStopped(), 5000);
}

QTEST_GUILESS_MAIN(ScanIngestServiceTest)
#include "test_scan_ingest_service.moc"
