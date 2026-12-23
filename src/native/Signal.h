#pragma once

#include "native/EventLoop.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace muzaiten::native {

namespace detail {

class SignalConnectionControl {
public:
    virtual ~SignalConnectionControl() = default;
    virtual bool disconnectById(uint64_t id) = 0;
};

} // namespace detail

// Move-only RAII connection handle that disconnects on destruction.
// Safe to outlive the Signal it was created from.
class ScopedConnection {
public:
    ScopedConnection() noexcept = default;

    ScopedConnection(std::weak_ptr<detail::SignalConnectionControl> control, uint64_t id) noexcept
        : control_(std::move(control))
        , id_(id)
    {
    }

    ~ScopedConnection() { disconnect(); }

    ScopedConnection(const ScopedConnection &) = delete;
    ScopedConnection &operator=(const ScopedConnection &) = delete;

    ScopedConnection(ScopedConnection &&other) noexcept
        : control_(std::move(other.control_))
        , id_(std::exchange(other.id_, 0))
    {
    }

    ScopedConnection &operator=(ScopedConnection &&other) noexcept
    {
        if (this != &other) {
            disconnect();
            control_ = std::move(other.control_);
            id_ = std::exchange(other.id_, 0);
        }
        return *this;
    }

    void disconnect() noexcept
    {
        if (id_ == 0) {
            return;
        }
        const uint64_t id = std::exchange(id_, 0);
        if (auto ctrl = control_.lock()) {
            ctrl->disconnectById(id);
        }
        control_.reset();
    }

    void release() noexcept
    {
        id_ = 0;
        control_.reset();
    }

    [[nodiscard]] bool connected() const noexcept
    {
        return id_ != 0 && !control_.expired();
    }

    [[nodiscard]] uint64_t id() const noexcept { return id_; }

private:
    std::weak_ptr<detail::SignalConnectionControl> control_;
    uint64_t id_ = 0;
};

// Re-entrancy-safe, Qt-free signal primitive supporting AliveToken lifetime
// guards and automatic dead-slot pruning.
//
// Slots may safely connect or disconnect other slots or destroy the Signal
// owner during emission. In translation units that include Qt headers without
// QT_NO_KEYWORDS (where `emit` is defined as an empty macro), invoke the
// signal via `operator()` or `fire()`.
template <typename... Args>
class Signal {
public:
    using ConnectionId = uint64_t;
    using Slot = std::function<void(const Args &...)>;

    Signal() noexcept = default;
    ~Signal() = default;

    Signal(const Signal &) = delete;
    Signal &operator=(const Signal &) = delete;

    Signal(Signal &&other) noexcept
        : state_(other.state_.exchange(nullptr, std::memory_order_acq_rel))
    {
    }

    Signal &operator=(Signal &&other) noexcept
    {
        if (this != &other) {
            state_.store(other.state_.exchange(nullptr, std::memory_order_acq_rel),
                         std::memory_order_release);
        }
        return *this;
    }

    ConnectionId connect(Slot slot)
    {
        return connectWithState(std::move(slot)).second;
    }

    ConnectionId connect(AliveToken guard, Slot slot)
    {
        return connectWithState(std::move(guard), std::move(slot)).second;
    }

    [[nodiscard]] ScopedConnection connectScoped(Slot slot)
    {
        auto [state, id] = connectWithState(std::move(slot));
        if (id == 0) {
            return {};
        }
        return ScopedConnection(std::move(state), id);
    }

    [[nodiscard]] ScopedConnection connectScoped(AliveToken guard, Slot slot)
    {
        auto [state, id] = connectWithState(std::move(guard), std::move(slot));
        if (id == 0) {
            return {};
        }
        return ScopedConnection(std::move(state), id);
    }

    bool disconnect(ConnectionId id)
    {
        if (id == 0) {
            return false;
        }
        auto state = state_.load(std::memory_order_acquire);
        if (state == nullptr) {
            return false;
        }
        return state->disconnectById(id);
    }

    void clear()
    {
        auto state = state_.load(std::memory_order_acquire);
        if (state == nullptr) {
            return;
        }
        std::scoped_lock lock(state->mutex);
        for (auto &entry : state->entries) {
            entry->active.store(false, std::memory_order_release);
        }
        state->entries.clear();
        state->count.store(0, std::memory_order_release);
    }

    [[nodiscard]] bool empty() const noexcept
    {
        auto state = state_.load(std::memory_order_acquire);
        return state == nullptr || state->count.load(std::memory_order_acquire) == 0;
    }

    [[nodiscard]] size_t slotCount() const noexcept
    {
        auto state = state_.load(std::memory_order_acquire);
        return state == nullptr ? 0 : state->count.load(std::memory_order_acquire);
    }

    // Returns a thread-safe handle to the live subscriber count, keeping the
    // backing count alive even if this Signal is later destroyed.
    [[nodiscard]] std::shared_ptr<const std::atomic<size_t>> slotCountToken() const
    {
        auto state = ensureState();
        return std::shared_ptr<const std::atomic<size_t>>(state, &state->count);
    }

    void operator()(const Args &...args) const
    {
        fire(args...);
    }

