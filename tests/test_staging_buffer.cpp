#include "NativeTest.h"
#include "indexer/StagingBuffer.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <thread>

class TestStagingBuffer final {
public:
    NT_SUITE(TestStagingBuffer)
        NT_CASE(budgetHoldsThirdFileUntilRelease)
        NT_CASE(grantsInTicketOrder)
        NT_CASE(oversizeFilePassesAlone)
        NT_CASE(closeWakesWaiters)
        NT_CASE(parsesByteSizes)
    NT_END_SUITE()

    void budgetHoldsThirdFileUntilRelease();
    void grantsInTicketOrder();
    void oversizeFilePassesAlone();
    void closeWakesWaiters();
    void parsesByteSizes();
};

namespace {

// A reader blocked in acquire(), observable from the test thread. The
// destructor closes the buffer so a broken buffer fails the test instead of
// hanging it: an acquire() that ignores close() leaves the thread joinable
// and std::thread's destructor terminates the process.
class Waiter final {
public:
    Waiter(StagingBuffer &buffer, std::size_t ticket, std::int64_t bytes)
        : m_buffer(buffer)
        , m_thread([this, ticket, bytes]() {
            m_granted = m_buffer.acquire(ticket, bytes);
            m_finished = true;
        })
    {
    }

    ~Waiter()
    {
        m_buffer.close();
        m_thread.join();
    }

    bool finished() const { return m_finished.load(); }
    bool granted() const { return m_granted.load(); }

    // A waiter that must stay blocked has no event to wait for; give it a
    // real chance to misbehave before asserting that it did not.
    bool stillBlockedAfterGrace() const
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        return !finished();
    }

private:
    StagingBuffer &m_buffer;
    std::atomic_bool m_finished = false;
    std::atomic_bool m_granted = false;
    std::thread m_thread;
};

} // namespace

void TestStagingBuffer::budgetHoldsThirdFileUntilRelease()
{
    StagingBuffer buffer(100);
    NT_VERIFY(buffer.acquire(0, 40));
    NT_VERIFY(buffer.acquire(1, 40));
    NT_COMPARE(buffer.staged(), std::int64_t{80});

    Waiter third(buffer, 2, 40);
    NT_VERIFY(third.stillBlockedAfterGrace());
    NT_COMPARE(buffer.staged(), std::int64_t{80});

    buffer.release(40);
    NT_TRY_VERIFY_WITH_TIMEOUT(third.finished(), 5000);
    NT_VERIFY(third.granted());
    NT_COMPARE(buffer.staged(), std::int64_t{80});
}

void TestStagingBuffer::grantsInTicketOrder()
{
    StagingBuffer buffer(100);
    // Ticket 1 fits trivially yet must wait for ticket 0's turn.
    Waiter second(buffer, 1, 10);
    NT_VERIFY(second.stillBlockedAfterGrace());
    NT_COMPARE(buffer.staged(), std::int64_t{0});

    NT_VERIFY(buffer.acquire(0, 10));
    NT_TRY_VERIFY_WITH_TIMEOUT(second.finished(), 5000);
    NT_VERIFY(second.granted());
    NT_COMPARE(buffer.staged(), std::int64_t{20});

    // A zero-byte acquire takes its turn so later tickets are not stranded.
    NT_VERIFY(buffer.acquire(2, 0));
    NT_VERIFY(buffer.acquire(3, 5));
    NT_COMPARE(buffer.staged(), std::int64_t{25});
}

void TestStagingBuffer::oversizeFilePassesAlone()
{
    StagingBuffer buffer(100);
    NT_VERIFY(buffer.acquire(0, 250));
    NT_COMPARE(buffer.staged(), std::int64_t{250});

    Waiter next(buffer, 1, 1);
    NT_VERIFY(next.stillBlockedAfterGrace());

    buffer.release(250);
    NT_TRY_VERIFY_WITH_TIMEOUT(next.finished(), 5000);
    NT_VERIFY(next.granted());
    NT_COMPARE(buffer.staged(), std::int64_t{1});
}

void TestStagingBuffer::closeWakesWaiters()
{
    StagingBuffer buffer(10);
    NT_VERIFY(buffer.acquire(0, 10));
    Waiter blocked(buffer, 1, 10);
    NT_VERIFY(blocked.stillBlockedAfterGrace());

    buffer.close();
    NT_TRY_VERIFY_WITH_TIMEOUT(blocked.finished(), 5000);
    NT_VERIFY(!blocked.granted());
    NT_COMPARE(buffer.staged(), std::int64_t{10});
    NT_VERIFY(!buffer.acquire(2, 0));
}

void TestStagingBuffer::parsesByteSizes()
{
    NT_COMPARE(parseByteSize("0"), std::optional<std::int64_t>(0));
    NT_COMPARE(parseByteSize("4096"), std::optional<std::int64_t>(4096));
    NT_COMPARE(parseByteSize("12k"), std::optional<std::int64_t>(12 * 1024));
    NT_COMPARE(parseByteSize("256M"), std::optional<std::int64_t>(std::int64_t{256} << 20));
    NT_COMPARE(parseByteSize(" 2GB "), std::optional<std::int64_t>(std::int64_t{2} << 30));
    NT_COMPARE(parseByteSize("1gb"), std::optional<std::int64_t>(std::int64_t{1} << 30));
    NT_VERIFY(!parseByteSize("").has_value());
    NT_VERIFY(!parseByteSize("M").has_value());
    NT_VERIFY(!parseByteSize("-5").has_value());
    NT_VERIFY(!parseByteSize("1.5G").has_value());
    NT_VERIFY(!parseByteSize("10T").has_value());
    NT_VERIFY(!parseByteSize("99999999999999999999G").has_value());
}

NT_MAIN(TestStagingBuffer)
