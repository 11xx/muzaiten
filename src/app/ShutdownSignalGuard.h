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
// async-signal-safe process-lifetime self-pipe. Signal claiming and pipe
// delivery are scoped to the guard generation observed when the handler
// entered, so a signal in flight across guard handoff cannot wake or
// terminate a successor guard. A second signal for the same active guard
// restores SIG_DFL and re-raises so a stalled shutdown remains interruptible.
class ShutdownSignalGuard final {
public:
    using WriteFn = ssize_t (*)(int fd, const void *buf, size_t count);
    using BeforeClaimFn = void (*)();

    ShutdownSignalGuard(QObject *parent, std::function<void()> onShutdown);
    ~ShutdownSignalGuard();

    ShutdownSignalGuard(const ShutdownSignalGuard &) = delete;
    ShutdownSignalGuard &operator=(const ShutdownSignalGuard &) = delete;

    static WriteFn setWriteFnForTesting(WriteFn fn) noexcept;
    static BeforeClaimFn setBeforeClaimFnForTesting(BeforeClaimFn fn) noexcept;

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
