#include "core/TimingHistory.h"
#include "core/PlaybackTiming.h"
#include "core/SecretRedactor.h"

#include <algorithm>
#include <cstring>

using muzaiten::native::Json;

TimingHistory &TimingHistory::instance()
{
    static TimingHistory history;
    return history;
}

void TimingHistory::startup(const char *phase, std::int64_t us, bool ok)
{
    {
        const std::lock_guard lock(m_mutex);
        if (m_startup.size() >= 256) return;
        m_startup.push_back(Json{
            {"phase", phase ? std::string(phase) : std::string{}},
            {"ms", static_cast<double>(us) / 1000.0},
            {"ok", ok},
        });
    }
    changed.fire();
}

Json TimingHistory::timeline() const
{
    const std::lock_guard lock(m_mutex);
    return m_startup;
}

void TimingHistory::host(std::uint64_t attempt, std::int64_t us, std::string_view correlation,
                         const char *stage, bool ok, const char *reason, std::optional<std::int64_t> gapNs)
{
    {
        const std::lock_guard lock(m_mutex);
        if (stage && std::strcmp(stage, "play-request") == 0) {
            if (m_plays.size() == 16) m_plays.pop_front();
            m_plays.push_back({attempt, Json::array(), {}});
        }
        const auto play = std::ranges::find(m_plays, attempt, &Play::id);
        if (play == m_plays.end()) return;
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
        const std::lock_guard lock(m_mutex);
        const auto play = std::ranges::find(m_plays, attempt, &Play::id);
        if (play == m_plays.end() || play->bindings.size() >= 32) return;
        std::string tokenStr(token);
        play->bindings.push_back({helperRun, tokenStr});
        std::erase_if(m_earlyGateway, [&](const auto &pending) {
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
        const std::lock_guard lock(m_mutex);
        const auto play = std::find_if(m_plays.rbegin(), m_plays.rend(), [&](const Play &p) {
            return std::ranges::any_of(p.bindings, [&](const Binding &b) {
                return b.run == helperRun && b.token == token;
            });
        });
        if (play == m_plays.rend()) {
            // A gateway can open before the resolve reply supplies its lease identity.
            if (token.starts_with("lease-")) {
                if (m_earlyGateway.size() == 64) m_earlyGateway.pop_front();
                m_earlyGateway.emplace_back(helperRun, sanitized);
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
    const std::lock_guard lock(m_mutex);
    if (correlation.empty() && last && !m_plays.empty())
        correlation = PlaybackTiming::attemptToken(m_plays.back().id);
    Json plays = Json::array();
    for (const auto &play : m_plays) {
        const auto id = PlaybackTiming::attemptToken(play.id);
        if (!correlation.empty() && correlation != id) continue;
        plays.push_back(Json{{"correlation", id}, {"rows", play.rows}});
    }
    return muzaiten::SecretRedactor::global().redactJson(Json{{"plays", std::move(plays)}});
}
