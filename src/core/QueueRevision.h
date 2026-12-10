#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace muzaiten {

// The revision orders structural queue changes with Core commits against a
// captured occurrence. A commit holds the lock only across SQLite COMMIT.
class QueueRevision {
public:
    using Value = std::uint64_t;

    Value current() const { return m_value.load(); }

    void advance()
    {
        const std::scoped_lock lock(m_mutex);
        ++m_value;
    }

    class Fence {
    public:
        Fence(std::shared_ptr<const QueueRevision> revision, Value expected)
            : m_revision(std::move(revision)), m_expected(expected) {}

        bool stillCurrent() const { return m_revision->current() == m_expected; }

        std::optional<std::unique_lock<std::mutex>> lockIfCurrent() const
        {
            std::unique_lock lock(m_revision->m_mutex);
            if (m_revision->current() != m_expected) return std::nullopt;
            return lock;
        }

    private:
        std::shared_ptr<const QueueRevision> m_revision;
        Value m_expected;
    };

private:
    mutable std::mutex m_mutex;
    std::atomic<Value> m_value = 1;
};

}