    void fire(const Args &...args) const
    {
        auto state = state_.load(std::memory_order_acquire);
        if (state == nullptr || state->count.load(std::memory_order_acquire) == 0) {
            return;
        }

        constexpr size_t kInlineCap = 4;
        std::array<std::shared_ptr<SlotEntry>, kInlineCap> inlineSnapshot;
        size_t inlineCount = 0;
        std::vector<std::shared_ptr<SlotEntry>> heapSnapshot;
        {
            std::scoped_lock lock(state->mutex);
            const size_t n = state->entries.size();
            if (n == 0) {
                return;
            }
            if (n <= kInlineCap) {
                for (size_t i = 0; i < n; ++i) {
                    inlineSnapshot[i] = state->entries[i];
                }
                inlineCount = n;
            } else {
                heapSnapshot = state->entries;
            }
        }

        const auto dispatch = [&](const std::shared_ptr<SlotEntry> *entries, size_t count) {
            std::array<ConnectionId, kInlineCap> inlineDead{};
            size_t inlineDeadCount = 0;
            std::vector<ConnectionId> heapDead;
            for (size_t i = 0; i < count; ++i) {
                const auto &entry = entries[i];
                if (!entry->active.load(std::memory_order_acquire)) {
                    continue;
                }
                if (entry->hasGuard && !entry->guard.alive()) {
                    entry->active.store(false, std::memory_order_release);
                    if (inlineDeadCount < kInlineCap) {
                        inlineDead[inlineDeadCount++] = entry->id;
                    } else {
                        heapDead.push_back(entry->id);
                    }
                    continue;
                }
                entry->fn(args...);
            }

            if (inlineDeadCount > 0 || !heapDead.empty()) {
                std::scoped_lock lock(state->mutex);
                std::erase_if(state->entries, [&](const std::shared_ptr<SlotEntry> &entry) {
                    if (!entry->active.load(std::memory_order_acquire)) {
                        return true;
                    }
                    for (size_t i = 0; i < inlineDeadCount; ++i) {
                        if (inlineDead[i] == entry->id) {
                            return true;
                        }
                    }
                    return !heapDead.empty()
                        && std::find(heapDead.begin(), heapDead.end(), entry->id) != heapDead.end();
                });
                state->count.store(state->entries.size(), std::memory_order_release);
            }
        };

        if (heapSnapshot.empty()) {
            dispatch(inlineSnapshot.data(), inlineCount);
        } else {
            dispatch(heapSnapshot.data(), heapSnapshot.size());
        }
    }

#pragma push_macro("emit")
#undef emit
    void emit(const Args &...args) const
    {
        fire(args...);
    }
#pragma pop_macro("emit")

private:
    struct SlotEntry {
        ConnectionId id = 0;
        bool hasGuard = false;
        AliveToken guard;
        std::atomic<bool> active{true};
        Slot fn;
    };

    struct State final : detail::SignalConnectionControl {
        mutable std::mutex mutex;
        ConnectionId nextId = 1;
        std::vector<std::shared_ptr<SlotEntry>> entries;
        std::atomic<size_t> count{0};

        bool disconnectById(uint64_t id) override
        {
            std::scoped_lock lock(mutex);
            for (auto it = entries.begin(); it != entries.end(); ++it) {
                if ((*it)->id == id) {
                    (*it)->active.store(false, std::memory_order_release);
                    entries.erase(it);
                    count.store(entries.size(), std::memory_order_release);
                    return true;
                }
            }
            return false;
        }
    };

    std::shared_ptr<State> ensureState() const
    {
        auto state = state_.load(std::memory_order_acquire);
        if (state != nullptr) {
            return state;
        }
        auto created = std::make_shared<State>();
        std::shared_ptr<State> expected;
        if (state_.compare_exchange_strong(expected, created, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return created;
        }
        return expected;
    }

    std::pair<std::shared_ptr<State>, ConnectionId> connectWithState(Slot slot)
    {
        if (!slot) {
            return {nullptr, 0};
        }
        auto state = ensureState();
        std::scoped_lock lock(state->mutex);
        const ConnectionId id = state->nextId++;
        auto entry = std::make_shared<SlotEntry>();
        entry->id = id;
        entry->fn = std::move(slot);
        state->entries.push_back(std::move(entry));
        state->count.store(state->entries.size(), std::memory_order_release);
        return {std::move(state), id};
    }

    std::pair<std::shared_ptr<State>, ConnectionId> connectWithState(AliveToken guard, Slot slot)
    {
        if (!slot || !guard.alive()) {
            return {nullptr, 0};
        }
        auto state = ensureState();
        std::scoped_lock lock(state->mutex);
        const ConnectionId id = state->nextId++;
        auto entry = std::make_shared<SlotEntry>();
        entry->id = id;
        entry->hasGuard = true;
        entry->guard = std::move(guard);
        entry->fn = std::move(slot);
        state->entries.push_back(std::move(entry));
        state->count.store(state->entries.size(), std::memory_order_release);
        return {std::move(state), id};
    }

    mutable std::atomic<std::shared_ptr<State>> state_{};
};

} // namespace muzaiten::native
