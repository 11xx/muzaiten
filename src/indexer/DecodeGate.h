#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

// Decode-concurrency brake for the analysis worker pools. Measured on the
// reference NFS library: 16 concurrent full-track decodes average 4.2 s
// each (vs ~0.3 s solo), yet aggregate throughput at width 16 is still
// 2.2x that of width 2, so latency alone must NOT drive the pool narrower
// under normal contention. The gate therefore starts at the full worker
// count on every medium and only intervenes on pathological collapse
// (windowed median beyond several times the contended-but-progressing
// range: dying spindles, saturated links, tiny-file seek storms), growing
// back once the collapse passes. Workers whose ordinal is at or above
// target() park instead of claiming work; the completion thread feeds
// per-decode wall times back in.
//
// The gate also admits decoded memory under a byte budget. A track reserves
// its estimated decoded bytes before it decodes, grows the reservation while
// the decode outruns the estimate, and returns it when the permit goes out
// of scope. Admissions are granted in arrival order. A reservation larger
// than the whole budget is admitted exclusively: it waits until nothing else
// is held, then runs alone. Growth that does not fit waits for other
// permits to shrink or end; when every holder is waiting to grow, all but
// the oldest are told to yield (drop their partial decode and queue again),
// so the oldest can finish alone. The reserved total therefore never
// exceeds the larger of the budget and one track's reservation. A budget of
// zero admits everything at once.
class DecodeGate
{
public:
    enum class Growth {
        Granted,
        // Every holder was waiting to grow and this one is not the oldest:
        // release the permit, then admit again.
        Yield,
        // The stop predicate fired while waiting.
        Stopped,
    };

    struct AdmissionStats {
        std::int64_t budgetBytes = 0;
        std::int64_t peakReservedBytes = 0;
        int exclusiveAdmissions = 0;
        int yields = 0;
    };

    using StopPredicate = std::function<bool()>;

    // Reserved decoded bytes for one track. Releases on destruction.
    class Permit
    {
    public:
        Permit(Permit &&other) noexcept
            : m_gate(std::exchange(other.m_gate, nullptr))
            , m_ticket(other.m_ticket)
        {
        }

        Permit &operator=(Permit &&other) noexcept
        {
            if (this != &other) {
                release();
                m_gate = std::exchange(other.m_gate, nullptr);
                m_ticket = other.m_ticket;
            }
            return *this;
        }

        Permit(const Permit &) = delete;
        Permit &operator=(const Permit &) = delete;

        ~Permit() { release(); }

        std::int64_t bytes() const { return m_gate != nullptr ? m_gate->heldBy(m_ticket) : 0; }

        // Resizes the reservation to `bytes`. Shrinking never waits; growing
        // waits as the class comment describes.
        Growth resize(std::int64_t bytes, const StopPredicate &stopRequested)
        {
            return m_gate != nullptr ? m_gate->resize(m_ticket, bytes, stopRequested) : Growth::Stopped;
        }

        void release()
        {
            if (m_gate != nullptr) {
                std::exchange(m_gate, nullptr)->release(m_ticket);
            }
        }

    private:
        friend class DecodeGate;
        Permit(DecodeGate *gate, std::uint64_t ticket)
            : m_gate(gate)
            , m_ticket(ticket)
        {
        }

        DecodeGate *m_gate = nullptr;
        std::uint64_t m_ticket = 0;
    };

    DecodeGate(int initialTarget, int floorTarget, int capTarget, std::int64_t budgetBytes = 0)
        : m_floor(std::max(1, floorTarget))
        , m_cap(std::max(m_floor, capTarget))
        , m_target(std::clamp(initialTarget, m_floor, m_cap))
        , m_initial(m_target.load())
        , m_budget(std::max<std::int64_t>(0, budgetBytes))
    {
        m_window.reserve(kWindowSize);
    }

    int target() const { return m_target.load(std::memory_order_relaxed); }
    int initialTarget() const { return m_initial; }

