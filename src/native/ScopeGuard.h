#pragma once

#include <type_traits>
#include <utility>

namespace muzaiten::native {

// Executes a callable on scope exit unless dismissed.
template <class Fn>
class ScopeExit {
public:
    explicit ScopeExit(Fn fn) noexcept(std::is_nothrow_move_constructible_v<Fn>)
        : fn_(std::move(fn))
    {
    }

    ~ScopeExit()
    {
        if (active_) {
            fn_();
        }
    }

    ScopeExit(const ScopeExit &) = delete;
    ScopeExit &operator=(const ScopeExit &) = delete;

    ScopeExit(ScopeExit &&other) noexcept(std::is_nothrow_move_constructible_v<Fn>)
        : fn_(std::move(other.fn_))
        , active_(std::exchange(other.active_, false))
    {
    }

    ScopeExit &operator=(ScopeExit &&) = delete;

    void dismiss() noexcept { active_ = false; }

private:
    Fn fn_;
    bool active_ = true;
};

template <class Fn>
[[nodiscard]] auto makeScopeGuard(Fn &&fn) -> ScopeExit<std::decay_t<Fn>>
{
    return ScopeExit<std::decay_t<Fn>>(std::forward<Fn>(fn));
}

// Saves a variable's value and restores it on scope exit unless committed.
template <class T>
class ScopedValueRollback {
public:
    explicit ScopedValueRollback(T &var)
        : var_(var)
        , oldValue_(var)
    {
    }

    ScopedValueRollback(T &var, T newValue)
        : var_(var)
        , oldValue_(var)
    {
        var_ = std::move(newValue);
    }

    ~ScopedValueRollback()
    {
        var_ = std::move(oldValue_);
    }

    ScopedValueRollback(const ScopedValueRollback &) = delete;
    ScopedValueRollback &operator=(const ScopedValueRollback &) = delete;
    ScopedValueRollback(ScopedValueRollback &&) = delete;
    ScopedValueRollback &operator=(ScopedValueRollback &&) = delete;

    void commit()
    {
        oldValue_ = var_;
    }

private:
    T &var_;
    T oldValue_;
};

} // namespace muzaiten::native
