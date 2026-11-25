#include "app/ShutdownSignalGuard.h"

#include <QObject>
#include <QSocketNotifier>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <unistd.h>
#include <utility>

namespace {

constexpr std::size_t kSignalSlotCount = 128;
constexpr std::size_t kInvalidSlot = ~std::size_t{0};

constexpr std::uint64_t kSignalReceivedBit = std::uint64_t{1} << 0;
constexpr std::uint64_t kTeardownBit = std::uint64_t{1} << 1;
constexpr std::uint64_t kBothInstalledBit = std::uint64_t{1} << 2;
constexpr std::uint64_t kForcedTerminationBit = std::uint64_t{1} << 3;
constexpr std::uint64_t kInstallingBit = std::uint64_t{1} << 4;
constexpr std::uint64_t kTermInstalledBit = std::uint64_t{1} << 5;
constexpr std::uint64_t kIntInstalledBit = std::uint64_t{1} << 6;
constexpr unsigned kFirstSignalShift = 7;
constexpr unsigned kFirstSignalBits = 2;
constexpr std::uint64_t kFirstSignalNone = 0;
constexpr std::uint64_t kFirstSignalTerm = 1;
constexpr std::uint64_t kFirstSignalInt = 2;
constexpr std::uint64_t kFirstSignalMask = ((std::uint64_t{1} << kFirstSignalBits) - 1) << kFirstSignalShift;
constexpr unsigned kTerminatingShift = kFirstSignalShift + kFirstSignalBits;
constexpr unsigned kTerminatingBits = 7;
constexpr std::uint64_t kMaxTerminatingCount = (std::uint64_t{1} << kTerminatingBits) - 1;
constexpr std::uint64_t kTerminatingUnit = std::uint64_t{1} << kTerminatingShift;
constexpr std::uint64_t kTerminatingMask = kMaxTerminatingCount << kTerminatingShift;
constexpr unsigned kGenerationShift = kTerminatingShift + kTerminatingBits;
constexpr unsigned kGenerationBits = 64 - kGenerationShift;
constexpr std::uint64_t kGenerationMask = (std::uint64_t{1} << kGenerationBits) - 1;

static_assert(kSignalSlotCount > 0);
static_assert(kInvalidSlot >= kSignalSlotCount);
static_assert(kFirstSignalShift == 7);
static_assert(kTerminatingShift == 9);
static_assert(kGenerationShift == 16);
static_assert(kGenerationBits == 48);
static_assert((kSignalReceivedBit & kTeardownBit) == 0);
static_assert(((kSignalReceivedBit | kTeardownBit) & kBothInstalledBit) == 0);
static_assert(((kSignalReceivedBit | kTeardownBit | kBothInstalledBit) & kForcedTerminationBit) == 0);
static_assert(((kSignalReceivedBit | kTeardownBit | kBothInstalledBit | kForcedTerminationBit)
               & kInstallingBit) == 0);
static_assert(((kSignalReceivedBit | kTeardownBit | kBothInstalledBit | kForcedTerminationBit | kInstallingBit)
               & kTermInstalledBit) == 0);
static_assert(((kSignalReceivedBit | kTeardownBit | kBothInstalledBit | kForcedTerminationBit | kInstallingBit
                | kTermInstalledBit)
               & kIntInstalledBit) == 0);
static_assert(((kSignalReceivedBit | kTeardownBit | kBothInstalledBit | kForcedTerminationBit | kInstallingBit
                | kTermInstalledBit | kIntInstalledBit)
               & kFirstSignalMask) == 0);
static_assert(((kSignalReceivedBit | kTeardownBit | kBothInstalledBit | kForcedTerminationBit | kInstallingBit
                | kTermInstalledBit | kIntInstalledBit | kFirstSignalMask)
               & kTerminatingMask) == 0);
static_assert(((kSignalReceivedBit | kTeardownBit | kBothInstalledBit | kForcedTerminationBit | kInstallingBit
                | kTermInstalledBit | kIntInstalledBit | kFirstSignalMask | kTerminatingMask)
               & (kGenerationMask << kGenerationShift)) == 0);

constexpr std::uint64_t encodeActiveState(std::uint64_t generation) noexcept
{
    return generation << kGenerationShift;
}

constexpr std::uint64_t decodeGeneration(std::uint64_t state) noexcept
{
    return state >> kGenerationShift;
}

constexpr std::uint64_t decodeTerminatingCount(std::uint64_t state) noexcept
{
    return (state & kTerminatingMask) >> kTerminatingShift;
}

constexpr std::uint64_t encodeFirstSignal(int sig) noexcept
{
    if (sig == SIGTERM) {
        return kFirstSignalTerm << kFirstSignalShift;
    }
    if (sig == SIGINT) {
        return kFirstSignalInt << kFirstSignalShift;
    }
    return kFirstSignalNone;
}

constexpr int decodeFirstSignal(std::uint64_t state) noexcept
{
    const std::uint64_t code = (state & kFirstSignalMask) >> kFirstSignalShift;
    if (code == kFirstSignalTerm) {
        return SIGTERM;
    }
    if (code == kFirstSignalInt) {
        return SIGINT;
    }
    return 0;
}

constexpr int otherSignalFor(int sig) noexcept
{
    if (sig == SIGTERM) {
        return SIGINT;
    }
    if (sig == SIGINT) {
        return SIGTERM;
    }
    return 0;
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
// Per-slot state word:
// Bit 0: graceful signal received; bit 1: teardown started; bit 2: both signals
// installed; bit 3: forced termination claimed; bit 4: signal installation in
// progress; bit 5: SIGTERM installed; bit 6: SIGINT installed; bits 7..8: first
// delivered signal (0 none, 1 SIGTERM, 2 SIGINT); bits 9..15: active
// forced-termination handlers (at most one); bits 16..63: nonzero guard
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
std::atomic<ShutdownSignalGuard::BeforeTerminateFn> g_shutdownSignalBeforeTerminateFn{nullptr};
std::atomic<ShutdownSignalGuard::RaiseFn> g_shutdownSignalRaiseFn{&::raise};
std::atomic<ShutdownSignalGuard::AfterInstallActionsFn> g_shutdownSignalAfterInstallActionsFn{nullptr};
static_assert(std::atomic<int>::is_always_lock_free);
static_assert(std::atomic<std::size_t>::is_always_lock_free);
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
static_assert(std::atomic<ShutdownSignalGuard::WriteFn>::is_always_lock_free);
static_assert(std::atomic<ShutdownSignalGuard::BeforeLoadFn>::is_always_lock_free);
static_assert(std::atomic<ShutdownSignalGuard::BeforeClaimFn>::is_always_lock_free);
static_assert(std::atomic<ShutdownSignalGuard::BeforeTerminateFn>::is_always_lock_free);
static_assert(std::atomic<ShutdownSignalGuard::RaiseFn>::is_always_lock_free);
static_assert(std::atomic<ShutdownSignalGuard::AfterInstallActionsFn>::is_always_lock_free);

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
    const std::uint64_t activeState = encodeActiveState(generation) | kInstallingBit;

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

bool otherSignalDisarmed(std::size_t slot, int sig) noexcept
{
    const int otherSig = otherSignalFor(sig);
    if (otherSig == 0) {
        return false;
    }
    struct sigaction current{};
    if (::sigaction(otherSig, nullptr, &current) != 0) {
        return false;
    }
    return (current.sa_flags & SA_SIGINFO) != 0 || current.sa_handler != kSlotHandlers[slot];
}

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
    if (initialGeneration == 0) {
        return;
    }
    const std::uint64_t encodedSig = encodeFirstSignal(sig);
    if (encodedSig != 0
        && decodeFirstSignal(state) == 0
        && (state & (kTeardownBit | kForcedTerminationBit)) == 0
        && decodeTerminatingCount(state) == 0) {
        const bool otherInstalled =
            (sig == SIGINT) ? ((state & kTermInstalledBit) != 0) : ((state & kIntInstalledBit) != 0);
        if (!otherInstalled || !otherSignalDisarmed(slot, sig)) {
            while (decodeGeneration(state) == initialGeneration
                   && decodeFirstSignal(state) == 0
                   && (state & (kTeardownBit | kForcedTerminationBit)) == 0
                   && decodeTerminatingCount(state) == 0) {
                const std::uint64_t next = state | encodedSig;
                if (slotState.compare_exchange_weak(
                        state, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
                    state = next;
                    break;
                }
            }
        }
    }
    while (decodeGeneration(state) == initialGeneration && (state & kInstallingBit) != 0) {
        state = slotState.load(std::memory_order_acquire);
    }
    if (decodeGeneration(state) != initialGeneration
        || (state & (kTeardownBit | kForcedTerminationBit)) != 0
        || decodeTerminatingCount(state) != 0) {
        return;
    }
    if (const auto beforeClaimFn = g_shutdownSignalBeforeClaimFn.load(std::memory_order_acquire)) {
        beforeClaimFn();
        state = slotState.load(std::memory_order_acquire);
    }
    for (;;) {
        if (decodeGeneration(state) != initialGeneration
            || (state & (kTeardownBit | kForcedTerminationBit)) != 0
            || decodeTerminatingCount(state) != 0) {
            return;
        }
        bool otherDelivered = false;
        if ((state & kSignalReceivedBit) == 0
            && (state & kBothInstalledBit) != 0
            && otherSignalDisarmed(slot, sig)) {
            state = slotState.load(std::memory_order_acquire);
            if (decodeGeneration(state) != initialGeneration
                || (state & (kTeardownBit | kForcedTerminationBit)) != 0
                || decodeTerminatingCount(state) != 0) {
                return;
            }
            otherDelivered = true;
        }
        if ((state & kSignalReceivedBit) != 0 || otherDelivered) {
            const int firstSig = decodeFirstSignal(state);
            const int fatalSig = (firstSig != 0 && firstSig == sig) ? otherSignalFor(sig) : sig;
            // At most one handler per guard commits to forced termination,
            // leaving kSignalReceivedBit untouched so an unscheduled graceful
            // wake cannot fire from a delayed pipe byte while termination runs.
            if (!slotState.compare_exchange_weak(
                    state,
                    (state | kForcedTerminationBit) + kTerminatingUnit,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                continue;
            }
            if (const auto beforeTerminateFn =
                    g_shutdownSignalBeforeTerminateFn.load(std::memory_order_acquire)) {
                beforeTerminateFn(fatalSig);
            }
            struct sigaction dfl{};
            dfl.sa_handler = SIG_DFL;
            sigemptyset(&dfl.sa_mask);
            ::sigaction(fatalSig, &dfl, nullptr);
            sigset_t unblock{};
            sigemptyset(&unblock);
            sigaddset(&unblock, fatalSig);
            ::pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);
            const auto raiseFn = g_shutdownSignalRaiseFn.load(std::memory_order_acquire);
            (void)raiseFn(fatalSig);
            slotState.fetch_sub(kTerminatingUnit, std::memory_order_acq_rel);
            return;
        }
        const std::uint64_t next =
            state | kSignalReceivedBit | (decodeFirstSignal(state) == 0 ? encodedSig : 0);
        if (slotState.compare_exchange_weak(
                state,
                next,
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

struct InstallFinishGuard {
    std::size_t slot;
    std::uint64_t generation;
    const bool &installedTerm;
    const bool &installedInt;
    bool masked;
    const sigset_t &previousMask;
    bool finished = false;

    void finish() noexcept
    {
        if (finished) {
            return;
        }
        finished = true;
        auto &slotState = g_slotStates[slot];
        std::uint64_t state = slotState.load(std::memory_order_acquire);
        const std::uint64_t installedBits = (installedTerm && installedInt) ? kBothInstalledBit : 0;
        while (decodeGeneration(state) == generation && (state & kInstallingBit) != 0) {
            const std::uint64_t next = (state & ~kInstallingBit) | installedBits;
            if (slotState.compare_exchange_weak(
                    state, next, std::memory_order_acq_rel, std::memory_order_acquire)) {
                break;
            }
        }
        if (masked) {
            ::pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
        }
    }

    ~InstallFinishGuard() noexcept
    {
        finish();
    }
};

} // namespace

ShutdownSignalGuard::ShutdownSignalGuard(QObject *parent, std::function<void()> onShutdown)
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

    m_notifier = new QSocketNotifier(channel.readFd, QSocketNotifier::Read, parent);
    QObject::connect(m_notifier, &QSocketNotifier::activated, m_notifier, [this, readFd = channel.readFd] {
        drainChannel(readFd);
        if (m_notified || m_slot >= kSignalSlotCount) {
            return;
        }
        const std::uint64_t state = g_slotStates[m_slot].load(std::memory_order_acquire);
        if (decodeGeneration(state) != m_generation
            || (state & kSignalReceivedBit) == 0
            || (state & (kTeardownBit | kForcedTerminationBit | kInstallingBit)) != 0
            || decodeTerminatingCount(state) != 0) {
            return;
        }
        m_notified = true;
        if (auto callback = std::move(m_onShutdown)) {
            callback();
        }
    });

    slotRelease.active = false;

    // Block SIGTERM and SIGINT on the constructing thread while installing
    // both actions so neither signal can preempt publication and spin on
    // kInstallingBit on this thread.
    sigset_t installMask{};
    sigemptyset(&installMask);
    sigaddset(&installMask, SIGTERM);
    sigaddset(&installMask, SIGINT);
    sigset_t previousMask{};
    const bool maskedForInstall = ::pthread_sigmask(SIG_BLOCK, &installMask, &previousMask) == 0;
    InstallFinishGuard installFinish{
        m_slot, m_generation, m_installedTerm, m_installedInt, maskedForInstall, previousMask};

    struct sigaction action{};
    action.sa_handler = kSlotHandlers[m_slot];
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, SIGTERM);
    sigaddset(&action.sa_mask, SIGINT);
    action.sa_flags = SA_RESTART | SA_RESETHAND;
    if (::sigaction(SIGTERM, &action, &m_oldTerm) == 0) {
        g_slotStates[m_slot].fetch_or(kTermInstalledBit, std::memory_order_release);
        m_installedTerm = true;
    }
    if (::sigaction(SIGINT, &action, &m_oldInt) == 0) {
        g_slotStates[m_slot].fetch_or(kIntInstalledBit, std::memory_order_release);
        m_installedInt = true;
    }
    if (const auto afterInstallActionsFn =
            g_shutdownSignalAfterInstallActionsFn.load(std::memory_order_acquire)) {
        afterInstallActionsFn();
    }
    installFinish.finish();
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
            state |= kTeardownBit;
            break;
        }
    }
    while (decodeGeneration(state) == m_generation && decodeTerminatingCount(state) != 0) {
        ::sched_yield();
        state = slotState.load(std::memory_order_acquire);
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

ShutdownSignalGuard::BeforeLoadFn ShutdownSignalGuard::setBeforeLoadFnForTesting(BeforeLoadFn fn) noexcept
{
    return g_shutdownSignalBeforeLoadFn.exchange(fn, std::memory_order_acq_rel);
}

ShutdownSignalGuard::BeforeClaimFn ShutdownSignalGuard::setBeforeClaimFnForTesting(BeforeClaimFn fn) noexcept
{
    return g_shutdownSignalBeforeClaimFn.exchange(fn, std::memory_order_acq_rel);
}

ShutdownSignalGuard::BeforeTerminateFn ShutdownSignalGuard::setBeforeTerminateFnForTesting(
    BeforeTerminateFn fn) noexcept
{
    return g_shutdownSignalBeforeTerminateFn.exchange(fn, std::memory_order_acq_rel);
}

ShutdownSignalGuard::RaiseFn ShutdownSignalGuard::setRaiseFnForTesting(RaiseFn fn) noexcept
{
    return g_shutdownSignalRaiseFn.exchange(fn ? fn : &::raise, std::memory_order_acq_rel);
}

ShutdownSignalGuard::AfterInstallActionsFn ShutdownSignalGuard::setAfterInstallActionsFnForTesting(
    AfterInstallActionsFn fn) noexcept
{
    return g_shutdownSignalAfterInstallActionsFn.exchange(fn, std::memory_order_acq_rel);
}
