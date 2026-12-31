#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

// Encoded openings are process-local and bounded independently of the active
// stream window. The caller supplies an identity that includes the account,
// item, representation and quality policy.
class OpeningCache {
public:
    enum class Priority { Speculative, Previous, Next, Current };

    struct Entry {
        std::string bytes;
        std::string extensionId;
        std::string connectionId;
        std::string leaseId;
        Priority priority = Priority::Speculative;
        std::uint64_t age = 0;
    };

    explicit OpeningCache(std::int64_t budgetBytes = 32LL * 1024 * 1024)
        : m_budget(std::max<std::int64_t>(0, budgetBytes)) {}

    std::int64_t budgetBytes() const { return m_budget; }
    std::int64_t usedBytes() const { return m_used; }
    std::size_t entryCount() const { return m_entries.size(); }

    void setBudgetBytes(std::int64_t bytes)
    {
        m_budget = std::max<std::int64_t>(0, bytes);
        evict();
    }

    void put(std::string_view key, std::string bytes, std::string_view extensionId,
             std::string_view connectionId, std::string_view leaseId, Priority priority)
    {
        if (key.empty()) return;
        erase(key);
        if (bytes.empty() || static_cast<std::int64_t>(bytes.size()) > m_budget) return;
        m_used += static_cast<std::int64_t>(bytes.size());
        m_entries.emplace(std::string(key),
                          Entry{std::move(bytes), std::string(extensionId), std::string(connectionId),
                                std::string(leaseId), priority, ++m_clock});
        evict();
    }

    // Whether at least this much of the opening is stored for the same lease.
    bool holds(std::string_view key, std::int64_t bytes, std::string_view leaseId) const
    {
        const auto it = m_entries.find(std::string(key));
        return it != m_entries.end() && it->second.leaseId == leaseId
            && static_cast<std::int64_t>(it->second.bytes.size()) >= bytes;
    }

    std::optional<std::string> get(std::string_view key)
    {
        auto it = m_entries.find(std::string(key));
        if (it == m_entries.end()) return std::nullopt;
        it->second.age = ++m_clock;
        return it->second.bytes;
    }

    void promote(std::string_view key, Priority priority)
    {
        auto it = m_entries.find(std::string(key));
        if (it != m_entries.end()) {
            it->second.priority = priority;
            it->second.age = ++m_clock;
        }
    }

    void erase(std::string_view key)
    {
        auto it = m_entries.find(std::string(key));
        if (it == m_entries.end()) return;
        m_used -= static_cast<std::int64_t>(it->second.bytes.size());
        m_entries.erase(it);
    }

    void purge(std::string_view extensionId = {}, std::string_view connectionId = {},
               std::string_view leaseId = {})
    {
        if (extensionId.empty()) {
            m_entries.clear();
            m_used = 0;
            return;
        }
        for (auto it = m_entries.begin(); it != m_entries.end();) {
            const bool matches = it->second.extensionId == extensionId
                && (connectionId.empty() || it->second.connectionId == connectionId)
                && (leaseId.empty() || it->second.leaseId == leaseId);
            if (matches) {
                m_used -= static_cast<std::int64_t>(it->second.bytes.size());
                it = m_entries.erase(it);
            } else {
                ++it;
            }
        }
    }

private:
    void evict()
    {
        while (m_used > m_budget && !m_entries.empty()) {
            auto victim = m_entries.begin();
            for (auto it = m_entries.begin(); it != m_entries.end(); ++it) {
                if (static_cast<int>(it->second.priority) < static_cast<int>(victim->second.priority)
                    || (it->second.priority == victim->second.priority && it->second.age < victim->second.age)) {
                    victim = it;
                }
            }
            m_used -= static_cast<std::int64_t>(victim->second.bytes.size());
            m_entries.erase(victim);
        }
    }

    std::int64_t m_budget = 0;
    std::int64_t m_used = 0;
    std::uint64_t m_clock = 0;
    std::unordered_map<std::string, Entry> m_entries;
};
