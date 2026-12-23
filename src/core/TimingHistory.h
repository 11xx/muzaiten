#pragma once

#include "native/Json.h"
#include "native/Signal.h"

#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The process-local history contains only timing protocol fields.
class TimingHistory final {
public:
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
    struct Binding { std::uint64_t run; std::string token; };
    struct Play {
        std::uint64_t id;
        muzaiten::native::Json rows = muzaiten::native::Json::array();
        std::vector<Binding> bindings;
    };
    mutable std::mutex m_mutex;
    muzaiten::native::Json m_startup = muzaiten::native::Json::array();
    std::deque<Play> m_plays;
    std::deque<std::pair<std::uint64_t, muzaiten::native::Json>> m_earlyGateway;
    muzaiten::native::AliveGuard m_alive;
};
