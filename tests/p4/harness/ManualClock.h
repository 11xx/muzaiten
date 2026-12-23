#pragma once

#include <atomic>
#include <cstdint>
#include <functional>

namespace muzaiten::p4 {

// Deterministic monotonic and wall-clock fake for contract tests.
// Eliminates real-time sleeps for deadlines, pause thresholds, and dedup windows.
class ManualClock final {
public:
    explicit ManualClock(std::int64_t initialMonotonicMs = 1000, std::int64_t initialWallMs = 1700000000000LL)
        : m_monotonicMs(initialMonotonicMs)
        , m_wallMs(initialWallMs)
    {
    }

    std::int64_t nowMs() const noexcept { return m_monotonicMs.load(std::memory_order_acquire); }
    std::int64_t wallMs() const noexcept { return m_wallMs.load(std::memory_order_acquire); }

    void setNowMs(std::int64_t ms) noexcept { m_monotonicMs.store(ms, std::memory_order_release); }
    void setWallMs(std::int64_t ms) noexcept { m_wallMs.store(ms, std::memory_order_release); }

    void advanceMs(std::int64_t deltaMs) noexcept
    {
        m_monotonicMs.fetch_add(deltaMs, std::memory_order_acq_rel);
        m_wallMs.fetch_add(deltaMs, std::memory_order_acq_rel);
    }

    std::function<std::int64_t()> monotonicProvider() const
    {
        return [this] { return nowMs(); };
    }

    std::function<std::int64_t()> wallProvider() const
    {
        return [this] { return wallMs(); };
    }

private:
    std::atomic<std::int64_t> m_monotonicMs{0};
    std::atomic<std::int64_t> m_wallMs{0};
};

} // namespace muzaiten::p4
