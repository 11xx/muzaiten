#pragma once

#include <QByteArray>
#include <QHash>
#include <QString>

#include <algorithm>
#include <optional>

// Encoded openings are process-local and bounded independently of the active
// stream window. The caller supplies an identity that includes the account,
// item, representation and quality policy.
class OpeningCache {
public:
    enum class Priority { Speculative, Previous, Next, Current };

    struct Entry {
        QByteArray bytes;
        QString extensionId;
        QString connectionId;
        QString leaseId;
        Priority priority = Priority::Speculative;
        quint64 age = 0;
    };

    explicit OpeningCache(qint64 budgetBytes = 32LL * 1024 * 1024)
        : m_budget(std::max<qint64>(0, budgetBytes)) {}

    qint64 budgetBytes() const { return m_budget; }
    qint64 usedBytes() const { return m_used; }
    qsizetype entryCount() const { return m_entries.size(); }

    void setBudgetBytes(qint64 bytes)
    {
        m_budget = std::max<qint64>(0, bytes);
        evict();
    }

    void put(const QString &key, QByteArray bytes, const QString &extensionId,
             const QString &connectionId, const QString &leaseId, Priority priority)
    {
        if (key.isEmpty()) return;
        erase(key);
        if (bytes.isEmpty() || bytes.size() > m_budget) return;
        m_used += bytes.size();
        m_entries.insert(key, Entry{std::move(bytes), extensionId, connectionId, leaseId,
                                    priority, ++m_clock});
        evict();
    }

    std::optional<QByteArray> get(const QString &key)
    {
        auto it = m_entries.find(key);
        if (it == m_entries.end()) return std::nullopt;
        it->age = ++m_clock;
        return it->bytes;
    }

    void promote(const QString &key, Priority priority)
    {
        auto it = m_entries.find(key);
        if (it != m_entries.end()) {
            it->priority = priority;
            it->age = ++m_clock;
        }
    }

    void erase(const QString &key)
    {
        auto it = m_entries.find(key);
        if (it == m_entries.end()) return;
        m_used -= it->bytes.size();
        m_entries.erase(it);
    }

    void purge(const QString &extensionId = {}, const QString &connectionId = {},
               const QString &leaseId = {})
    {
        if (extensionId.isEmpty()) {
            m_entries.clear();
            m_used = 0;
            return;
        }
        for (auto it = m_entries.begin(); it != m_entries.end();) {
            const bool matches = it->extensionId == extensionId
                && (connectionId.isEmpty() || it->connectionId == connectionId)
                && (leaseId.isEmpty() || it->leaseId == leaseId);
            if (matches) {
                m_used -= it->bytes.size();
                it = m_entries.erase(it);
            } else {
                ++it;
            }
        }
    }

private:
    void evict()
    {
        while (m_used > m_budget && !m_entries.isEmpty()) {
            auto victim = m_entries.begin();
            for (auto it = m_entries.begin(); it != m_entries.end(); ++it) {
                if (static_cast<int>(it->priority) < static_cast<int>(victim->priority)
                    || (it->priority == victim->priority && it->age < victim->age)) victim = it;
            }
            m_used -= victim->bytes.size();
            m_entries.erase(victim);
        }
    }

    qint64 m_budget = 0;
    qint64 m_used = 0;
    quint64 m_clock = 0;
    QHash<QString, Entry> m_entries;
};
