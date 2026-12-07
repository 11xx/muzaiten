#pragma once

#include <QtTypes>

#include <atomic>
#include <functional>

namespace muzaiten::p4 {

// Deterministic monotonic and wall-clock fake for contract tests.
// Eliminates real-time sleeps for deadlines, pause thresholds, and dedup windows.
class ManualClock final {
public:
    explicit ManualClock(qint64 initialMonotonicMs = 1000, qint64 initialWallMs = 1700000000000LL)
        : m_monotonicMs(initialMonotonicMs)
        , m_wallMs(initialWallMs)
    {
    }

    qint64 nowMs() const noexcept { return m_monotonicMs.load(std::memory_order_acquire); }
    qint64 wallMs() const noexcept { return m_wallMs.load(std::memory_order_acquire); }

    void setNowMs(qint64 ms) noexcept { m_monotonicMs.store(ms, std::memory_order_release); }
    void setWallMs(qint64 ms) noexcept { m_wallMs.store(ms, std::memory_order_release); }

    void advanceMs(qint64 deltaMs) noexcept
    {
        m_monotonicMs.fetch_add(deltaMs, std::memory_order_acq_rel);
        m_wallMs.fetch_add(deltaMs, std::memory_order_acq_rel);
    }

    std::function<qint64()> monotonicProvider() const
    {
        return [this] { return nowMs(); };
    }

    std::function<qint64()> wallProvider() const
    {
        return [this] { return wallMs(); };
    }

private:
    std::atomic<qint64> m_monotonicMs{0};
    std::atomic<qint64> m_wallMs{0};
};

} // namespace muzaiten::p4
