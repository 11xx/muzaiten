#pragma once

#include "native/EventLoop.h"

#include <csignal>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <sys/types.h>

// Bridges SIGTERM and SIGINT onto the current native EventLoop callback using
// an async-signal-safe process-lifetime self-pipe and SA_RESTART | SA_RESETHAND.
// The first handled SIGTERM or SIGINT triggers the shutdown callback once, and
// SA_RESETHAND resets each signal's disposition to SIG_DFL atomically in the
// kernel upon first delivery so repeating that signal terminates a stalled
// shutdown immediately via SIG_DFL. Distinct per-slot handler trampolines with
// completion quarantine isolate retired guards from successors; exhausting all
// slots leaves prior signal dispositions untouched. Destruction restores the
// prior SIGTERM and SIGINT actions.
class ShutdownSignalGuard final {
public:
    using WriteFn = ssize_t (*)(int fd, const void *buf, size_t count);
    using BeforeLoadFn = void (*)(int sig);
    using BeforeClaimFn = void (*)();

    explicit ShutdownSignalGuard(std::function<void()> onShutdown);
    ~ShutdownSignalGuard();

    ShutdownSignalGuard(const ShutdownSignalGuard &) = delete;
    ShutdownSignalGuard &operator=(const ShutdownSignalGuard &) = delete;

    static WriteFn setWriteFnForTesting(WriteFn fn) noexcept;
    static BeforeLoadFn setBeforeLoadFnForTesting(BeforeLoadFn fn) noexcept;
    static BeforeClaimFn setBeforeClaimFnForTesting(BeforeClaimFn fn) noexcept;

private:
    std::function<void()> m_onShutdown;
    struct sigaction m_oldTerm{};
    struct sigaction m_oldInt{};
    std::size_t m_slot = ~std::size_t{0};
    std::uint64_t m_generation = 0;
    bool m_installedTerm = false;
    bool m_installedInt = false;
    bool m_notified = false;
    muzaiten::native::EventLoop *m_loop = nullptr;
    int m_watchedFd = -1;
};
