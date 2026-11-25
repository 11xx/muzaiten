#include "app/ShutdownSignalGuard.h"

#include <QObject>
#include <QSocketNotifier>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <unistd.h>
#include <utility>

namespace {

constexpr std::uint64_t kSignalReceivedBit = std::uint64_t{1};

constexpr std::uint64_t encodeActiveState(std::uint64_t generation) noexcept
{
    return generation << 1;
}

constexpr std::uint64_t encodeReceivedState(std::uint64_t generation) noexcept
{
    return (generation << 1) | kSignalReceivedBit;
}

constexpr std::uint64_t decodeGeneration(std::uint64_t state) noexcept
{
    return state >> 1;
}

struct ProcessSignalChannel {
    int readFd = -1;
    int writeFd = -1;

    ProcessSignalChannel() noexcept
    {
        int fds[2]{-1, -1};
        if (::pipe2(fds, O_NONBLOCK | O_CLOEXEC) == 0) {
            readFd = fds[0];
            writeFd = fds[1];
        }
    }

    // Keep both descriptors open for the process lifetime so a signal handler
    // already executing on another thread can never write to a closed or
    // reused descriptor during guard teardown.
    ~ProcessSignalChannel() = default;
};

ProcessSignalChannel &signalChannel() noexcept
{
    static ProcessSignalChannel channel;
    return channel;
}

void drainChannel(int fd) noexcept
{
    if (fd < 0) return;
    char buffer[64];
    for (;;) {
        const ssize_t count = ::read(fd, buffer, sizeof(buffer));
        if (count > 0) continue;
        if (count < 0 && errno == EINTR) continue;
        break;
    }
}

std::atomic<int> g_shutdownSignalWriteFd{-1};
// Encodes (generation << 1) | receivedBit; 0 indicates no active guard.
std::atomic<std::uint64_t> g_shutdownSignalState{0};
std::atomic<std::uint64_t> g_nextShutdownGeneration{0};
std::atomic<ShutdownSignalGuard::WriteFn> g_shutdownSignalWriteFn{&::write};
std::atomic<ShutdownSignalGuard::BeforeClaimFn> g_shutdownSignalBeforeClaimFn{nullptr};
static_assert(std::atomic<int>::is_always_lock_free);
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<ShutdownSignalGuard::WriteFn>::is_always_lock_free);
static_assert(std::atomic<ShutdownSignalGuard::BeforeClaimFn>::is_always_lock_free);

void handleShutdownSignal(int sig)
{
    const int savedErrno = errno;
    std::uint64_t state = g_shutdownSignalState.load(std::memory_order_acquire);
    const std::uint64_t initialGeneration = decodeGeneration(state);
    if (initialGeneration == 0) {
        errno = savedErrno;
        return;
    }
    if (const auto beforeClaimFn = g_shutdownSignalBeforeClaimFn.load(std::memory_order_acquire)) {
        beforeClaimFn();
    }
    for (;;) {
        if (decodeGeneration(state) != initialGeneration) {
            errno = savedErrno;
            return;
        }
        if ((state & kSignalReceivedBit) != 0) {
            if (g_shutdownSignalState.load(std::memory_order_acquire) != encodeReceivedState(initialGeneration)) {
                errno = savedErrno;
                return;
            }
            struct sigaction dfl{};
            dfl.sa_handler = SIG_DFL;
            sigemptyset(&dfl.sa_mask);
            ::sigaction(sig, &dfl, nullptr);
            ::raise(sig);
            errno = savedErrno;
            return;
        }
        if (g_shutdownSignalState.compare_exchange_weak(
                state,
                state | kSignalReceivedBit,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            break;
        }
    }
    const int fd = g_shutdownSignalWriteFd.load(std::memory_order_acquire);
    if (fd >= 0) {
        const unsigned char byte = static_cast<unsigned char>(sig);
        const auto writeFn = g_shutdownSignalWriteFn.load(std::memory_order_acquire);
        const ssize_t written = writeFn(fd, &byte, 1);
        (void)written;
    }
    errno = savedErrno;
}

} // namespace

ShutdownSignalGuard::ShutdownSignalGuard(QObject *parent, std::function<void()> onShutdown)
    : m_onShutdown(std::move(onShutdown))
{
    const auto &channel = signalChannel();
    if (channel.readFd < 0 || channel.writeFd < 0) {
        return;
    }

    m_generation = g_nextShutdownGeneration.fetch_add(1, std::memory_order_relaxed) + 1;
    drainChannel(channel.readFd);
    g_shutdownSignalWriteFd.store(channel.writeFd, std::memory_order_release);
    g_shutdownSignalState.store(encodeActiveState(m_generation), std::memory_order_release);

    m_notifier = new QSocketNotifier(channel.readFd, QSocketNotifier::Read, parent);
    QObject::connect(m_notifier, &QSocketNotifier::activated, m_notifier, [this, readFd = channel.readFd] {
        drainChannel(readFd);
        if (m_notified) {
            return;
        }
        if (g_shutdownSignalState.load(std::memory_order_acquire) != encodeReceivedState(m_generation)) {
            return;
        }
        m_notified = true;
        if (auto callback = std::move(m_onShutdown)) {
            callback();
        }
    });

    struct sigaction action{};
    action.sa_handler = handleShutdownSignal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    if (::sigaction(SIGTERM, &action, &m_oldTerm) == 0) {
        m_installedTerm = true;
    }
    if (::sigaction(SIGINT, &action, &m_oldInt) == 0) {
        m_installedInt = true;
    }
}

ShutdownSignalGuard::~ShutdownSignalGuard()
{
    if (m_installedTerm) {
        ::sigaction(SIGTERM, &m_oldTerm, nullptr);
    }
    if (m_installedInt) {
        ::sigaction(SIGINT, &m_oldInt, nullptr);
    }
    if (m_generation != 0) {
        std::uint64_t state = g_shutdownSignalState.load(std::memory_order_acquire);
        while (decodeGeneration(state) == m_generation) {
            if (g_shutdownSignalState.compare_exchange_weak(
                    state, 0, std::memory_order_acq_rel, std::memory_order_acquire)) {
                g_shutdownSignalWriteFd.store(-1, std::memory_order_release);
                break;
            }
        }
    }
    if (m_notifier != nullptr) {
        m_notifier->setEnabled(false);
        delete m_notifier;
        m_notifier.clear();
    }
    drainChannel(signalChannel().readFd);
}

ShutdownSignalGuard::WriteFn ShutdownSignalGuard::setWriteFnForTesting(WriteFn fn) noexcept
{
    return g_shutdownSignalWriteFn.exchange(fn ? fn : &::write, std::memory_order_acq_rel);
}

ShutdownSignalGuard::BeforeClaimFn ShutdownSignalGuard::setBeforeClaimFnForTesting(BeforeClaimFn fn) noexcept
{
    return g_shutdownSignalBeforeClaimFn.exchange(fn, std::memory_order_acq_rel);
}
