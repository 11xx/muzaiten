#include "NativeTest.h"
#include "db/AsyncStoreWorker.h"
#include "native/ScopeGuard.h"

#include <chrono>
#include <future>
#include <vector>

class TestAsyncStoreWorker final {
public:
    NT_SUITE(TestAsyncStoreWorker)
        NT_CASE(longReadLeavesOtherLanesFree)
        NT_CASE(acceptedWritesKeepTheirOrder)
        NT_CASE(stopAnswersEveryAcceptedRead)
    NT_END_SUITE()

    void longReadLeavesOtherLanesFree();
    void acceptedWritesKeepTheirOrder();
    void stopAnswersEveryAcceptedRead();
};

namespace {
struct Stores {
    bool open(std::string &) { return true; }
};
using Worker = AsyncStoreWorker<Stores>;

std::unique_ptr<Worker> makeWorker(muzaiten::native::AliveGuard &owner, int threads,
                                   Worker::Policy policy = Worker::Policy::FencedRead)
{
    return std::make_unique<Worker>(muzaiten::native::EventLoop::requireCurrent(), owner.token(), threads,
        [] { return std::make_unique<Stores>(); }, policy);
}
}

void TestAsyncStoreWorker::longReadLeavesOtherLanesFree()
{
    muzaiten::native::AliveGuard owner;
    std::promise<void> release;
    const auto released = release.get_future().share();
    const auto worker = makeWorker(owner, 2);

    muzaiten::native::AliveGuard blocked;
    worker->submit(blocked.token(), 1, [released](Stores &) { released.wait(); }, {});

    constexpr int reads = 6;
    std::vector<muzaiten::native::AliveGuard> contexts(reads);
    int answered = 0;
    for (auto &context : contexts) {
        worker->submit(context.token(), 1, [](Stores &) {},
            [&](Async::RequestId, Async::Revision, Async::Status status, const Async::Error &) {
                if (status == Async::Status::Ok) ++answered;
            });
    }
    const auto unblock = muzaiten::native::makeScopeGuard([&] { release.set_value(); });
    NT_TRY_COMPARE_WITH_TIMEOUT(answered, reads, 2000);
}

void TestAsyncStoreWorker::acceptedWritesKeepTheirOrder()
{
    muzaiten::native::AliveGuard owner;
    const auto worker = makeWorker(owner, 1, Worker::Policy::AcceptedWrite);
    std::vector<int> ran;
    std::vector<int> expected;
    int answered = 0;
    for (int i = 0; i < 50; ++i) {
        expected.push_back(i);
        worker->submit(owner.token(), 1, [&ran, i](Stores &) { ran.push_back(i); },
            [&](Async::RequestId, Async::Revision, Async::Status, const Async::Error &) { ++answered; });
    }
    NT_TRY_COMPARE(answered, 50);
    NT_VERIFY(ran == expected);
}

void TestAsyncStoreWorker::stopAnswersEveryAcceptedRead()
{
    muzaiten::native::AliveGuard owner;
    const auto worker = makeWorker(owner, 2);
    std::vector<muzaiten::native::AliveGuard> contexts(20);
    int answered = 0;
    for (auto &context : contexts) {
        worker->submit(context.token(), 1,
            [](Stores &) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); },
            [&](Async::RequestId, Async::Revision, Async::Status status, const Async::Error &) {
                if (status == Async::Status::Ok) ++answered;
            });
    }
    bool stopped = false;
    worker->stop([&] { stopped = true; });
    NT_TRY_VERIFY(stopped);
    NT_COMPARE(answered, 20);
}

NT_MAIN(TestAsyncStoreWorker)
