#pragma once

#include "native/JsonFwd.h"
#include "native/Signal.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

// The process-local history contains only timing protocol fields.
class TimingHistory final {
public:
    TimingHistory();
    ~TimingHistory();
    TimingHistory(const TimingHistory &) = delete;
    TimingHistory &operator=(const TimingHistory &) = delete;

    static TimingHistory &instance();
    void startup(const char *phase, std::int64_t us, bool ok);
    muzaiten::native::Json timeline() const;
    void host(std::uint64_t attempt, std::int64_t us, std::string_view correlation, const char *stage, bool ok,
              const char *reason = nullptr, std::optional<std::int64_t> gapNs = {});
    void bind(std::uint64_t attempt, std::uint64_t helperRun, std::string_view token);
    void helper(std::uint64_t helperRun, const muzaiten::native::Json &row);
    muzaiten::native::Json playback(std::string correlation, bool last) const;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    muzaiten::native::Signal<> changed;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    muzaiten::native::AliveGuard m_alive;
};
