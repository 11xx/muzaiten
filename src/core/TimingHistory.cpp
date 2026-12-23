#include "core/TimingHistory.h"
#include "core/PlaybackTiming.h"
#include "core/SecretRedactor.h"
#include "native/Json.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

using muzaiten::native::Json;

struct TimingHistory::Impl {
    struct Binding { std::uint64_t run; std::string token; };
    struct Play {
        std::uint64_t id;
        Json rows = Json::array();
        std::vector<Binding> bindings;
    };
    mutable std::mutex mutex;
    Json startup = Json::array();
    std::deque<Play> plays;
    std::deque<std::pair<std::uint64_t, Json>> earlyGateway;
};

TimingHistory::TimingHistory() : m_impl(std::make_unique<Impl>()) {}
TimingHistory::~TimingHistory() = default;

TimingHistory &TimingHistory::instance()
{
    static TimingHistory history;
    return history;
}

void TimingHistory::startup(const char *phase, std::int64_t us, bool ok)
{
    {
        const std::lock_guard lock(m_impl->mutex);
        if (m_impl->startup.size() >= 256) return;
        m_impl->startup.push_back(Json{
            {"phase", phase ? std::string(phase) : std::string{}},
            {"ms", static_cast<double>(us) / 1000.0},
            {"ok", ok},
        });
    }
    changed.fire();
}

Json TimingHistory::timeline() const
{
    const std::lock_guard lock(m_impl->mutex);
    return m_impl->startup;
}

void TimingHistory::host(std::uint64_t attempt, std::int64_t us, std::string_view correlation,
                         const char *stage, bool ok, const char *reason, std::optional<std::int64_t> gapNs)
{
    {
        const std::lock_guard lock(m_impl->mutex);
        if (stage && std::strcmp(stage, "play-request") == 0) {
            if (m_impl->plays.size() == 16) m_impl->plays.pop_front();
            m_impl->plays.push_back({attempt, Json::array(), {}});
        }
        const auto play = std::ranges::find(m_impl->plays, attempt, &Impl::Play::id);
        if (play == m_impl->plays.end()) return;
        // Reserve host milestones even if a helper emits a burst of diagnostics.
        if (play->rows.size() >= 256) return;
        Json row{
            {"ms", static_cast<double>(us) / 1000.0},
            {"process", "host"},
            {"correlation", std::string(correlation)},
            {"stage", stage ? std::string(stage) : std::string{}},
            {"ok", ok},
        };
        if (reason) row["reason"] = muzaiten::SecretRedactor::global().redactString(std::string(reason));
        if (gapNs) row["gap_ns"] = *gapNs;
        play->rows.push_back(std::move(row));
    }
    changed.fire();
}

void TimingHistory::bind(std::uint64_t attempt, std::uint64_t helperRun, std::string_view token)
{
    {
        const std::lock_guard lock(m_impl->mutex);
        const auto play = std::ranges::find(m_impl->plays, attempt, &Impl::Play::id);
        if (play == m_impl->plays.end() || play->bindings.size() >= 32) return;
        std::string tokenStr(token);
        play->bindings.push_back({helperRun, tokenStr});
        std::erase_if(m_impl->earlyGateway, [&](const auto &pending) {
            if (pending.first != helperRun || muzaiten::native::getString(pending.second, "correlation") != tokenStr)
                return false;
            if (play->rows.size() < 192) play->rows.push_back(pending.second);
            return true;
        });
    }
    changed.fire();
}

void TimingHistory::helper(std::uint64_t helperRun, const Json &row)
{
    const Json sanitized = muzaiten::SecretRedactor::global().redactJson(row);
    const std::string token = muzaiten::native::getString(sanitized, "correlation");
    {
        const std::lock_guard lock(m_impl->mutex);
        const auto play = std::find_if(m_impl->plays.rbegin(), m_impl->plays.rend(), [&](const Impl::Play &p) {
            return std::ranges::any_of(p.bindings, [&](const Impl::Binding &b) {
                return b.run == helperRun && b.token == token;
            });
        });
        if (play == m_impl->plays.rend()) {
            // A gateway can open before the resolve reply supplies its lease identity.
            if (token.starts_with("lease-")) {
                if (m_impl->earlyGateway.size() == 64) m_impl->earlyGateway.pop_front();
                m_impl->earlyGateway.emplace_back(helperRun, sanitized);
            }
            return;
        }
        if (play->rows.size() >= 192) return;
        play->rows.push_back(sanitized);
    }
    changed.fire();
}

Json TimingHistory::playback(std::string correlation, bool last) const
{
    const std::lock_guard lock(m_impl->mutex);
    if (correlation.empty() && last && !m_impl->plays.empty())
        correlation = PlaybackTiming::attemptToken(m_impl->plays.back().id);
    Json plays = Json::array();
    for (const auto &play : m_impl->plays) {
        const auto id = PlaybackTiming::attemptToken(play.id);
        if (!correlation.empty() && correlation != id) continue;
        plays.push_back(Json{{"correlation", id}, {"rows", play.rows}});
    }
    return muzaiten::SecretRedactor::global().redactJson(Json{{"plays", std::move(plays)}});
}
