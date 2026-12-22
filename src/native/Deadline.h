#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>

namespace muzaiten::native {

// Monotonic deadline backed by std::chrono::steady_clock.
// Default-constructed Deadline is already expired (matching QDeadlineTimer()).
class Deadline {
public:
    using Clock = std::chrono::steady_clock;

    constexpr Deadline() noexcept = default;

    explicit Deadline(int64_t msecs) noexcept
    {
        if (msecs < 0) {
            forever_ = true;
            expired_ = false;
        } else if (msecs == 0) {
            forever_ = false;
            expired_ = true;
            deadline_ = Clock::now();
        } else {
            forever_ = false;
            expired_ = false;
            deadline_ = Clock::now() + std::chrono::milliseconds(msecs);
        }
    }

    explicit Deadline(std::chrono::milliseconds dur) noexcept
        : Deadline(dur.count())
    {
    }

#pragma push_macro("forever")
#undef forever
    [[nodiscard]] static constexpr Deadline forever() noexcept
    {
        Deadline d;
        d.forever_ = true;
        d.expired_ = false;
        return d;
    }
#pragma pop_macro("forever")

    [[nodiscard]] static constexpr Deadline neverExpires() noexcept
    {
        Deadline d;
        d.forever_ = true;
        d.expired_ = false;
        return d;
    }

    [[nodiscard]] static Deadline fromNow(std::chrono::milliseconds dur) noexcept
    {
        return Deadline(dur);
    }

    [[nodiscard]] bool isForever() const noexcept { return forever_; }

    [[nodiscard]] bool hasExpired() const noexcept
    {
        if (forever_) {
            return false;
        }
        if (expired_) {
            return true;
        }
        return Clock::now() >= deadline_;
    }

    // Remaining time in milliseconds: -1 when forever, 0 when expired,
    // or a positive millisecond count otherwise.
    [[nodiscard]] int64_t remainingTimeMs() const noexcept
    {
        if (forever_) {
            return -1;
        }
        if (expired_) {
            return 0;
        }
        const auto now = Clock::now();
        if (now >= deadline_) {
            return 0;
        }
        const auto diffNs = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline_ - now).count();
        return (diffNs + 999'999) / 1'000'000;
    }

    [[nodiscard]] std::chrono::milliseconds remainingTime() const noexcept
    {
        const int64_t ms = remainingTimeMs();
        return std::chrono::milliseconds(ms < 0 ? std::numeric_limits<int64_t>::max() : ms);
    }

    [[nodiscard]] bool operator<(const Deadline &other) const noexcept
    {
        if (forever_ != other.forever_) {
            return !forever_;
        }
        if (forever_) {
            return false;
        }
        if (expired_ != other.expired_) {
            return expired_;
        }
        if (expired_) {
            return false;
        }
        return deadline_ < other.deadline_;
    }

private:
    bool forever_ = false;
    bool expired_ = true;
    Clock::time_point deadline_{};
};

// Monotonic elapsed timer backed by std::chrono::steady_clock.
class ElapsedTimer {
public:
    using Clock = std::chrono::steady_clock;

    constexpr ElapsedTimer() noexcept = default;

    void start() noexcept
    {
        started_ = Clock::now();
        valid_ = true;
    }

    int64_t restart() noexcept
    {
        const auto now = Clock::now();
        const int64_t elapsed = valid_
            ? std::chrono::duration_cast<std::chrono::milliseconds>(now - started_).count()
            : 0;
        started_ = now;
        valid_ = true;
        return elapsed;
    }

    void invalidate() noexcept
    {
        valid_ = false;
    }

    [[nodiscard]] bool isValid() const noexcept { return valid_; }

    [[nodiscard]] int64_t elapsedMs() const noexcept
    {
        if (!valid_) {
            return 0;
        }
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started_).count();
    }

    [[nodiscard]] int64_t nsecsElapsed() const noexcept
    {
        if (!valid_) {
            return 0;
        }
        return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started_).count();
    }

    [[nodiscard]] bool hasExpired(int64_t timeoutMs) const noexcept
    {
        if (!valid_) {
            return false;
        }
        return elapsedMs() >= timeoutMs;
    }

private:
    Clock::time_point started_{};
    bool valid_ = false;
};

} // namespace muzaiten::native
