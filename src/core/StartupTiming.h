#pragma once

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <unistd.h>

namespace StartupTiming {
using Clock = std::chrono::steady_clock;

// Only the desktop entry point sets the origin, before starting any worker.
inline Clock::time_point origin;
inline std::atomic<bool> enabled{false};
inline std::mutex output;
inline std::atomic<unsigned> completed{0};
enum Milestone : unsigned { FrameLoop = 1, Input = 2, Frontend = 4 };
inline void finish(Milestone part)
{
    if (enabled && (completed.fetch_or(part) | part) == (FrameLoop | Input | Frontend)) enabled = false;
}
inline int descriptor = STDERR_FILENO;

inline void print(const char *phase, Clock::duration elapsed, bool ok)
{
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
    ::dprintf(descriptor, "startup %s %lld.%03lld %d\n", phase,
        static_cast<long long>(us / 1000), static_cast<long long>(us % 1000), int(ok));
}

inline void mark(const char *phase, bool ok = true)
{
    if (!enabled) return;
    const std::lock_guard lock(output);
    print(phase, Clock::now() - origin, ok);
}
}
