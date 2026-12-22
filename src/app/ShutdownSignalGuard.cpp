#include "app/ShutdownSignalGuard.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <signal.h>
#include <sys/epoll.h>
#include <unistd.h>
#include <utility>

namespace {

constexpr std::size_t kSignalSlotCount = 128;
constexpr std::size_t kInvalidSlot = ~std::size_t{0};

constexpr std::uint64_t kSignalReceivedBit = std::uint64_t{1} << 0;
constexpr std::uint64_t kTeardownBit = std::uint64_t{1} << 1;
constexpr unsigned kGenerationShift = 16;
constexpr unsigned kGenerationBits = 64 - kGenerationShift;
constexpr std::uint64_t kGenerationMask = (std::uint64_t{1} << kGenerationBits) - 1;

static_assert(kSignalSlotCount > 0);
static_assert(kInvalidSlot >= kSignalSlotCount);
static_assert(kGenerationShift == 16);
static_assert(kGenerationBits == 48);
static_assert((kSignalReceivedBit & kTeardownBit) == 0);
static_assert(((kSignalReceivedBit | kTeardownBit) & (kGenerationMask << kGenerationShift)) == 0);

constexpr std::uint64_t encodeActiveState(std::uint64_t generation) noexcept
{
    return generation << kGenerationShift;
}

constexpr std::uint64_t decodeGeneration(std::uint64_t state) noexcept
{
    return state >> kGenerationShift;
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
    if (fd < 0) {
        return;
    }
    char buffer[64];
    for (;;) {
        const ssize_t count = ::read(fd, buffer, sizeof(buffer));
        if (count > 0) {
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
}

std::atomic<int> g_shutdownSignalWriteFd{-1};
// Per-slot state word:
// Bit 0: signal received; bit 1: teardown started; bits 16..63: nonzero guard
// generation. Zero indicates no active guard owns the slot, and teardown with
// generation zero reserves a slot during allocation.
std::array<std::atomic<std::uint64_t>, kSignalSlotCount> g_slotStates{};
// Counts SA_RESETHAND signal deliveries observed during teardown against
// completed handler invocations so a slot with an in-flight retired handler is
// skipped until that handler returns.
std::array<std::atomic<std::uint64_t>, kSignalSlotCount> g_slotExpectedCompletions{};
std::array<std::atomic<std::uint64_t>, kSignalSlotCount> g_slotCompletedHandlers{};
std::atomic<std::size_t> g_nextSlotIndex{0};
std::atomic<std::uint64_t> g_nextShutdownGeneration{0};
std::atomic<ShutdownSignalGuard::WriteFn> g_shutdownSignalWriteFn{&::write};
std::atomic<ShutdownSignalGuard::BeforeLoadFn> g_shutdownSignalBeforeLoadFn{nullptr};
std::atomic<ShutdownSignalGuard::BeforeClaimFn> g_shutdownSignalBeforeClaimFn{nullptr};

static_assert(std::atomic<int>::is_always_lock_free);
static_assert(std::atomic<std::size_t>::is_always_lock_free);
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<ShutdownSignalGuard::WriteFn>::is_always_lock_free);
static_assert(std::atomic<ShutdownSignalGuard::BeforeLoadFn>::is_always_lock_free);
static_assert(std::atomic<ShutdownSignalGuard::BeforeClaimFn>::is_always_lock_free);

std::uint64_t nextGeneration() noexcept
{
    for (;;) {
        const std::uint64_t generation =
            (g_nextShutdownGeneration.fetch_add(1, std::memory_order_relaxed) + 1) & kGenerationMask;
        if (generation != 0) {
            return generation;
        }
    }
}

std::size_t allocateSignalSlot(std::uint64_t generation) noexcept
{
    const std::size_t start = g_nextSlotIndex.fetch_add(1, std::memory_order_relaxed) % kSignalSlotCount;
    const std::uint64_t activeState = encodeActiveState(generation);

    for (std::size_t i = 0; i < kSignalSlotCount; ++i) {
        const std::size_t slot = (start + i) % kSignalSlotCount;
        if (g_slotStates[slot].load(std::memory_order_acquire) != 0) {
            continue;
        }
        const std::uint64_t expected = g_slotExpectedCompletions[slot].load(std::memory_order_acquire);
        const std::uint64_t completed = g_slotCompletedHandlers[slot].load(std::memory_order_acquire);
        if (completed < expected) {
            continue;
        }
        std::uint64_t zero = 0;
        if (g_slotStates[slot].compare_exchange_strong(
                zero, kTeardownBit, std::memory_order_acq_rel, std::memory_order_acquire)) {
            const std::uint64_t expectedAfter =
                g_slotExpectedCompletions[slot].load(std::memory_order_acquire);
            const std::uint64_t completedAfter =
                g_slotCompletedHandlers[slot].load(std::memory_order_acquire);
            if (completedAfter >= expectedAfter) {
                if (completedAfter > expectedAfter) {
                    g_slotExpectedCompletions[slot].store(completedAfter, std::memory_order_release);
                }
                g_slotStates[slot].store(activeState, std::memory_order_release);
                return slot;
            }
            g_slotStates[slot].store(0, std::memory_order_release);
        }
    }

    return kInvalidSlot;
}

void handleShutdownSignalForSlot(std::size_t slot, int sig);

template <std::size_t Slot>
void handleShutdownSignalSlot(int sig)
{
    handleShutdownSignalForSlot(Slot, sig);
}

template <std::size_t... Slots>
constexpr std::array<void (*)(int), sizeof...(Slots)> makeSlotHandlers(std::index_sequence<Slots...>) noexcept
{
    return {&handleShutdownSignalSlot<Slots>...};
}

constexpr auto kSlotHandlers = makeSlotHandlers(std::make_index_sequence<kSignalSlotCount>{});

struct HandlerExitGuard {
    std::size_t slot;
    int savedErrno;

    ~HandlerExitGuard() noexcept
    {
        g_slotCompletedHandlers[slot].fetch_add(1, std::memory_order_release);
        errno = savedErrno;
    }
};

void handleShutdownSignalForSlot(std::size_t slot, int sig)
{
    const HandlerExitGuard exitGuard{slot, errno};
    if (const auto beforeLoadFn = g_shutdownSignalBeforeLoadFn.load(std::memory_order_acquire)) {
        beforeLoadFn(sig);
    }
    auto &slotState = g_slotStates[slot];
    std::uint64_t state = slotState.load(std::memory_order_acquire);
    const std::uint64_t initialGeneration = decodeGeneration(state);
    if (initialGeneration == 0 || (state & (kTeardownBit | kSignalReceivedBit)) != 0) {
        return;
    }
    if (const auto beforeClaimFn = g_shutdownSignalBeforeClaimFn.load(std::memory_order_acquire)) {
        beforeClaimFn();
        state = slotState.load(std::memory_order_acquire);
    }
    for (;;) {
        if (decodeGeneration(state) != initialGeneration
            || (state & (kTeardownBit | kSignalReceivedBit)) != 0) {
            return;
        }
        if (slotState.compare_exchange_weak(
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
}

struct SlotReleaseGuard {
    std::size_t slot;
    bool active = true;

    ~SlotReleaseGuard() noexcept
    {
        if (active) {
            g_slotStates[slot].store(0, std::memory_order_release);
        }
    }
};

} // namespace

ShutdownSignalGuard::ShutdownSignalGuard(std::function<void()> onShutdown)
    : m_onShutdown(std::move(onShutdown))
{
    const auto &channel = signalChannel();
    if (channel.readFd < 0 || channel.writeFd < 0) {
        return;
    }

    const std::uint64_t generation = nextGeneration();
    const std::size_t slot = allocateSignalSlot(generation);
    if (slot == kInvalidSlot) {
        return;
    }
    SlotReleaseGuard slotRelease{slot};

    m_slot = slot;
    m_generation = generation;
    drainChannel(channel.readFd);
    g_shutdownSignalWriteFd.store(channel.writeFd, std::memory_order_release);

    auto &loop = muzaiten::native::EventLoop::requireCurrent();
    if (!loop.addFd(channel.readFd, EPOLLIN, [this, readFd = channel.readFd](uint32_t) {
            drainChannel(readFd);
            if (m_notified || m_slot >= kSignalSlotCount) {
                return;
            }
            const std::uint64_t state = g_slotStates[m_slot].load(std::memory_order_acquire);
            if (decodeGeneration(state) != m_generation
                || (state & kSignalReceivedBit) == 0
                || (state & kTeardownBit) != 0) {
                return;
            }
            m_notified = true;
            if (auto callback = std::move(m_onShutdown)) {
                callback();
            }
        })) {
        m_slot = kInvalidSlot;
        m_generation = 0;
        return;
    }
    m_loop = &loop;
    m_watchedFd = channel.readFd;

    slotRelease.active = false;

    struct sigaction action{};
    action.sa_handler = kSlotHandlers[m_slot];
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, SIGTERM);
    sigaddset(&action.sa_mask, SIGINT);
    action.sa_flags = SA_RESTART | SA_RESETHAND;
    if (::sigaction(SIGTERM, &action, &m_oldTerm) == 0) {
        m_installedTerm = true;
    }
    if (::sigaction(SIGINT, &action, &m_oldInt) == 0) {
        m_installedInt = true;
    }
}

ShutdownSignalGuard::~ShutdownSignalGuard()
{
    if (m_slot >= kSignalSlotCount || m_generation == 0) {
        return;
    }

    auto &slotState = g_slotStates[m_slot];
    std::uint64_t state = slotState.load(std::memory_order_acquire);
    while (decodeGeneration(state) == m_generation && (state & kTeardownBit) == 0) {
        if (slotState.compare_exchange_weak(
                state,
                state | kTeardownBit,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            break;
        }
    }

    std::uint64_t dispatched = 0;
    const auto expectedHandler = kSlotHandlers[m_slot];
    if (m_installedTerm) {
        struct sigaction previousTerm{};
        const bool stillInstalled = ::sigaction(SIGTERM, &m_oldTerm, &previousTerm) == 0
            && (previousTerm.sa_flags & SA_SIGINFO) == 0
            && previousTerm.sa_handler == expectedHandler;
        if (!stillInstalled) {
            ++dispatched;
        }
    }
    if (m_installedInt) {
        struct sigaction previousInt{};
        const bool stillInstalled = ::sigaction(SIGINT, &m_oldInt, &previousInt) == 0
            && (previousInt.sa_flags & SA_SIGINFO) == 0
            && previousInt.sa_handler == expectedHandler;
        if (!stillInstalled) {
            ++dispatched;
        }
    }

    if (dispatched != 0) {
        g_slotExpectedCompletions[m_slot].fetch_add(dispatched, std::memory_order_acq_rel);
    }
    state = slotState.load(std::memory_order_acquire);
    while (decodeGeneration(state) == m_generation) {
        if (slotState.compare_exchange_weak(
                state, 0, std::memory_order_acq_rel, std::memory_order_acquire)) {
            break;
        }
    }

    if (m_loop != nullptr && m_watchedFd >= 0) {
        m_loop->removeFd(m_watchedFd);
        m_watchedFd = -1;
        m_loop = nullptr;
    }
    drainChannel(signalChannel().readFd);
}

ShutdownSignalGuard::WriteFn ShutdownSignalGuard::setWriteFnForTesting(WriteFn fn) noexcept
{
    return g_shutdownSignalWriteFn.exchange(fn ? fn : &::write, std::memory_order_acq_rel);
}

ShutdownSignalGuard::BeforeLoadFn ShutdownSignalGuard::setBeforeLoadFnForTesting(BeforeLoadFn fn) noexcept
{
    return g_shutdownSignalBeforeLoadFn.exchange(fn, std::memory_order_acq_rel);
}

ShutdownSignalGuard::BeforeClaimFn ShutdownSignalGuard::setBeforeClaimFnForTesting(BeforeClaimFn fn) noexcept
{
    return g_shutdownSignalBeforeClaimFn.exchange(fn, std::memory_order_acq_rel);
}
