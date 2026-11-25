#pragma once

#include <QPointer>

#include <csignal>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <sys/types.h>

class QObject;
class QSocketNotifier;

// Bridges SIGTERM and SIGINT onto a Qt event loop callback using an
// async-signal-safe process-lifetime self-pipe. Each guard claims a distinct
// signal handler trampoline and per-slot lock-free atomic state so a signal
// delivered to a retiring guard cannot alias a successor guard's state even if
// delayed before its first atomic load, while SA_RESETHAND returns each
// delivered signal directly to SIG_DFL. Signal installation completes
// atomically with respect to handlers by blocking SIGTERM and SIGINT on the
// constructing thread until both actions are installed and published. A second
// signal for the same active guard forces synchronous default-disposition
// termination with that second signal, and teardown waits for any in-flight
// forced termination before restoring prior signal actions or retiring the
// guard.
class ShutdownSignalGuard final {
public:
    using WriteFn = ssize_t (*)(int fd, const void *buf, size_t count);
    using BeforeLoadFn = void (*)(int sig);
    using BeforeClaimFn = void (*)();
    using BeforeTerminateFn = void (*)(int sig);
    using RaiseFn = int (*)(int sig);
    using AfterInstallActionsFn = void (*)();

    ShutdownSignalGuard(QObject *parent, std::function<void()> onShutdown);
    ~ShutdownSignalGuard();

    ShutdownSignalGuard(const ShutdownSignalGuard &) = delete;
    ShutdownSignalGuard &operator=(const ShutdownSignalGuard &) = delete;

    static WriteFn setWriteFnForTesting(WriteFn fn) noexcept;
    static BeforeLoadFn setBeforeLoadFnForTesting(BeforeLoadFn fn) noexcept;
    static BeforeClaimFn setBeforeClaimFnForTesting(BeforeClaimFn fn) noexcept;
    static BeforeTerminateFn setBeforeTerminateFnForTesting(BeforeTerminateFn fn) noexcept;
    static RaiseFn setRaiseFnForTesting(RaiseFn fn) noexcept;
    static AfterInstallActionsFn setAfterInstallActionsFnForTesting(AfterInstallActionsFn fn) noexcept;

private:
    std::function<void()> m_onShutdown;
    struct sigaction m_oldTerm{};
    struct sigaction m_oldInt{};
    std::size_t m_slot = ~std::size_t{0};
    std::uint64_t m_generation = 0;
    bool m_installedTerm = false;
    bool m_installedInt = false;
    bool m_notified = false;
    QPointer<QSocketNotifier> m_notifier;
};
