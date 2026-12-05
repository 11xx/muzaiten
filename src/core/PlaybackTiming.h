#pragma once

#include "core/TimingHistory.h"
#include <QByteArray>
#include <QtGlobal>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <unistd.h>
#include <time.h>

namespace PlaybackTiming {

inline bool collecting = false; // Set at desktop entry before any worker starts.
inline int descriptor = STDERR_FILENO;

inline bool enabled()
{
    static const bool on = qgetenv("MUZAITEN_PLAYBACK_TIMING") == "1";
    return on;
}

inline void record(quint64 attempt, const QByteArray &correlation, const char *stage, bool ok, const char *reason = nullptr, std::optional<qint64> gapNs = {})
{
    static std::mutex output;
    const std::lock_guard lock(output);
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return;
    const auto us = static_cast<qint64>(now.tv_sec) * 1000000 + now.tv_nsec / 1000;
    if (collecting) TimingHistory::instance().host(attempt, us, correlation, stage, ok, reason, gapNs);
    if (!enabled()) return;
    ::dprintf(descriptor, "playback %lld.%03lld host %s %s %d\n",
              static_cast<long long>(us / 1000), static_cast<long long>(us % 1000),
              correlation.constData(), stage, int(ok));
}

inline QByteArray attemptToken(quint64 id)
{
    return "attempt-" + QByteArray::number(id);
}

inline void mark(quint64 attempt, const char *stage, bool ok = true, const char *reason = nullptr)
{
    if (attempt) record(attempt, attemptToken(attempt), stage, ok, reason);
}

inline quint64 request(bool ok = true)
{
    if (!collecting && !enabled()) return 0;
    static std::atomic<quint64> sequence{0};
    const auto attempt = ++sequence;
    mark(attempt, "play-request", ok);
    return attempt;
}

}
