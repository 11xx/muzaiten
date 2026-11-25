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
// async-signal-safe process-lifetime self-pipe. Signal claiming, pipe
// delivery, and cross-signal forced termination are coordinated with guard
// teardown through a lock-free atomic generation state, while SA_RESETHAND
// returns each delivered signal directly to SIG_DFL. A second signal for the
// same active guard forces synchronous default-disposition termination, and
// teardown waits for any in-flight forced termination before restoring prior
// signal actions or retiring the guard.
class ShutdownSignalGuard final {
public:
    using WriteFn = ssize_t (*)(int fd, const void *buf, size_t count);
    using BeforeClaimFn = void (*)();
    using BeforeTerminateFn = void (*)(int sig);
    using RaiseFn = int (*)(int sig);

    ShutdownSignalGuard(QObject *parent, std::function<void()> onShutdown);
    ~ShutdownSignalGuard();

    ShutdownSignalGuard(const ShutdownSignalGuard &) = delete;
    ShutdownSignalGuard &operator=(const ShutdownSignalGuard &) = delete;

    static WriteFn setWriteFnForTesting(WriteFn fn) noexcept;
    static BeforeClaimFn setBeforeClaimFnForTesting(BeforeClaimFn fn) noexcept;
    static BeforeTerminateFn setBeforeTerminateFnForTesting(BeforeTerminateFn fn) noexcept;
    static RaiseFn setRaiseFnForTesting(RaiseFn fn) noexcept;

private:
    std::function<void()> m_onShutdown;
    struct sigaction m_oldTerm{};
    struct sigaction m_oldInt{};
    std::uint64_t m_generation = 0;
    bool m_installedTerm = false;
    bool m_installedInt = false;
    bool m_notified = false;
    QPointer<QSocketNotifier> m_notifier;
};
