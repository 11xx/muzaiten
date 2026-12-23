#pragma once

#include "core/TimingHistory.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <time.h>
#include <unistd.h>

namespace PlaybackTiming {

inline bool collecting = false; // Set at desktop entry before any worker starts.
inline int descriptor = STDERR_FILENO;

inline bool enabled()
{
    static const bool on = [] {
        const char *env = std::getenv("MUZAITEN_PLAYBACK_TIMING");
        return env != nullptr && std::strcmp(env, "1") == 0;
    }();
    return on;
}

inline void record(std::uint64_t attempt, std::string_view correlation, const char *stage, bool ok,
                   const char *reason = nullptr, std::optional<std::int64_t> gapNs = {})
{
    static std::mutex output;
    const std::lock_guard lock(output);
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return;
    const auto us = static_cast<std::int64_t>(now.tv_sec) * 1000000 + now.tv_nsec / 1000;
    if (collecting) TimingHistory::instance().host(attempt, us, correlation, stage, ok, reason, gapNs);
    if (!enabled()) return;
    ::dprintf(descriptor, "playback %lld.%03lld host %.*s %s %d\n",
              static_cast<long long>(us / 1000), static_cast<long long>(us % 1000),
              static_cast<int>(correlation.size()), correlation.data(), stage, int(ok));
}

inline std::string attemptToken(std::uint64_t id)
{
    return "attempt-" + std::to_string(id);
}

inline void mark(std::uint64_t attempt, const char *stage, bool ok = true, const char *reason = nullptr)
{
    if (attempt) record(attempt, attemptToken(attempt), stage, ok, reason);
}

inline std::uint64_t request(bool ok = true)
{
    if (!collecting && !enabled()) return 0;
    static std::atomic<std::uint64_t> sequence{0};
    const auto attempt = ++sequence;
    mark(attempt, "play-request", ok);
    return attempt;
}

}
