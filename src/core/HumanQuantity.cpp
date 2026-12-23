#include "core/HumanQuantity.h"

#include "native/Utf8.h"

#include <array>
#include <charconv>
#include <cstdio>

namespace humanquantity {

std::string formatDuration(std::int64_t ms)
{
    if (ms <= 0) {
        return {};
    }
    const std::int64_t totalSeconds = ms / 1000;
    const std::int64_t minutes = totalSeconds / 60;
    const std::int64_t seconds = totalSeconds % 60;
    char buf[64];
    const int n = std::snprintf(buf, sizeof(buf), "%lld:%02lld",
                                static_cast<long long>(minutes),
                                static_cast<long long>(seconds));
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string{};
}

std::string formatClock(std::int64_t ms)
{
    if (ms <= 0) {
        return {};
    }
    const std::int64_t totalSeconds = ms / 1000;
    const std::int64_t hours = totalSeconds / 3600;
    const std::int64_t minutes = (totalSeconds % 3600) / 60;
    const std::int64_t seconds = totalSeconds % 60;
    char buf[64];
    int n = 0;
    if (hours > 0) {
        n = std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld",
                          static_cast<long long>(hours),
                          static_cast<long long>(minutes),
                          static_cast<long long>(seconds));
    } else {
        n = std::snprintf(buf, sizeof(buf), "%lld:%02lld",
                          static_cast<long long>(minutes),
                          static_cast<long long>(seconds));
    }
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string{};
}

std::int64_t parseDuration(std::string_view text)
{
    std::int64_t total = 0;
    const auto parts = muzaiten::native::split(text, ':', true);
    for (const std::string_view part : parts) {
        const std::string_view trimmed = muzaiten::native::trim(part);
        std::int64_t val = 0;
        if (!trimmed.empty()) {
            const auto [ptr, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), val);
            if (ec != std::errc{} || ptr != trimmed.data() + trimmed.size()) {
                val = 0;
            }
        }
        total = total * 60 + val;
    }
    return total * 1000;
}

std::string formatSize(std::int64_t bytes)
{
    if (bytes <= 0) {
        return {};
    }
    double value = static_cast<double>(bytes);
    static constexpr std::array<const char *, 4> kUnits = {"B", "KB", "MB", "GB"};
    std::size_t unit = 0;
    while (value >= 1024.0 && unit < kUnits.size() - 1) {
        value /= 1024.0;
        ++unit;
    }
    char buf[64];
    const int n = unit == 0
        ? std::snprintf(buf, sizeof(buf), "%.0f %s", value, kUnits[unit])
        : std::snprintf(buf, sizeof(buf), "%.1f %s", value, kUnits[unit]);
    return n > 0 ? std::string(buf, static_cast<std::size_t>(n)) : std::string{};
}

} // namespace humanquantity