    // Called from the single completion thread only. Returns true when the
    // target changed so the caller can wake parked workers.
    bool recordDecodeMs(double decodeMs)
    {
        if (decodeMs <= 0.0) {
            return false;
        }
        m_window.push_back(decodeMs);
        if (m_window.size() < kWindowSize) {
            return false;
        }
        auto mid = m_window.begin() + static_cast<std::ptrdiff_t>(m_window.size() / 2);
        std::nth_element(m_window.begin(), mid, m_window.end());
        const double p50 = *mid;
        m_window.clear();

        const int current = m_target.load(std::memory_order_relaxed);
        if (p50 > kSlowDecodeMs && current > m_floor) {
            m_target.store(current - 1, std::memory_order_relaxed);
            return true;
        }
        if (p50 < kFastDecodeMs && current < m_cap) {
            m_target.store(current + 1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    // Blocks until `bytes` may be reserved in arrival order. Returns nothing
    // once stopRequested reports true; the caller then holds nothing.
    std::optional<Permit> admit(std::int64_t bytes, const StopPredicate &stopRequested)
    {
        bytes = std::max<std::int64_t>(1, bytes);
        std::unique_lock lock(m_mutex);
        const std::uint64_t ticket = m_nextTicket++;
        m_queue.push_back(ticket);
        while (!(m_queue.front() == ticket && m_growing == 0 && fits(bytes))) {
            if (stopRequested && stopRequested()) {
                m_queue.erase(std::find(m_queue.begin(), m_queue.end(), ticket));
                m_changed.notify_all();
                return std::nullopt;
            }
            m_changed.wait_for(lock, kStopPoll);
        }
        m_queue.pop_front();
        m_holders.emplace(ticket, Holder{bytes, false});
        m_reserved += bytes;
        if (m_budget > 0 && bytes > m_budget) {
            ++m_stats.exclusiveAdmissions;
        }
        notePeak();
        m_changed.notify_all();
        return Permit(this, ticket);
    }

    std::int64_t budgetBytes() const { return m_budget; }

    std::int64_t reservedBytes() const
    {
        std::lock_guard lock(m_mutex);
        return m_reserved;
    }

    AdmissionStats admissionStats() const
    {
        std::lock_guard lock(m_mutex);
        AdmissionStats stats = m_stats;
        stats.budgetBytes = m_budget;
        return stats;
    }

private:
    struct Holder {
        std::int64_t bytes = 0;
        bool growing = false;
    };

    // An empty gate admits anything, which is what makes an over-budget
    // reservation exclusive rather than refused.
    bool fits(std::int64_t bytes) const
    {
        return m_budget == 0 || m_reserved == 0 || m_reserved + bytes <= m_budget;
    }

    void notePeak() { m_stats.peakReservedBytes = std::max(m_stats.peakReservedBytes, m_reserved); }

    std::int64_t heldBy(std::uint64_t ticket) const
    {
        std::lock_guard lock(m_mutex);
        const auto it = m_holders.find(ticket);
        return it != m_holders.end() ? it->second.bytes : 0;
    }

    Growth resize(std::uint64_t ticket, std::int64_t bytes, const StopPredicate &stopRequested)
    {
        bytes = std::max<std::int64_t>(1, bytes);
        std::unique_lock lock(m_mutex);
        Holder &holder = m_holders.at(ticket);
        if (bytes <= holder.bytes) {
            m_reserved -= holder.bytes - bytes;
            holder.bytes = bytes;
            m_changed.notify_all();
            return Growth::Granted;
        }
        holder.growing = true;
        ++m_growing;
        m_changed.notify_all();
        const auto finish = [&](Growth growth) {
            holder.growing = false;
            --m_growing;
            m_changed.notify_all();
            return growth;
        };
        while (true) {
            const std::int64_t delta = bytes - holder.bytes;
            if (m_budget == 0 || m_reserved == holder.bytes || m_reserved + delta <= m_budget) {
                m_reserved += delta;
                holder.bytes = bytes;
                notePeak();
                return finish(Growth::Granted);
            }
            if (stopRequested && stopRequested()) {
                return finish(Growth::Stopped);
            }
            // Nobody can shrink while every holder waits to grow: the oldest
            // keeps its place and the others step aside.
            if (static_cast<std::size_t>(m_growing) == m_holders.size() && m_holders.begin()->first != ticket) {
                ++m_stats.yields;
                return finish(Growth::Yield);
            }
            m_changed.wait_for(lock, kStopPoll);
        }
    }

    void release(std::uint64_t ticket)
    {
        {
            std::lock_guard lock(m_mutex);
            const auto it = m_holders.find(ticket);
            if (it == m_holders.end()) {
                return;
            }
            m_reserved -= it->second.bytes;
            m_holders.erase(it);
        }
        m_changed.notify_all();
    }

    // Contended-but-progressing decodes on the reference network mount
    // median around 4 s at full width and that width still wins on
    // throughput, so the brake only engages well beyond it. Below the grow
    // threshold the medium is clearly keeping up and the pool recovers
    // toward the cap.
    static constexpr double kSlowDecodeMs = 10000.0;
    static constexpr double kFastDecodeMs = 2000.0;
    static constexpr std::size_t kWindowSize = 8;
    // Waiters recheck the stop predicate at this interval; a stop flag set
    // from a signal handler has no condition variable to notify.
    static constexpr std::chrono::milliseconds kStopPoll{100};

    int m_floor;
    int m_cap;
    std::atomic<int> m_target;
    int m_initial;
    std::vector<double> m_window;

    std::int64_t m_budget;
    mutable std::mutex m_mutex;
    std::condition_variable m_changed;
    std::int64_t m_reserved = 0;
    int m_growing = 0;
    std::uint64_t m_nextTicket = 0;
    std::deque<std::uint64_t> m_queue;
    std::map<std::uint64_t, Holder> m_holders;
    AdmissionStats m_stats;
};
