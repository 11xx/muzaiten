#include "domain/PortableReadBarrier.h"
#include "domain/RatingPublicationProof.h"

#include <QCoreApplication>
#include <QMetaObject>
#include <QThread>
#include <QTest>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <thread>

using namespace muzaiten::domain;

class PortableReadBarrierTest final : public QObject {
    Q_OBJECT

private slots:
    void multipleLanesOnSameWorkerThreadDoNotDeadlock();
    void barrierOnLaneOwningThreadDoesNotDeadlock();
    void retiringLaneWithLiveSiblingOnSameThreadDoesNotDeadlock();
    void ratingPublicationProofRestoresAbsentMtimeNanoseconds();
};

void PortableReadBarrierTest::multipleLanesOnSameWorkerThreadDoNotDeadlock()
{
    QThread worker;
    worker.start();

    const QString dbFile = QStringLiteral("/virtual/core-two-lanes.sqlite");
    std::atomic_int closeCount1{0};
    std::atomic_int closeCount2{0};
    std::unique_ptr<PortableReadLane> lane1;
    std::unique_ptr<PortableReadLane> lane2;

    // Construct both lanes on the same worker QThread.
    std::promise<void> created;
    QObject anchor;
    anchor.moveToThread(&worker);
    QMetaObject::invokeMethod(&anchor, [&] {
        lane1 = std::make_unique<PortableReadLane>(dbFile, [&] { ++closeCount1; });
        lane2 = std::make_unique<PortableReadLane>(dbFile, [&] { ++closeCount2; });
        created.set_value();
    }, Qt::QueuedConnection);
    QCOMPARE(created.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

    // Acquiring the barrier from another thread must close both lanes without deadlocking.
    std::promise<void> barrierEntered;
    std::promise<void> releaseBarrier;
    std::atomic_bool workerUnblockedDuringBarrier{false};

    std::thread importer([&] {
        PortableReadBarrier barrier(dbFile);
        barrierEntered.set_value();
        releaseBarrier.get_future().wait();
    });

    QCOMPARE(barrierEntered.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    QCOMPARE(closeCount1.load(), 1);
    QCOMPARE(closeCount2.load(), 1);

    // Worker thread must stay parked until the barrier is destroyed.
    std::promise<void> afterResume;
    auto afterResumeFuture = afterResume.get_future();
    QMetaObject::invokeMethod(&anchor, [&] {
        workerUnblockedDuringBarrier.store(true);
        afterResume.set_value();
    }, Qt::QueuedConnection);
    QCOMPARE(afterResumeFuture.wait_for(std::chrono::milliseconds(80)), std::future_status::timeout);
    QVERIFY(!workerUnblockedDuringBarrier.load());

    releaseBarrier.set_value();
    importer.join();

    QCOMPARE(afterResumeFuture.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    QVERIFY(workerUnblockedDuringBarrier.load());

    std::promise<void> destroyed;
    QMetaObject::invokeMethod(&anchor, [&] {
        lane2.reset();
        lane1.reset();
        destroyed.set_value();
    }, Qt::QueuedConnection);
    QCOMPARE(destroyed.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

    worker.quit();
    QVERIFY(worker.wait(5000));
}

void PortableReadBarrierTest::barrierOnLaneOwningThreadDoesNotDeadlock()
{
    const QString dbFile = QStringLiteral("/virtual/core-same-thread.sqlite");
    int closed1 = 0;
    int closed2 = 0;
    PortableReadLane lane1(dbFile, [&] { ++closed1; });
    PortableReadLane lane2(dbFile, [&] { ++closed2; });

    {
        PortableReadBarrier barrier(dbFile);
        QCOMPARE(closed1, 1);
        QCOMPARE(closed2, 1);
    }
}

void PortableReadBarrierTest::retiringLaneWithLiveSiblingOnSameThreadDoesNotDeadlock()
{
    QThread worker;
    worker.start();

    const QString dbFile = QStringLiteral("/virtual/core-retiring-lane.sqlite");
    std::atomic_int closeSurvivor{0};
    std::unique_ptr<PortableReadLane> retiring;
    std::unique_ptr<PortableReadLane> survivor;

    std::promise<void> created;
    QObject anchor;
    anchor.moveToThread(&worker);
    QMetaObject::invokeMethod(&anchor, [&] {
        retiring = std::make_unique<PortableReadLane>(dbFile, [] {});
        survivor = std::make_unique<PortableReadLane>(dbFile, [&] { ++closeSurvivor; });
        created.set_value();
    }, Qt::QueuedConnection);
    QCOMPARE(created.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

    // Block worker briefly so we can queue the barrier while retiring is deleted.
    std::promise<void> workerHolding;
    std::promise<void> workerRelease;
    QMetaObject::invokeMethod(&anchor, [&] {
        workerHolding.set_value();
        workerRelease.get_future().wait();
        retiring.reset();
    }, Qt::QueuedConnection);
    QCOMPARE(workerHolding.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

    std::promise<void> barrierAcquired;
    std::thread importer([&] {
        PortableReadBarrier barrier(dbFile);
        barrierAcquired.set_value();
    });

    // Give importer a moment to enqueue slots, then let worker destroy retiring lane.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    workerRelease.set_value();

    QCOMPARE(barrierAcquired.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);
    importer.join();
    QCOMPARE(closeSurvivor.load(), 1);

    std::promise<void> cleaned;
    QMetaObject::invokeMethod(&anchor, [&] {
        survivor.reset();
        cleaned.set_value();
    }, Qt::QueuedConnection);
    QCOMPARE(cleaned.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

    worker.quit();
    QVERIFY(worker.wait(5000));
}

void PortableReadBarrierTest::ratingPublicationProofRestoresAbsentMtimeNanoseconds()
{
    RatingPublicationProof proof;
    proof.sourcePath = "/music/artist/track.flac";
    proof.before = {{1024, 1700000000, std::nullopt}, 42, 99, 1700000001, 123456};
    proof.output = {{1040, 1700000002, 500}, 42, 100, 1700000002, 654321};
    proof.beforeHash = QByteArray(32, 'a');
    proof.outputHash = QByteArray(32, 'b');
    proof.attributes = QByteArray(32, 'c');
    proof.preservedHeader = QByteArray(32, 'd');
    proof.preservedTail = QByteArray(32, 'e');

    const QByteArray bytes = proof.manifest();
    const auto restored = RatingPublicationProof::restore(bytes);
    QVERIFY(restored.has_value());
    QVERIFY(!restored->before.signature.mtimeNanoseconds.has_value());
    QCOMPARE(restored->output.signature.mtimeNanoseconds, std::optional<int>(500));

    // Out-of-range nanoseconds must be rejected by restore().
    RatingPublicationProof invalid = proof;
    invalid.output.signature.mtimeNanoseconds = 1'000'000'000;
    QVERIFY(!RatingPublicationProof::restore(invalid.manifest()).has_value());
}

QTEST_MAIN(PortableReadBarrierTest)
#include "test_domain_portable_read_barrier.moc"
