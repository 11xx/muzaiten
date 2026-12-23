#pragma once

#include "core/AsyncResult.h"
#include "core/Track.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace muzaiten::projections {

// Explicit presentation row state. Unloaded or delayed domain/remote rows must
// report Pending rather than rendering empty lists or misattributing another row.
enum class RowState : std::uint8_t {
    Ready,
    Pending,
    Missing,
};

struct DomainManifestEntry {
    std::string domain;
    std::uint64_t baseGeneration = 0;
    std::uint64_t sequence = 0;
    bool stalled = false;

    bool operator==(const DomainManifestEntry &) const = default;
};

// Non-blocking immutable presentation manifest pinned by a frame for consistent
// reads across domains without waiting on stalled background compactions.
struct PresentationManifest {
    std::uint64_t manifestId = 0;
    std::string storeGeneration;
    std::unordered_map<std::string, DomainManifestEntry> domains;

    std::optional<DomainManifestEntry> domain(const std::string &name) const
    {
        const auto it = domains.find(name);
        return it == domains.end() ? std::nullopt : std::optional<DomainManifestEntry>(it->second);
    }
};

struct RowSlot {
    RowState state = RowState::Pending;
    std::uint64_t ticket = 0;
    std::string occurrenceId;
    std::optional<Track> track;
};

// Atomic runtime-computed cross-domain derived aggregate carrying its own
// monotonic revision and input tokens so readers never observe torn pairs.
template <typename T>
class DerivedCrossDomainPublisher final {
public:
    struct Snapshot {
        Async::Revision revision = 0;
        std::vector<Async::Revision> inputTokens;
        T value{};
    };

    DerivedCrossDomainPublisher()
        : m_current(std::make_shared<const Snapshot>())
    {
    }

    std::shared_ptr<const Snapshot> pin() const noexcept
    {
        return m_current.load(std::memory_order_acquire);
    }

    Async::Revision publish(std::vector<Async::Revision> inputTokens, T value)
    {
        std::scoped_lock lock(m_mutex);
        const auto prev = m_current.load(std::memory_order_relaxed);
        auto next = std::make_shared<Snapshot>();
        next->revision = prev->revision + 1;
        next->inputTokens = std::move(inputTokens);
        next->value = std::move(value);
        const Async::Revision rev = next->revision;
        m_current.store(std::move(next), std::memory_order_release);
        return rev;
    }

private:
    mutable std::mutex m_mutex;
    std::atomic<std::shared_ptr<const Snapshot>> m_current;
};

} // namespace muzaiten::projections
