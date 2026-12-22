#pragma once

#include "native/EventLoop.h"

#include <algorithm>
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
    using Slot = std::function<void(Args...)>;

    Signal()
        : state_(std::make_shared<State>())
    {
    }

    ~Signal() = default;

    Signal(const Signal &) = delete;
    Signal &operator=(const Signal &) = delete;

    Signal(Signal &&other) noexcept
        : state_(std::move(other.state_))
    {
        other.state_ = std::make_shared<State>();
    }

    Signal &operator=(Signal &&other) noexcept
    {
        if (this != &other) {
            state_ = std::move(other.state_);
            other.state_ = std::make_shared<State>();
        }
        return *this;
    }

    ConnectionId connect(Slot slot)
    {
        if (!slot) {
            return 0;
        }
        auto state = state_;
        std::scoped_lock lock(state->mutex);
        const ConnectionId id = state->nextId++;
        auto entry = std::make_shared<SlotEntry>();
        entry->id = id;
        entry->fn = std::move(slot);
        state->entries.push_back(std::move(entry));
        return id;
    }

    ConnectionId connect(AliveToken guard, Slot slot)
    {
        if (!slot || !guard.alive()) {
            return 0;
        }
        auto state = state_;
        std::scoped_lock lock(state->mutex);
        const ConnectionId id = state->nextId++;
        auto entry = std::make_shared<SlotEntry>();
        entry->id = id;
        entry->hasGuard = true;
        entry->guard = std::move(guard);
        entry->fn = std::move(slot);
        state->entries.push_back(std::move(entry));
        return id;
    }

    [[nodiscard]] ScopedConnection connectScoped(Slot slot)
    {
        const ConnectionId id = connect(std::move(slot));
        if (id == 0) {
            return {};
        }
        return ScopedConnection(state_, id);
    }

    [[nodiscard]] ScopedConnection connectScoped(AliveToken guard, Slot slot)
    {
        const ConnectionId id = connect(std::move(guard), std::move(slot));
        if (id == 0) {
            return {};
        }
        return ScopedConnection(state_, id);
    }

    bool disconnect(ConnectionId id)
    {
        if (id == 0 || state_ == nullptr) {
            return false;
        }
        return state_->disconnectById(id);
    }

    void clear()
    {
        if (state_ == nullptr) {
            return;
        }
        std::scoped_lock lock(state_->mutex);
        for (auto &entry : state_->entries) {
            entry->active.store(false, std::memory_order_release);
        }
        state_->entries.clear();
    }

    [[nodiscard]] bool empty() const
    {
        if (state_ == nullptr) {
            return true;
        }
        std::scoped_lock lock(state_->mutex);
        return state_->entries.empty();
    }

    [[nodiscard]] size_t slotCount() const
    {
        if (state_ == nullptr) {
            return 0;
        }
        std::scoped_lock lock(state_->mutex);
        return state_->entries.size();
    }

    void operator()(Args... args) const
    {
        fire(args...);
    }

    void fire(Args... args) const
    {
        auto state = state_;
        if (state == nullptr) {
            return;
        }

        std::vector<std::shared_ptr<SlotEntry>> snapshot;
        {
            std::scoped_lock lock(state->mutex);
            if (state->entries.empty()) {
                return;
            }
            snapshot = state->entries;
        }

        std::vector<ConnectionId> deadIds;
        for (const auto &entry : snapshot) {
            if (!entry->active.load(std::memory_order_acquire)) {
                continue;
            }
            if (entry->hasGuard && !entry->guard.alive()) {
                entry->active.store(false, std::memory_order_release);
                deadIds.push_back(entry->id);
                continue;
            }
            entry->fn(args...);
        }

        if (!deadIds.empty()) {
            std::scoped_lock lock(state->mutex);
            std::erase_if(state->entries, [&](const std::shared_ptr<SlotEntry> &entry) {
                return !entry->active.load(std::memory_order_acquire)
                    || std::find(deadIds.begin(), deadIds.end(), entry->id) != deadIds.end();
            });
        }
    }

#pragma push_macro("emit")
#undef emit
    void emit(Args... args) const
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

        bool disconnectById(uint64_t id) override
        {
            std::scoped_lock lock(mutex);
            for (auto it = entries.begin(); it != entries.end(); ++it) {
                if ((*it)->id == id) {
                    (*it)->active.store(false, std::memory_order_release);
                    entries.erase(it);
                    return true;
                }
            }
            return false;
        }
    };

    std::shared_ptr<State> state_;
};

} // namespace muzaiten::native
