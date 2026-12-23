#include "NativeTest.h"
#include "domain/PortableReadBarrier.h"
#include "domain/RatingPublicationProof.h"
#include "native/EventLoop.h"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>

using namespace muzaiten::domain;

namespace {

// Owns a dedicated worker thread running a native EventLoop.
class WorkerLoopThread final {
public:
    WorkerLoopThread()
    {
        std::promise<muzaiten::native::EventLoop *> ready;
        auto future = ready.get_future();
        thread_ = std::thread([&ready] {
            muzaiten::native::EventLoop loop;
            muzaiten::native::EventLoopScope scope(&loop);
            ready.set_value(&loop);
            loop.run();
        });
        loop_ = future.get();
    }

    ~WorkerLoopThread()
    {
        stop();
    }

    WorkerLoopThread(const WorkerLoopThread &) = delete;
    WorkerLoopThread &operator=(const WorkerLoopThread &) = delete;

    muzaiten::native::EventLoop &loop() noexcept { return *loop_; }

    void stop()
    {
        if (thread_.joinable()) {
            loop_->quit();
            thread_.join();
        }
    }

private:
    std::thread thread_;
    muzaiten::native::EventLoop *loop_ = nullptr;
};

} // namespace

class PortableReadBarrierTest final {
public:
    NT_SUITE(PortableReadBarrierTest)
        NT_CASE(multipleLanesOnSameWorkerThreadDoNotDeadlock)
        NT_CASE(barrierOnLaneOwningThreadDoesNotDeadlock)
        NT_CASE(retiringLaneWithLiveSiblingOnSameThreadDoesNotDeadlock)
        NT_CASE(ratingPublicationProofRestoresAbsentMtimeNanoseconds)
    NT_END_SUITE()

    void multipleLanesOnSameWorkerThreadDoNotDeadlock()
    {
        WorkerLoopThread worker;

        const std::string dbFile = "/virtual/core-two-lanes.sqlite";
        std::atomic_int closeCount1{0};
        std::atomic_int closeCount2{0};
        std::unique_ptr<PortableReadLane> lane1;
        std::unique_ptr<PortableReadLane> lane2;

        // Construct both lanes on the same worker thread.
        std::promise<void> created;
        worker.loop().post([&] {
            lane1 = std::make_unique<PortableReadLane>(dbFile, [&] { ++closeCount1; });
            lane2 = std::make_unique<PortableReadLane>(dbFile, [&] { ++closeCount2; });
            created.set_value();
        });
        NT_COMPARE(created.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

        // Acquiring the barrier from another thread must close both lanes without deadlocking.
        std::promise<void> barrierEntered;
        std::promise<void> releaseBarrier;
        std::atomic_bool workerUnblockedDuringBarrier{false};

        std::thread importer([&] {
            PortableReadBarrier barrier(dbFile);
            barrierEntered.set_value();
            releaseBarrier.get_future().wait();
        });

        NT_COMPARE(barrierEntered.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);
        NT_COMPARE(closeCount1.load(), 1);
        NT_COMPARE(closeCount2.load(), 1);

        // Worker thread must stay parked until the barrier is destroyed.
        std::promise<void> afterResume;
        auto afterResumeFuture = afterResume.get_future();
        worker.loop().post([&] {
            workerUnblockedDuringBarrier.store(true);
            afterResume.set_value();
        });
        NT_COMPARE(afterResumeFuture.wait_for(std::chrono::milliseconds(80)), std::future_status::timeout);
        NT_VERIFY(!workerUnblockedDuringBarrier.load());

        releaseBarrier.set_value();
        importer.join();

        NT_COMPARE(afterResumeFuture.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        NT_VERIFY(workerUnblockedDuringBarrier.load());

        std::promise<void> destroyed;
        worker.loop().post([&] {
            lane2.reset();
            lane1.reset();
            destroyed.set_value();
        });
        NT_COMPARE(destroyed.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

        worker.stop();
    }

    void barrierOnLaneOwningThreadDoesNotDeadlock()
    {
        const std::string dbFile = "/virtual/core-same-thread.sqlite";
        int closed1 = 0;
        int closed2 = 0;
        PortableReadLane lane1(dbFile, [&] { ++closed1; });
        PortableReadLane lane2(dbFile, [&] { ++closed2; });

        {
            PortableReadBarrier barrier(dbFile);
            NT_COMPARE(closed1, 1);
            NT_COMPARE(closed2, 1);
        }
    }

    void retiringLaneWithLiveSiblingOnSameThreadDoesNotDeadlock()
    {
        WorkerLoopThread worker;

        const std::string dbFile = "/virtual/core-retiring-lane.sqlite";
        std::atomic_int closeSurvivor{0};
        std::unique_ptr<PortableReadLane> retiring;
        std::unique_ptr<PortableReadLane> survivor;

        std::promise<void> created;
        worker.loop().post([&] {
            retiring = std::make_unique<PortableReadLane>(dbFile, [] {});
            survivor = std::make_unique<PortableReadLane>(dbFile, [&] { ++closeSurvivor; });
            created.set_value();
        });
        NT_COMPARE(created.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

        // Block worker briefly so we can queue the barrier while retiring is deleted.
        std::promise<void> workerHolding;
        std::promise<void> workerRelease;
        worker.loop().post([&] {
            workerHolding.set_value();
            workerRelease.get_future().wait();
            retiring.reset();
        });
        NT_COMPARE(workerHolding.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

        std::promise<void> barrierAcquired;
        std::thread importer([&] {
            PortableReadBarrier barrier(dbFile);
            barrierAcquired.set_value();
        });

        // Give importer a moment to enqueue slots, then let worker destroy retiring lane.
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        workerRelease.set_value();

        NT_COMPARE(barrierAcquired.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);
        importer.join();
        NT_COMPARE(closeSurvivor.load(), 1);

        std::promise<void> cleaned;
        worker.loop().post([&] {
            survivor.reset();
            cleaned.set_value();
        });
        NT_COMPARE(cleaned.get_future().wait_for(std::chrono::seconds(5)), std::future_status::ready);

        worker.stop();
    }

    void ratingPublicationProofRestoresAbsentMtimeNanoseconds()
    {
        RatingPublicationProof proof;
        proof.sourcePath = "/music/artist/track.flac";
        proof.before = {{1024, 1700000000, std::nullopt}, 42, 99, 1700000001, 123456};
        proof.output = {{1040, 1700000002, 500}, 42, 100, 1700000002, 654321};
        proof.beforeHash = std::string(32, 'a');
        proof.outputHash = std::string(32, 'b');
        proof.attributes = std::string(32, 'c');
        proof.preservedHeader = std::string(32, 'd');
        proof.preservedTail = std::string(32, 'e');

        const std::string bytes = proof.manifest();
        const auto restored = RatingPublicationProof::restore(bytes);
        NT_VERIFY(restored.has_value());
        NT_VERIFY(!restored->before.signature.mtimeNanoseconds.has_value());
        NT_COMPARE(restored->output.signature.mtimeNanoseconds, std::optional<int>(500));

        // Out-of-range nanoseconds must be rejected by restore().
        RatingPublicationProof invalid = proof;
        invalid.output.signature.mtimeNanoseconds = 1'000'000'000;
        NT_VERIFY(!RatingPublicationProof::restore(invalid.manifest()).has_value());
    }
};

NT_MAIN(PortableReadBarrierTest)
