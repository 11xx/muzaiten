#include "app/ShutdownSignalGuard.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QFile>
#include <QScopeGuard>
#include <QTest>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <memory>
#include <pthread.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

std::atomic<bool> g_hookEntered{false};
std::atomic<bool> g_hookRelease{false};
std::atomic<ssize_t> g_hookResult{0};
std::atomic<int> g_hookErrno{-1};
constexpr std::size_t kQuarantineSlotCount = 128;

std::atomic<bool> g_beforeLoadEntered{false};
std::atomic<bool> g_beforeLoadRelease{false};
std::atomic<int> g_beforeLoadSignal{0};
std::atomic<int> g_beforeLoadPauseSig{0};
std::atomic<int> g_multiBeforeLoadSignal{0};
std::atomic<int> g_multiBeforeLoadEntered{0};
std::array<std::atomic<int>, kQuarantineSlotCount> g_multiBeforeLoadReadFds{};
std::atomic<bool> g_beforeClaimEntered{false};
std::atomic<bool> g_beforeClaimRelease{false};
std::atomic<bool> g_beforeTerminateEntered{false};
std::atomic<bool> g_beforeTerminateRelease{false};
std::atomic<int> g_beforeTerminateSignal{0};
std::atomic<int> g_beforeTerminatePauseSig{0};
std::atomic<int> g_beforeTerminateCount{0};
std::atomic<bool> g_teardownStarted{false};
std::atomic<bool> g_teardownFinished{false};
std::atomic<bool> g_raiseCalled{false};
std::atomic<int> g_raiseSignal{0};
std::atomic<bool> g_raiseSawDefaultHandler{false};
std::atomic<bool> g_raiseSawUnblockedSignal{false};
std::atomic<bool> g_raiseSawTeardownIncomplete{false};
std::atomic<bool> g_afterInstallEntered{false};
std::atomic<bool> g_afterInstallRelease{false};
std::atomic<bool> g_afterInstallSawBothBlocked{false};
std::atomic<bool> g_beforeLoadSecondEntered{false};
std::atomic<bool> g_installWorkerReturned{false};
std::atomic<bool> g_installWorker1Returned{false};
std::atomic<bool> g_installWorker1Joined{false};
static_assert(std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<int>::is_always_lock_free);

ssize_t pausedWriteHook(int fd, const void *buf, size_t count)
{
    g_hookEntered.store(true, std::memory_order_release);
    while (!g_hookRelease.load(std::memory_order_acquire)) {
    }
    const ssize_t result = ::write(fd, buf, count);
    g_hookErrno.store(result < 0 ? errno : 0, std::memory_order_release);
    g_hookResult.store(result, std::memory_order_release);
    return result;
}

void pausedBeforeLoadHook(int sig)
{
    g_beforeLoadSignal.store(sig, std::memory_order_release);
    g_beforeLoadEntered.store(true, std::memory_order_release);
    while (!g_beforeLoadRelease.load(std::memory_order_acquire)) {
    }
}

void pausedBeforeLoadForSigHook(int sig)
{
    if (sig != g_beforeLoadPauseSig.load(std::memory_order_acquire)) {
        return;
    }
    g_beforeLoadSignal.store(sig, std::memory_order_release);
    g_beforeLoadEntered.store(true, std::memory_order_release);
    while (!g_beforeLoadRelease.load(std::memory_order_acquire)) {
    }
}

void pausedFirstObserveSecondBeforeLoadHook(int sig)
{
    if (sig == g_beforeLoadPauseSig.load(std::memory_order_acquire)) {
        g_beforeLoadSignal.store(sig, std::memory_order_release);
        g_beforeLoadEntered.store(true, std::memory_order_release);
        while (!g_beforeLoadRelease.load(std::memory_order_acquire)) {
        }
        return;
    }
    g_beforeLoadSecondEntered.store(true, std::memory_order_release);
}

void observeBeforeLoadHook(int sig)
{
    g_beforeLoadSignal.store(sig, std::memory_order_release);
    g_beforeLoadEntered.store(true, std::memory_order_release);
}

void pausedAfterInstallActionsHook()
{
    sigset_t mask{};
    sigemptyset(&mask);
    const bool bothBlocked = ::pthread_sigmask(SIG_SETMASK, nullptr, &mask) == 0
        && sigismember(&mask, SIGTERM) == 1
        && sigismember(&mask, SIGINT) == 1;
    g_afterInstallSawBothBlocked.store(bothBlocked, std::memory_order_release);
    g_afterInstallEntered.store(true, std::memory_order_release);
    while (!g_afterInstallRelease.load(std::memory_order_acquire)) {
    }
}

void multiPausedBeforeLoadHook(int sig)
{
    const int targetSig = g_multiBeforeLoadSignal.load(std::memory_order_acquire);
    if (targetSig != 0 && sig != targetSig) {
        return;
    }
    const int index = g_multiBeforeLoadEntered.fetch_add(1, std::memory_order_acq_rel);
    if (index < 0 || static_cast<std::size_t>(index) >= kQuarantineSlotCount) {
        return;
    }
    const int readFd = g_multiBeforeLoadReadFds[static_cast<std::size_t>(index)].load(std::memory_order_acquire);
    if (readFd < 0) {
        return;
    }
    char byte = 0;
    for (;;) {
        const ssize_t n = ::read(readFd, &byte, 1);
        if (n > 0) {
            break;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
}

void pausedBeforeClaimHook()
{
    g_beforeClaimEntered.store(true, std::memory_order_release);
    while (!g_beforeClaimRelease.load(std::memory_order_acquire)) {
    }
}

void pausedBeforeTerminateHook(int sig)
{
    g_beforeTerminateCount.fetch_add(1, std::memory_order_acq_rel);
    g_beforeTerminateSignal.store(sig, std::memory_order_release);
    g_beforeTerminateEntered.store(true, std::memory_order_release);
    while (!g_beforeTerminateRelease.load(std::memory_order_acquire)) {
    }
}

void pausedBeforeTerminateForSigHook(int sig)
{
    g_beforeTerminateCount.fetch_add(1, std::memory_order_acq_rel);
    if (sig != g_beforeTerminatePauseSig.load(std::memory_order_acquire)) {
        return;
    }
    g_beforeTerminateSignal.store(sig, std::memory_order_release);
    g_beforeTerminateEntered.store(true, std::memory_order_release);
    while (!g_beforeTerminateRelease.load(std::memory_order_acquire)) {
    }
}

int inspectingRaiseHook(int sig)
{
    g_raiseSignal.store(sig, std::memory_order_release);
    struct sigaction current{};
    const bool defaultHandler = ::sigaction(sig, nullptr, &current) == 0 && current.sa_handler == SIG_DFL;
    g_raiseSawDefaultHandler.store(defaultHandler, std::memory_order_release);
    sigset_t mask{};
    sigemptyset(&mask);
    const bool unblocked = ::pthread_sigmask(SIG_SETMASK, nullptr, &mask) == 0 && sigismember(&mask, sig) == 0;
    g_raiseSawUnblockedSignal.store(unblocked, std::memory_order_release);
    g_raiseSawTeardownIncomplete.store(!g_teardownFinished.load(std::memory_order_acquire), std::memory_order_release);
    g_raiseCalled.store(true, std::memory_order_release);
    return 0;
}

void sentinelSignalHandler(int)
{
}

void verifyRestoredAction(int sig, const struct sigaction &expected, int expectedMaskedSig, int expectedUnmaskedSig)
{
    struct sigaction restored{};
    QCOMPARE(::sigaction(sig, nullptr, &restored), 0);
    QVERIFY(restored.sa_handler == expected.sa_handler);
    QCOMPARE(restored.sa_flags, expected.sa_flags);
    QCOMPARE(sigismember(&restored.sa_mask, expectedMaskedSig), 1);
    QCOMPARE(sigismember(&restored.sa_mask, expectedUnmaskedSig), 0);
}

int runSignalTerminationChild(int argc, char **argv, int firstSig, int secondSig, bool waitForCallback)
{
    QCoreApplication app(argc, argv);
    sigset_t unblock{};
    sigemptyset(&unblock);
    sigaddset(&unblock, SIGTERM);
    sigaddset(&unblock, SIGINT);
    ::pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);

    int calls = 0;
    ShutdownSignalGuard guard(&app, [&] { ++calls; });
    ::raise(firstSig);
    if (waitForCallback) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (calls == 0 && std::chrono::steady_clock::now() < deadline) {
            app.processEvents(QEventLoop::AllEvents, 50);
        }
        if (calls != 1) {
            return 2;
        }
    }
    ::raise(secondSig);
    return 3;
}

int runTeardownContentionChild(int argc, char **argv, int firstSig, int secondSig)
{
    QCoreApplication app(argc, argv);
    sigset_t both{};
    sigemptyset(&both);
    sigaddset(&both, SIGTERM);
    sigaddset(&both, SIGINT);
    ::pthread_sigmask(SIG_UNBLOCK, &both, nullptr);

    int calls = 0;
    auto guard = std::make_unique<ShutdownSignalGuard>(&app, [&] { ++calls; });
    ::raise(firstSig);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (calls == 0 && std::chrono::steady_clock::now() < deadline) {
        app.processEvents(QEventLoop::AllEvents, 50);
    }
    if (calls != 1) {
        return 2;
    }

    ::pthread_sigmask(SIG_BLOCK, &both, nullptr);

    g_beforeTerminateEntered.store(false, std::memory_order_release);
    g_beforeTerminateRelease.store(false, std::memory_order_release);
    g_beforeTerminateSignal.store(0, std::memory_order_release);
    g_teardownStarted.store(false, std::memory_order_release);
    g_teardownFinished.store(false, std::memory_order_release);

    ShutdownSignalGuard::setBeforeTerminateFnForTesting(&pausedBeforeTerminateHook);

    std::thread worker([secondSig] {
        sigset_t unblockSecond{};
        sigemptyset(&unblockSecond);
        sigaddset(&unblockSecond, secondSig);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockSecond, nullptr);
        ::pthread_kill(::pthread_self(), secondSig);
    });

    const auto hookDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!g_beforeTerminateEntered.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < hookDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!g_beforeTerminateEntered.load(std::memory_order_acquire)
        || g_beforeTerminateSignal.load(std::memory_order_acquire) != secondSig) {
        ::_exit(4);
    }

    std::thread releaser([] {
        while (!g_teardownStarted.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        if (g_teardownFinished.load(std::memory_order_acquire)) {
            ::_exit(5);
        }
        g_beforeTerminateRelease.store(true, std::memory_order_release);
    });

    g_teardownStarted.store(true, std::memory_order_release);
    guard.reset();
    g_teardownFinished.store(true, std::memory_order_release);

    int guard2Calls = 0;
    ShutdownSignalGuard secondGuard(&app, [&] { ++guard2Calls; });
    releaser.join();
    worker.join();
    ::_exit(6);
}

int runOverlappingCrossSignalChild(int argc, char **argv, int firstSig, int secondSig)
{
    QCoreApplication app(argc, argv);
    sigset_t both{};
    sigemptyset(&both);
    sigaddset(&both, SIGTERM);
    sigaddset(&both, SIGINT);
    ::pthread_sigmask(SIG_BLOCK, &both, nullptr);

    int calls = 0;
    ShutdownSignalGuard guard(&app, [&] { ++calls; });

    g_beforeLoadPauseSig.store(firstSig, std::memory_order_release);
    g_beforeLoadEntered.store(false, std::memory_order_release);
    g_beforeLoadRelease.store(false, std::memory_order_release);
    g_beforeLoadSignal.store(0, std::memory_order_release);
    ShutdownSignalGuard::setBeforeLoadFnForTesting(&pausedBeforeLoadForSigHook);

    std::thread worker([firstSig] {
        sigset_t unblockFirst{};
        sigemptyset(&unblockFirst);
        sigaddset(&unblockFirst, firstSig);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockFirst, nullptr);
        ::pthread_kill(::pthread_self(), firstSig);
    });

    const auto hookDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!g_beforeLoadEntered.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < hookDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!g_beforeLoadEntered.load(std::memory_order_acquire)
        || g_beforeLoadSignal.load(std::memory_order_acquire) != firstSig) {
        ::_exit(4);
    }

    // Keep the first signal paused before its first state load while raising
    // the second cross-signal on another thread. Forced termination must occur
    // synchronously with secondSig before raise() returns.
    sigset_t unblockSecond{};
    sigemptyset(&unblockSecond);
    sigaddset(&unblockSecond, secondSig);
    ::pthread_sigmask(SIG_UNBLOCK, &unblockSecond, nullptr);
    ::raise(secondSig);

    ::_exit(5);
}

void pumpChildEvents(QCoreApplication &app, std::chrono::milliseconds duration)
{
    const auto end = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < end) {
        app.processEvents(QEventLoop::AllEvents, 10);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    app.processEvents(QEventLoop::AllEvents, 10);
}

int runOverlappingResumeBeforeTerminateChild(int argc, char **argv, int firstSig, int secondSig)
{
    QCoreApplication app(argc, argv);
    sigset_t both{};
    sigemptyset(&both);
    sigaddset(&both, SIGTERM);
    sigaddset(&both, SIGINT);
    ::pthread_sigmask(SIG_BLOCK, &both, nullptr);

    int calls = 0;
    ShutdownSignalGuard guard(&app, [&] { ++calls; });

    g_beforeLoadPauseSig.store(firstSig, std::memory_order_release);
    g_beforeLoadEntered.store(false, std::memory_order_release);
    g_beforeLoadRelease.store(false, std::memory_order_release);
    g_beforeLoadSignal.store(0, std::memory_order_release);
    g_beforeTerminatePauseSig.store(secondSig, std::memory_order_release);
    g_beforeTerminateEntered.store(false, std::memory_order_release);
    g_beforeTerminateRelease.store(false, std::memory_order_release);
    g_beforeTerminateSignal.store(0, std::memory_order_release);
    g_beforeTerminateCount.store(0, std::memory_order_release);

    ShutdownSignalGuard::setBeforeLoadFnForTesting(&pausedBeforeLoadForSigHook);
    ShutdownSignalGuard::setBeforeTerminateFnForTesting(&pausedBeforeTerminateForSigHook);

    std::thread worker1([firstSig] {
        sigset_t unblockFirst{};
        sigemptyset(&unblockFirst);
        sigaddset(&unblockFirst, firstSig);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockFirst, nullptr);
        ::pthread_kill(::pthread_self(), firstSig);
    });

    const auto loadDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!g_beforeLoadEntered.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < loadDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!g_beforeLoadEntered.load(std::memory_order_acquire)
        || g_beforeLoadSignal.load(std::memory_order_acquire) != firstSig) {
        ::_exit(2);
    }

    std::thread worker2([secondSig] {
        sigset_t unblockSecond{};
        sigemptyset(&unblockSecond);
        sigaddset(&unblockSecond, secondSig);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockSecond, nullptr);
        ::pthread_kill(::pthread_self(), secondSig);
    });

    const auto terminateDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!g_beforeTerminateEntered.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < terminateDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!g_beforeTerminateEntered.load(std::memory_order_acquire)
        || g_beforeTerminateSignal.load(std::memory_order_acquire) != secondSig) {
        ::_exit(3);
    }

    // Resume the first handler while the second handler holds the committed
    // forced-termination claim. The first handler must exit without raising
    // firstSig or scheduling a graceful wake, leaving secondSig to terminate
    // the process once released.
    g_beforeLoadRelease.store(true, std::memory_order_release);
    worker1.join();

    if (g_beforeTerminateCount.load(std::memory_order_acquire) != 1) {
        ::_exit(4);
    }
    pumpChildEvents(app, std::chrono::milliseconds(50));
    if (calls != 0) {
        ::_exit(5);
    }

    g_beforeTerminateRelease.store(true, std::memory_order_release);
    worker2.join();
    ::_exit(6);
}

int runDelayedWriteDuringForcedTerminationChild(int argc, char **argv, int firstSig, int secondSig)
{
    QCoreApplication app(argc, argv);
    sigset_t both{};
    sigemptyset(&both);
    sigaddset(&both, SIGTERM);
    sigaddset(&both, SIGINT);
    ::pthread_sigmask(SIG_BLOCK, &both, nullptr);

    g_hookEntered.store(false, std::memory_order_release);
    g_hookRelease.store(false, std::memory_order_release);
    g_hookResult.store(0, std::memory_order_release);
    g_hookErrno.store(-1, std::memory_order_release);
    g_beforeLoadPauseSig.store(firstSig, std::memory_order_release);
    g_beforeLoadEntered.store(false, std::memory_order_release);
    g_beforeLoadRelease.store(false, std::memory_order_release);
    g_beforeLoadSignal.store(0, std::memory_order_release);
    g_beforeTerminatePauseSig.store(secondSig, std::memory_order_release);
    g_beforeTerminateEntered.store(false, std::memory_order_release);
    g_beforeTerminateRelease.store(false, std::memory_order_release);
    g_beforeTerminateSignal.store(0, std::memory_order_release);
    g_beforeTerminateCount.store(0, std::memory_order_release);

    int guard1Calls = 0;
    auto guard1 = std::make_unique<ShutdownSignalGuard>(&app, [&] { ++guard1Calls; });
    ShutdownSignalGuard::setWriteFnForTesting(&pausedWriteHook);

    std::thread retiredWriter([firstSig] {
        sigset_t unblockFirst{};
        sigemptyset(&unblockFirst);
        sigaddset(&unblockFirst, firstSig);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockFirst, nullptr);
        ::pthread_kill(::pthread_self(), firstSig);
    });

    const auto writeDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!g_hookEntered.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < writeDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!g_hookEntered.load(std::memory_order_acquire)) {
        ::_exit(2);
    }

    guard1.reset();
    ShutdownSignalGuard::setWriteFnForTesting(nullptr);

    int guard2Calls = 0;
    ShutdownSignalGuard guard2(&app, [&] { ++guard2Calls; });

    ShutdownSignalGuard::setBeforeLoadFnForTesting(&pausedBeforeLoadForSigHook);
    ShutdownSignalGuard::setBeforeTerminateFnForTesting(&pausedBeforeTerminateForSigHook);

    std::thread worker1([firstSig] {
        sigset_t unblockFirst{};
        sigemptyset(&unblockFirst);
        sigaddset(&unblockFirst, firstSig);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockFirst, nullptr);
        ::pthread_kill(::pthread_self(), firstSig);
    });

    const auto loadDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!g_beforeLoadEntered.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < loadDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!g_beforeLoadEntered.load(std::memory_order_acquire)
        || g_beforeLoadSignal.load(std::memory_order_acquire) != firstSig) {
        ::_exit(3);
    }

    std::thread worker2([secondSig] {
        sigset_t unblockSecond{};
        sigemptyset(&unblockSecond);
        sigaddset(&unblockSecond, secondSig);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockSecond, nullptr);
        ::pthread_kill(::pthread_self(), secondSig);
    });

    const auto terminateDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!g_beforeTerminateEntered.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < terminateDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!g_beforeTerminateEntered.load(std::memory_order_acquire)
        || g_beforeTerminateSignal.load(std::memory_order_acquire) != secondSig) {
        ::_exit(4);
    }

    pumpChildEvents(app, std::chrono::milliseconds(30));
    if (guard1Calls != 0 || guard2Calls != 0) {
        ::_exit(5);
    }

    // Complete the retired guard's delayed pipe write while the successor has
    // committed to forced termination. Pumping the event loop must leave the
    // successor's graceful shutdown callback uninvoked.
    g_hookRelease.store(true, std::memory_order_release);
    retiredWriter.join();
    if (g_hookResult.load(std::memory_order_acquire) != 1
        || g_hookErrno.load(std::memory_order_acquire) != 0) {
        ::_exit(6);
    }

    pumpChildEvents(app, std::chrono::milliseconds(50));
    if (guard1Calls != 0 || guard2Calls != 0) {
        ::_exit(7);
    }

    g_beforeTerminateRelease.store(true, std::memory_order_release);
    worker2.join();
    ::_exit(8);
}

int runInstallOverlapChild(
    int argc, char **argv, int firstSig, int secondSig, bool releaseFirstAfterTerminateClaim)
{
    QCoreApplication app(argc, argv);
    sigset_t both{};
    sigemptyset(&both);
    sigaddset(&both, SIGTERM);
    sigaddset(&both, SIGINT);
    ::pthread_sigmask(SIG_BLOCK, &both, nullptr);

    g_afterInstallEntered.store(false, std::memory_order_release);
    g_afterInstallRelease.store(false, std::memory_order_release);
    g_afterInstallSawBothBlocked.store(false, std::memory_order_release);
    g_beforeLoadPauseSig.store(firstSig, std::memory_order_release);
    g_beforeLoadEntered.store(false, std::memory_order_release);
    g_beforeLoadRelease.store(false, std::memory_order_release);
    g_beforeLoadSignal.store(0, std::memory_order_release);
    g_beforeLoadSecondEntered.store(false, std::memory_order_release);
    g_installWorkerReturned.store(false, std::memory_order_release);
    g_installWorker1Joined.store(false, std::memory_order_release);
    g_beforeTerminatePauseSig.store(secondSig, std::memory_order_release);
    g_beforeTerminateEntered.store(false, std::memory_order_release);
    g_beforeTerminateRelease.store(false, std::memory_order_release);
    g_beforeTerminateSignal.store(0, std::memory_order_release);
    g_beforeTerminateCount.store(0, std::memory_order_release);

    ShutdownSignalGuard::setAfterInstallActionsFnForTesting(&pausedAfterInstallActionsHook);
    ShutdownSignalGuard::setBeforeLoadFnForTesting(&pausedFirstObserveSecondBeforeLoadHook);
    if (releaseFirstAfterTerminateClaim) {
        ShutdownSignalGuard::setBeforeTerminateFnForTesting(&pausedBeforeTerminateForSigHook);
    }

    std::thread driver([firstSig, secondSig, releaseFirstAfterTerminateClaim] {
        const auto afterInstallDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!g_afterInstallEntered.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < afterInstallDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!g_afterInstallEntered.load(std::memory_order_acquire)
            || !g_afterInstallSawBothBlocked.load(std::memory_order_acquire)) {
            ::_exit(2);
        }

        std::thread worker1([firstSig] {
            sigset_t unblockFirst{};
            sigemptyset(&unblockFirst);
            sigaddset(&unblockFirst, firstSig);
            ::pthread_sigmask(SIG_UNBLOCK, &unblockFirst, nullptr);
            ::pthread_kill(::pthread_self(), firstSig);
        });

        const auto firstDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!g_beforeLoadEntered.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < firstDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!g_beforeLoadEntered.load(std::memory_order_acquire)
            || g_beforeLoadSignal.load(std::memory_order_acquire) != firstSig) {
            ::_exit(3);
        }

        std::thread worker2([secondSig] {
            sigset_t unblockSecond{};
            sigemptyset(&unblockSecond);
            sigaddset(&unblockSecond, secondSig);
            ::pthread_sigmask(SIG_UNBLOCK, &unblockSecond, nullptr);
            ::pthread_kill(::pthread_self(), secondSig);
            g_installWorkerReturned.store(true, std::memory_order_release);
        });

        const auto secondDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!g_beforeLoadSecondEntered.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < secondDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!g_beforeLoadSecondEntered.load(std::memory_order_acquire)) {
            ::_exit(4);
        }

        // While installation is still unpublished, the second signal must wait
        // rather than claiming graceful shutdown or terminating early.
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        if (g_installWorkerReturned.load(std::memory_order_acquire)) {
            ::_exit(5);
        }
        if (releaseFirstAfterTerminateClaim
            && g_beforeTerminateEntered.load(std::memory_order_acquire)) {
            ::_exit(6);
        }

        g_afterInstallRelease.store(true, std::memory_order_release);

        if (releaseFirstAfterTerminateClaim) {
            worker1.join();
            g_installWorker1Joined.store(true, std::memory_order_release);
            worker2.join();
        } else {
            worker2.join();
            ::_exit(7);
        }
    });

    int calls = 0;
    ShutdownSignalGuard guard(&app, [&] { ++calls; });

    if (releaseFirstAfterTerminateClaim) {
        const auto terminateDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!g_beforeTerminateEntered.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < terminateDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!g_beforeTerminateEntered.load(std::memory_order_acquire)
            || g_beforeTerminateSignal.load(std::memory_order_acquire) != secondSig) {
            ::_exit(7);
        }

        g_beforeLoadRelease.store(true, std::memory_order_release);

        const auto joinDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!g_installWorker1Joined.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < joinDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!g_installWorker1Joined.load(std::memory_order_acquire)) {
            ::_exit(8);
        }
        if (g_beforeTerminateCount.load(std::memory_order_acquire) != 1) {
            ::_exit(9);
        }

        pumpChildEvents(app, std::chrono::milliseconds(50));
        if (calls != 0) {
            ::_exit(10);
        }

        g_beforeTerminateRelease.store(true, std::memory_order_release);
        driver.join();
        ::_exit(11);
    }

    const auto waitDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < waitDeadline) {
        app.processEvents(QEventLoop::AllEvents, 10);
        if (calls != 0) {
            ::_exit(8);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ::_exit(9);
}

int runInstallOverlapUnpausedChild(int argc, char **argv, int firstSig, int secondSig)
{
    QCoreApplication app(argc, argv);
    sigset_t both{};
    sigemptyset(&both);
    sigaddset(&both, SIGTERM);
    sigaddset(&both, SIGINT);
    ::pthread_sigmask(SIG_BLOCK, &both, nullptr);

    g_afterInstallEntered.store(false, std::memory_order_release);
    g_afterInstallRelease.store(false, std::memory_order_release);
    g_afterInstallSawBothBlocked.store(false, std::memory_order_release);
    g_installWorkerReturned.store(false, std::memory_order_release);
    g_installWorker1Returned.store(false, std::memory_order_release);

    ShutdownSignalGuard::setAfterInstallActionsFnForTesting(&pausedAfterInstallActionsHook);

    std::thread driver([firstSig, secondSig] {
        const auto afterInstallDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!g_afterInstallEntered.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < afterInstallDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!g_afterInstallEntered.load(std::memory_order_acquire)
            || !g_afterInstallSawBothBlocked.load(std::memory_order_acquire)) {
            ::_exit(2);
        }

        struct sigaction installedFirst{};
        struct sigaction installedSecond{};
        if (::sigaction(firstSig, nullptr, &installedFirst) != 0
            || ::sigaction(secondSig, nullptr, &installedSecond) != 0
            || (installedFirst.sa_flags & SA_SIGINFO) != 0
            || (installedSecond.sa_flags & SA_SIGINFO) != 0
            || installedFirst.sa_handler == SIG_DFL
            || installedFirst.sa_handler != installedSecond.sa_handler) {
            ::_exit(3);
        }

        std::thread worker1([firstSig] {
            sigset_t unblockFirst{};
            sigemptyset(&unblockFirst);
            sigaddset(&unblockFirst, firstSig);
            ::pthread_sigmask(SIG_UNBLOCK, &unblockFirst, nullptr);
            ::pthread_kill(::pthread_self(), firstSig);
            g_installWorker1Returned.store(true, std::memory_order_release);
        });

        const auto firstResetDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        struct sigaction currentFirst{};
        bool firstReset = false;
        while (std::chrono::steady_clock::now() < firstResetDeadline) {
            if (::sigaction(firstSig, nullptr, &currentFirst) == 0
                && (currentFirst.sa_flags & SA_SIGINFO) == 0
                && currentFirst.sa_handler == SIG_DFL) {
                firstReset = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        if (!firstReset) {
            ::_exit(4);
        }

        struct sigaction currentSecond{};
        if (::sigaction(secondSig, nullptr, &currentSecond) != 0
            || (currentSecond.sa_flags & SA_SIGINFO) != 0
            || currentSecond.sa_handler != installedSecond.sa_handler) {
            ::_exit(5);
        }

        std::thread worker2([secondSig] {
            sigset_t unblockSecond{};
            sigemptyset(&unblockSecond);
            sigaddset(&unblockSecond, secondSig);
            ::pthread_sigmask(SIG_UNBLOCK, &unblockSecond, nullptr);
            ::pthread_kill(::pthread_self(), secondSig);
            g_installWorkerReturned.store(true, std::memory_order_release);
        });

        const auto secondResetDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        bool secondReset = false;
        while (std::chrono::steady_clock::now() < secondResetDeadline) {
            if (::sigaction(secondSig, nullptr, &currentSecond) == 0
                && (currentSecond.sa_flags & SA_SIGINFO) == 0
                && currentSecond.sa_handler == SIG_DFL) {
                secondReset = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        if (!secondReset) {
            ::_exit(6);
        }

        // While installation stays unpublished, both unpaused handlers must
        // wait rather than claiming graceful shutdown or terminating early.
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        if (g_installWorker1Returned.load(std::memory_order_acquire)
            || g_installWorkerReturned.load(std::memory_order_acquire)) {
            ::_exit(7);
        }

        g_afterInstallRelease.store(true, std::memory_order_release);
        worker1.join();
        worker2.join();
        ::_exit(8);
    });

    int calls = 0;
    ShutdownSignalGuard guard(&app, [&] { ++calls; });

    const auto waitDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < waitDeadline) {
        app.processEvents(QEventLoop::AllEvents, 10);
        if (calls != 0) {
            ::_exit(9);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ::_exit(10);
}

int runInstallOverlapSecondPausedChild(int argc, char **argv, int firstSig, int secondSig)
{
    QCoreApplication app(argc, argv);
    sigset_t both{};
    sigemptyset(&both);
    sigaddset(&both, SIGTERM);
    sigaddset(&both, SIGINT);
    ::pthread_sigmask(SIG_BLOCK, &both, nullptr);

    g_afterInstallEntered.store(false, std::memory_order_release);
    g_afterInstallRelease.store(false, std::memory_order_release);
    g_afterInstallSawBothBlocked.store(false, std::memory_order_release);
    g_beforeLoadPauseSig.store(secondSig, std::memory_order_release);
    g_beforeLoadEntered.store(false, std::memory_order_release);
    g_beforeLoadRelease.store(false, std::memory_order_release);
    g_beforeLoadSignal.store(0, std::memory_order_release);
    g_beforeLoadSecondEntered.store(false, std::memory_order_release);
    g_installWorker1Returned.store(false, std::memory_order_release);

    ShutdownSignalGuard::setAfterInstallActionsFnForTesting(&pausedAfterInstallActionsHook);
    ShutdownSignalGuard::setBeforeLoadFnForTesting(&pausedFirstObserveSecondBeforeLoadHook);

    std::thread driver([firstSig, secondSig] {
        const auto afterInstallDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!g_afterInstallEntered.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < afterInstallDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!g_afterInstallEntered.load(std::memory_order_acquire)
            || !g_afterInstallSawBothBlocked.load(std::memory_order_acquire)) {
            ::_exit(2);
        }

        std::thread worker1([firstSig] {
            sigset_t unblockFirst{};
            sigemptyset(&unblockFirst);
            sigaddset(&unblockFirst, firstSig);
            ::pthread_sigmask(SIG_UNBLOCK, &unblockFirst, nullptr);
            ::pthread_kill(::pthread_self(), firstSig);
            g_installWorker1Returned.store(true, std::memory_order_release);
        });

        const auto firstDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!g_beforeLoadSecondEntered.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < firstDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!g_beforeLoadSecondEntered.load(std::memory_order_acquire)) {
            ::_exit(3);
        }

        // Allow the unpaused first handler to record firstSignal and enter the
        // install wait loop while verifying it does not exit prematurely.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (g_installWorker1Returned.load(std::memory_order_acquire)) {
            ::_exit(4);
        }

        std::thread worker2([secondSig] {
            sigset_t unblockSecond{};
            sigemptyset(&unblockSecond);
            sigaddset(&unblockSecond, secondSig);
            ::pthread_sigmask(SIG_UNBLOCK, &unblockSecond, nullptr);
            ::pthread_kill(::pthread_self(), secondSig);
        });

        const auto secondDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!g_beforeLoadEntered.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < secondDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!g_beforeLoadEntered.load(std::memory_order_acquire)
            || g_beforeLoadSignal.load(std::memory_order_acquire) != secondSig) {
            ::_exit(5);
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (g_installWorker1Returned.load(std::memory_order_acquire)) {
            ::_exit(6);
        }

        // Publish installation while keeping the second signal paused before
        // its first state load. The first handler must terminate synchronously
        // with secondSig rather than firstSig.
        g_afterInstallRelease.store(true, std::memory_order_release);
        worker1.join();
        ::_exit(7);
    });

    int calls = 0;
    ShutdownSignalGuard guard(&app, [&] { ++calls; });

    const auto waitDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < waitDeadline) {
        app.processEvents(QEventLoop::AllEvents, 10);
        if (calls != 0) {
            ::_exit(8);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ::_exit(9);
}

int runOverlappingCrossSignalSecondPausedChild(int argc, char **argv, int firstSig, int secondSig)
{
    QCoreApplication app(argc, argv);
    sigset_t both{};
    sigemptyset(&both);
    sigaddset(&both, SIGTERM);
    sigaddset(&both, SIGINT);
    ::pthread_sigmask(SIG_BLOCK, &both, nullptr);

    int calls = 0;
    ShutdownSignalGuard guard(&app, [&] { ++calls; });

    g_beforeLoadPauseSig.store(secondSig, std::memory_order_release);
    g_beforeLoadEntered.store(false, std::memory_order_release);
    g_beforeLoadRelease.store(false, std::memory_order_release);
    g_beforeLoadSignal.store(0, std::memory_order_release);
    g_beforeClaimEntered.store(false, std::memory_order_release);
    g_beforeClaimRelease.store(false, std::memory_order_release);
    g_installWorker1Returned.store(false, std::memory_order_release);

    ShutdownSignalGuard::setBeforeLoadFnForTesting(&pausedBeforeLoadForSigHook);
    ShutdownSignalGuard::setBeforeClaimFnForTesting(&pausedBeforeClaimHook);

    std::thread worker1([firstSig] {
        sigset_t unblockFirst{};
        sigemptyset(&unblockFirst);
        sigaddset(&unblockFirst, firstSig);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockFirst, nullptr);
        ::pthread_kill(::pthread_self(), firstSig);
        g_installWorker1Returned.store(true, std::memory_order_release);
    });

    const auto claimDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!g_beforeClaimEntered.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < claimDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!g_beforeClaimEntered.load(std::memory_order_acquire)) {
        ::_exit(2);
    }

    std::thread worker2([secondSig] {
        sigset_t unblockSecond{};
        sigemptyset(&unblockSecond);
        sigaddset(&unblockSecond, secondSig);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockSecond, nullptr);
        ::pthread_kill(::pthread_self(), secondSig);
    });

    const auto loadDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!g_beforeLoadEntered.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < loadDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!g_beforeLoadEntered.load(std::memory_order_acquire)
        || g_beforeLoadSignal.load(std::memory_order_acquire) != secondSig) {
        ::_exit(3);
    }

    // Resume the first handler while keeping the second signal paused before
    // its first state load. The first handler must observe the disarmed second
    // signal and terminate synchronously with secondSig.
    g_beforeClaimRelease.store(true, std::memory_order_release);

    const auto waitDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < waitDeadline) {
        app.processEvents(QEventLoop::AllEvents, 10);
        if (calls != 0) {
            ::_exit(4);
        }
        if (g_installWorker1Returned.load(std::memory_order_acquire)) {
            ::_exit(5);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ::_exit(6);
}

int waitForChildTermination(const char *mode)
{
    const QByteArray exe = QFile::encodeName(QCoreApplication::applicationFilePath());
    const pid_t pid = ::fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        ::setenv("MUZAITEN_SIGNAL_GUARD_CHILD_MODE", mode, 1);
        char *const args[] = {const_cast<char *>(exe.constData()), nullptr};
        ::execv(exe.constData(), args);
        ::_exit(127);
    }

    int status = 0;
    pid_t waited = -1;
    do {
        waited = ::waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return waited == pid ? status : -1;
}

} // namespace

class ShutdownSignalGuardTest final : public QObject {
    Q_OBJECT

private:
    enum class DelayedWriteOrder {
        ReleaseBeforeSecondGuard,
        ReleaseAfterSecondGuard,
        ReleaseAfterSecondGuardSignal,
    };

    enum class DelayedClaimOrder {
        ReleaseAfterSecondGuard,
        ReleaseAfterSecondGuardSignal,
        ReleaseSecondSignalTermThenIntAfterSecondGuard,
        ReleaseSecondSignalIntThenTermAfterSecondGuard,
    };

    void runDelayedWriteScenario(DelayedWriteOrder order);
    void runDelayedClaimScenario(DelayedClaimOrder order);
    void runDelayedBeforeLoadScenario(int firstSig, int secondSig, bool signalSuccessorFirst, int intermediateGuards);
    void runFullQuarantineScenario(int firstSig, int secondSig);
    void runTeardownWaitsForForcedTerminationScenario(int firstSig, int secondSig);
    void runSingleSignalDuringInstallScenario(int sig);

private slots:
    void concurrentWriteDuringTeardownNeverHitsEbadf();
    void delayedWriteAfterNextGuardInstallNeverWakesIt();
    void delayedWriteAfterNextGuardSignalNeverFiresTwice();
    void delayedClaimAfterNextGuardInstallNeverWakesIt();
    void delayedClaimAfterNextGuardSignalNeverTerminates();
    void delayedSecondSignalAfterNextGuardInstallNeverTerminates();
    void delayedCrossSignalIntThenTermBeforeClaimNeverTerminates();
    void delayedCrossSignalTermThenIntBeforeLoadNeverWakesIdleSuccessor();
    void delayedCrossSignalTermThenIntBeforeLoadNeverTerminatesSignaledSuccessor();
    void delayedCrossSignalIntThenTermBeforeLoadNeverWakesIdleSuccessor();
    void delayedCrossSignalIntThenTermBeforeLoadNeverTerminatesSignaledSuccessor();
    void delayedBeforeLoadSkipsQuarantinedSlotAcrossRingWrap();
    void fullSlotQuarantineRefusesReuseUntilHandlerCompletesTermThenInt();
    void fullSlotQuarantineRefusesReuseUntilHandlerCompletesIntThenTerm();
    void teardownWaitsForInFlightForcedTerminationTermThenInt();
    void teardownWaitsForInFlightForcedTerminationIntThenTerm();
    void singleSigtermDuringInstallInvokesCallbackOnce();
    void singleSigintDuringInstallInvokesCallbackOnce();
    void firstSignalInvokesCallback();
    void callbackMayDestroyGuard();
    void secondSignalRestoresDefaultAndTerminates();
    void secondSigintTerminatesWithSigint();
    void crossSignalTermThenIntTerminatesWithSigint();
    void crossSignalIntThenTermTerminatesWithSigterm();
    void overlappingCrossSignalTermThenIntTerminatesSynchronouslyWithSigint();
    void overlappingCrossSignalIntThenTermTerminatesSynchronouslyWithSigterm();
    void resumedFirstSignalDoesNotOverrideForcedTerminationTermThenInt();
    void resumedFirstSignalDoesNotOverrideForcedTerminationIntThenTerm();
    void retiredDelayedWriteDuringForcedTerminationNeverWakesSuccessorTermThenInt();
    void retiredDelayedWriteDuringForcedTerminationNeverWakesSuccessorIntThenTerm();
    void forcedTerminationDuringTeardownTerminatesSynchronouslyTermThenInt();
    void forcedTerminationDuringTeardownTerminatesSynchronouslyIntThenTerm();
    void installOverlapTermThenIntTerminatesSynchronouslyWithSigint();
    void installOverlapIntThenTermTerminatesSynchronouslyWithSigterm();
    void installOverlapResumeFirstTermThenIntTerminatesWithSigint();
    void installOverlapResumeFirstIntThenTermTerminatesWithSigterm();
    void installOverlapUnpausedTermThenIntTerminatesWithSigint();
    void installOverlapUnpausedIntThenTermTerminatesWithSigterm();
    void installOverlapSecondPausedTermThenIntTerminatesSynchronouslyWithSigint();
    void installOverlapSecondPausedIntThenTermTerminatesSynchronouslyWithSigterm();
    void overlappingCrossSignalSecondPausedTermThenIntTerminatesSynchronouslyWithSigint();
    void overlappingCrossSignalSecondPausedIntThenTermTerminatesSynchronouslyWithSigterm();
};

void ShutdownSignalGuardTest::runDelayedWriteScenario(DelayedWriteOrder order)
{
    struct sigaction customTerm{};
    customTerm.sa_handler = &sentinelSignalHandler;
    sigemptyset(&customTerm.sa_mask);
    sigaddset(&customTerm.sa_mask, SIGUSR1);
    customTerm.sa_flags = SA_NODEFER;

    struct sigaction customInt{};
    customInt.sa_handler = &sentinelSignalHandler;
    sigemptyset(&customInt.sa_mask);
    sigaddset(&customInt.sa_mask, SIGUSR2);
    customInt.sa_flags = SA_RESTART;

    struct sigaction originalTerm{};
    struct sigaction originalInt{};
    QCOMPARE(::sigaction(SIGTERM, &customTerm, &originalTerm), 0);
    QCOMPARE(::sigaction(SIGINT, &customInt, &originalInt), 0);
    const auto restoreOriginalActions = qScopeGuard([&] {
        ::sigaction(SIGTERM, &originalTerm, nullptr);
        ::sigaction(SIGINT, &originalInt, nullptr);
    });

    struct sigaction installedTerm{};
    struct sigaction installedInt{};
    QCOMPARE(::sigaction(SIGTERM, nullptr, &installedTerm), 0);
    QCOMPARE(::sigaction(SIGINT, nullptr, &installedInt), 0);

    sigset_t blockTerm{};
    sigemptyset(&blockTerm);
    sigaddset(&blockTerm, SIGTERM);
    sigset_t previousMask{};
    QCOMPARE(::pthread_sigmask(SIG_BLOCK, &blockTerm, &previousMask), 0);
    const auto restoreMask = qScopeGuard([&] {
        ::pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
    });

    g_hookEntered.store(false, std::memory_order_release);
    g_hookRelease.store(false, std::memory_order_release);
    g_hookResult.store(0, std::memory_order_release);
    g_hookErrno.store(-1, std::memory_order_release);

    const auto previousWrite = ShutdownSignalGuard::setWriteFnForTesting(&pausedWriteHook);
    const auto restoreWrite = qScopeGuard([&] {
        g_hookRelease.store(true, std::memory_order_release);
        ShutdownSignalGuard::setWriteFnForTesting(previousWrite);
    });

    int guard1Calls = 0;
    auto guard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guard1Calls; });
    int guard2Calls = 0;
    std::unique_ptr<ShutdownSignalGuard> secondGuard;

    std::thread worker([&] {
        sigset_t unblockTerm{};
        sigemptyset(&unblockTerm);
        sigaddset(&unblockTerm, SIGTERM);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockTerm, nullptr);
        ::pthread_kill(::pthread_self(), SIGTERM);
    });
    const auto joinWorker = qScopeGuard([&] {
        g_hookRelease.store(true, std::memory_order_release);
        if (worker.joinable()) worker.join();
    });

    QVERIFY(QTest::qWaitFor([] { return g_hookEntered.load(std::memory_order_acquire); }, 5000));

    // Destroy the first guard while the worker's signal handler is paused
    // before write(). Prior signal actions must be restored immediately while
    // the process-lifetime pipe stays valid for the delayed write.
    guard.reset();
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);

    ShutdownSignalGuard::setWriteFnForTesting(previousWrite);

    if (order == DelayedWriteOrder::ReleaseBeforeSecondGuard) {
        g_hookRelease.store(true, std::memory_order_release);
        worker.join();
        QCOMPARE(g_hookResult.load(std::memory_order_acquire), ssize_t(1));
        QCOMPARE(g_hookErrno.load(std::memory_order_acquire), 0);
        QCOMPARE(guard1Calls, 0);

        secondGuard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guard2Calls; });
        QTest::qWait(50);
        QCOMPARE(guard2Calls, 0);
    } else if (order == DelayedWriteOrder::ReleaseAfterSecondGuard) {
        secondGuard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guard2Calls; });

        g_hookRelease.store(true, std::memory_order_release);
        worker.join();
        QCOMPARE(g_hookResult.load(std::memory_order_acquire), ssize_t(1));
        QCOMPARE(g_hookErrno.load(std::memory_order_acquire), 0);
        QCOMPARE(guard1Calls, 0);

        QTest::qWait(50);
        QCOMPARE(guard2Calls, 0);
    } else {
        secondGuard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guard2Calls; });

        QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &blockTerm, nullptr), 0);
        QCOMPARE(::raise(SIGTERM), 0);
        QTRY_COMPARE(guard2Calls, 1);

        g_hookRelease.store(true, std::memory_order_release);
        worker.join();
        QCOMPARE(g_hookResult.load(std::memory_order_acquire), ssize_t(1));
        QCOMPARE(g_hookErrno.load(std::memory_order_acquire), 0);
        QCOMPARE(guard1Calls, 0);

        QTest::qWait(50);
        QCOMPARE(guard2Calls, 1);
    }

    if (order != DelayedWriteOrder::ReleaseAfterSecondGuardSignal) {
        // After ignoring the retired guard's write, a real SIGTERM for the
        // successor guard must still fire its callback exactly once.
        QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &blockTerm, nullptr), 0);
        QCOMPARE(::raise(SIGTERM), 0);
        QTRY_COMPARE(guard2Calls, 1);
        QTest::qWait(50);
        QCOMPARE(guard2Calls, 1);
    }

    secondGuard.reset();
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);
}

void ShutdownSignalGuardTest::concurrentWriteDuringTeardownNeverHitsEbadf()
{
    runDelayedWriteScenario(DelayedWriteOrder::ReleaseBeforeSecondGuard);
}

void ShutdownSignalGuardTest::delayedWriteAfterNextGuardInstallNeverWakesIt()
{
    runDelayedWriteScenario(DelayedWriteOrder::ReleaseAfterSecondGuard);
}

void ShutdownSignalGuardTest::delayedWriteAfterNextGuardSignalNeverFiresTwice()
{
    runDelayedWriteScenario(DelayedWriteOrder::ReleaseAfterSecondGuardSignal);
}

void ShutdownSignalGuardTest::runDelayedClaimScenario(DelayedClaimOrder order)
{
    struct sigaction customTerm{};
    customTerm.sa_handler = &sentinelSignalHandler;
    sigemptyset(&customTerm.sa_mask);
    sigaddset(&customTerm.sa_mask, SIGUSR1);
    customTerm.sa_flags = SA_NODEFER;

    struct sigaction customInt{};
    customInt.sa_handler = &sentinelSignalHandler;
    sigemptyset(&customInt.sa_mask);
    sigaddset(&customInt.sa_mask, SIGUSR2);
    customInt.sa_flags = SA_RESTART;

    struct sigaction originalTerm{};
    struct sigaction originalInt{};
    QCOMPARE(::sigaction(SIGTERM, &customTerm, &originalTerm), 0);
    QCOMPARE(::sigaction(SIGINT, &customInt, &originalInt), 0);
    const auto restoreOriginalActions = qScopeGuard([&] {
        ::sigaction(SIGTERM, &originalTerm, nullptr);
        ::sigaction(SIGINT, &originalInt, nullptr);
    });

    struct sigaction installedTerm{};
    struct sigaction installedInt{};
    QCOMPARE(::sigaction(SIGTERM, nullptr, &installedTerm), 0);
    QCOMPARE(::sigaction(SIGINT, nullptr, &installedInt), 0);

    sigset_t blockBoth{};
    sigemptyset(&blockBoth);
    sigaddset(&blockBoth, SIGTERM);
    sigaddset(&blockBoth, SIGINT);
    sigset_t previousMask{};
    QCOMPARE(::pthread_sigmask(SIG_BLOCK, &blockBoth, &previousMask), 0);
    const auto restoreMask = qScopeGuard([&] {
        ::pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
    });

    g_beforeClaimEntered.store(false, std::memory_order_release);
    g_beforeClaimRelease.store(false, std::memory_order_release);

    const auto previousBeforeClaim = ShutdownSignalGuard::setBeforeClaimFnForTesting(nullptr);
    const auto restoreBeforeClaim = qScopeGuard([&] {
        g_beforeClaimRelease.store(true, std::memory_order_release);
        ShutdownSignalGuard::setBeforeClaimFnForTesting(previousBeforeClaim);
    });

    int guard1Calls = 0;
    auto guard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guard1Calls; });
    int guard2Calls = 0;
    std::unique_ptr<ShutdownSignalGuard> secondGuard;

    const bool isCrossSecondSignal =
        order == DelayedClaimOrder::ReleaseSecondSignalTermThenIntAfterSecondGuard
        || order == DelayedClaimOrder::ReleaseSecondSignalIntThenTermAfterSecondGuard;
    const int guard1FirstSig =
        order == DelayedClaimOrder::ReleaseSecondSignalIntThenTermAfterSecondGuard ? SIGINT : SIGTERM;
    const int workerSig =
        order == DelayedClaimOrder::ReleaseSecondSignalTermThenIntAfterSecondGuard ? SIGINT : SIGTERM;

    if (isCrossSecondSignal) {
        sigset_t unblockFirst{};
        sigemptyset(&unblockFirst);
        sigaddset(&unblockFirst, guard1FirstSig);
        QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockFirst, nullptr), 0);
        QCOMPARE(::raise(guard1FirstSig), 0);
        QTRY_COMPARE(guard1Calls, 1);
        QCOMPARE(::pthread_sigmask(SIG_BLOCK, &unblockFirst, nullptr), 0);
    }

    ShutdownSignalGuard::setBeforeClaimFnForTesting(&pausedBeforeClaimHook);

    std::thread worker([workerSig] {
        sigset_t unblockWorker{};
        sigemptyset(&unblockWorker);
        sigaddset(&unblockWorker, workerSig);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockWorker, nullptr);
        ::pthread_kill(::pthread_self(), workerSig);
    });
    const auto joinWorker = qScopeGuard([&] {
        g_beforeClaimRelease.store(true, std::memory_order_release);
        if (worker.joinable()) worker.join();
    });

    QVERIFY(QTest::qWaitFor([] { return g_beforeClaimEntered.load(std::memory_order_acquire); }, 5000));

    // Destroy the first guard while its signal handler is paused after loading
    // the initial generation state and before claiming or forcing termination.
    guard.reset();
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);

    ShutdownSignalGuard::setBeforeClaimFnForTesting(previousBeforeClaim);

    secondGuard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guard2Calls; });
    struct sigaction secondGuardTerm{};
    struct sigaction secondGuardInt{};
    QCOMPARE(::sigaction(SIGTERM, nullptr, &secondGuardTerm), 0);
    QCOMPARE(::sigaction(SIGINT, nullptr, &secondGuardInt), 0);
    QVERIFY(secondGuardTerm.sa_handler != SIG_DFL);
    QVERIFY(secondGuardInt.sa_handler != SIG_DFL);

    if (order == DelayedClaimOrder::ReleaseAfterSecondGuardSignal) {
        sigset_t unblockTerm{};
        sigemptyset(&unblockTerm);
        sigaddset(&unblockTerm, SIGTERM);
        QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockTerm, nullptr), 0);
        QCOMPARE(::raise(SIGTERM), 0);
        QTRY_COMPARE(guard2Calls, 1);

        g_beforeClaimRelease.store(true, std::memory_order_release);
        worker.join();
        QTest::qWait(50);

        struct sigaction currentTerm{};
        struct sigaction currentInt{};
        QCOMPARE(::sigaction(SIGTERM, nullptr, &currentTerm), 0);
        QCOMPARE(::sigaction(SIGINT, nullptr, &currentInt), 0);
        QVERIFY(currentTerm.sa_handler == SIG_DFL);
        QVERIFY(currentInt.sa_handler == secondGuardInt.sa_handler);
        QCOMPARE(guard1Calls, 0);
        QCOMPARE(guard2Calls, 1);
    } else {
        g_beforeClaimRelease.store(true, std::memory_order_release);
        worker.join();
        QTest::qWait(50);

        struct sigaction currentTerm{};
        struct sigaction currentInt{};
        QCOMPARE(::sigaction(SIGTERM, nullptr, &currentTerm), 0);
        QCOMPARE(::sigaction(SIGINT, nullptr, &currentInt), 0);
        QVERIFY(currentTerm.sa_handler == secondGuardTerm.sa_handler);
        QVERIFY(currentInt.sa_handler == secondGuardInt.sa_handler);
        QCOMPARE(guard1Calls, isCrossSecondSignal ? 1 : 0);
        QCOMPARE(guard2Calls, 0);

        // After ignoring the retired guard's signal, a real SIGTERM for the
        // successor guard must still fire its callback exactly once.
        sigset_t unblockTerm{};
        sigemptyset(&unblockTerm);
        sigaddset(&unblockTerm, SIGTERM);
        QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockTerm, nullptr), 0);
        QCOMPARE(::raise(SIGTERM), 0);
        QTRY_COMPARE(guard2Calls, 1);
        QTest::qWait(50);
        QCOMPARE(guard2Calls, 1);
    }

    secondGuard.reset();
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);
}

void ShutdownSignalGuardTest::runTeardownWaitsForForcedTerminationScenario(int firstSig, int secondSig)
{
    struct sigaction customTerm{};
    customTerm.sa_handler = &sentinelSignalHandler;
    sigemptyset(&customTerm.sa_mask);
    sigaddset(&customTerm.sa_mask, SIGUSR1);
    customTerm.sa_flags = SA_NODEFER;

    struct sigaction customInt{};
    customInt.sa_handler = &sentinelSignalHandler;
    sigemptyset(&customInt.sa_mask);
    sigaddset(&customInt.sa_mask, SIGUSR2);
    customInt.sa_flags = SA_RESTART;

    struct sigaction originalTerm{};
    struct sigaction originalInt{};
    QCOMPARE(::sigaction(SIGTERM, &customTerm, &originalTerm), 0);
    QCOMPARE(::sigaction(SIGINT, &customInt, &originalInt), 0);
    const auto restoreOriginalActions = qScopeGuard([&] {
        ::sigaction(SIGTERM, &originalTerm, nullptr);
        ::sigaction(SIGINT, &originalInt, nullptr);
    });

    struct sigaction installedTerm{};
    struct sigaction installedInt{};
    QCOMPARE(::sigaction(SIGTERM, nullptr, &installedTerm), 0);
    QCOMPARE(::sigaction(SIGINT, nullptr, &installedInt), 0);

    sigset_t blockBoth{};
    sigemptyset(&blockBoth);
    sigaddset(&blockBoth, SIGTERM);
    sigaddset(&blockBoth, SIGINT);
    sigset_t previousMask{};
    QCOMPARE(::pthread_sigmask(SIG_BLOCK, &blockBoth, &previousMask), 0);
    const auto restoreMask = qScopeGuard([&] {
        ::pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
    });

    g_beforeTerminateEntered.store(false, std::memory_order_release);
    g_beforeTerminateRelease.store(false, std::memory_order_release);
    g_beforeTerminateSignal.store(0, std::memory_order_release);
    g_teardownStarted.store(false, std::memory_order_release);
    g_teardownFinished.store(false, std::memory_order_release);
    g_raiseCalled.store(false, std::memory_order_release);
    g_raiseSignal.store(0, std::memory_order_release);
    g_raiseSawDefaultHandler.store(false, std::memory_order_release);
    g_raiseSawUnblockedSignal.store(false, std::memory_order_release);
    g_raiseSawTeardownIncomplete.store(false, std::memory_order_release);

    const auto previousBeforeTerminate = ShutdownSignalGuard::setBeforeTerminateFnForTesting(nullptr);
    const auto previousRaise = ShutdownSignalGuard::setRaiseFnForTesting(nullptr);
    std::atomic<bool> releaserCancel{false};
    const auto restoreHooks = qScopeGuard([&] {
        releaserCancel.store(true, std::memory_order_release);
        g_beforeTerminateRelease.store(true, std::memory_order_release);
        ShutdownSignalGuard::setBeforeTerminateFnForTesting(previousBeforeTerminate);
        ShutdownSignalGuard::setRaiseFnForTesting(previousRaise);
    });

    int guard1Calls = 0;
    auto guard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guard1Calls; });

    sigset_t unblockFirst{};
    sigemptyset(&unblockFirst);
    sigaddset(&unblockFirst, firstSig);
    QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockFirst, nullptr), 0);
    QCOMPARE(::raise(firstSig), 0);
    QTRY_COMPARE(guard1Calls, 1);
    QCOMPARE(::pthread_sigmask(SIG_BLOCK, &unblockFirst, nullptr), 0);

    ShutdownSignalGuard::setBeforeTerminateFnForTesting(&pausedBeforeTerminateHook);
    ShutdownSignalGuard::setRaiseFnForTesting(&inspectingRaiseHook);

    std::thread worker([secondSig] {
        sigset_t unblockSecond{};
        sigemptyset(&unblockSecond);
        sigaddset(&unblockSecond, secondSig);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockSecond, nullptr);
        ::pthread_kill(::pthread_self(), secondSig);
    });
    const auto joinWorker = qScopeGuard([&] {
        g_beforeTerminateRelease.store(true, std::memory_order_release);
        if (worker.joinable()) worker.join();
    });

    QVERIFY(QTest::qWaitFor([] { return g_beforeTerminateEntered.load(std::memory_order_acquire); }, 5000));
    QCOMPARE(g_beforeTerminateSignal.load(std::memory_order_acquire), secondSig);

    std::atomic<bool> teardownStillBlocked{false};
    std::atomic<bool> secondSigStillDefaultBeforeRelease{false};
    std::thread releaser([&] {
        while (!g_teardownStarted.load(std::memory_order_acquire)
               && !releaserCancel.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (releaserCancel.load(std::memory_order_acquire)) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        teardownStillBlocked.store(!g_teardownFinished.load(std::memory_order_acquire), std::memory_order_release);
        struct sigaction currentSecond{};
        const bool isDefault = ::sigaction(secondSig, nullptr, &currentSecond) == 0
            && currentSecond.sa_handler == SIG_DFL;
        secondSigStillDefaultBeforeRelease.store(isDefault, std::memory_order_release);
        g_beforeTerminateRelease.store(true, std::memory_order_release);
    });
    const auto joinReleaser = qScopeGuard([&] {
        releaserCancel.store(true, std::memory_order_release);
        if (releaser.joinable()) releaser.join();
    });

    // Destroying the guard while a forced-termination handler holds an active
    // termination claim must wait until that handler finishes before restoring
    // prior signal actions or retiring the guard.
    g_teardownStarted.store(true, std::memory_order_release);
    guard.reset();
    g_teardownFinished.store(true, std::memory_order_release);

    releaser.join();
    worker.join();

    QVERIFY(teardownStillBlocked.load(std::memory_order_acquire));
    QVERIFY(secondSigStillDefaultBeforeRelease.load(std::memory_order_acquire));
    QVERIFY(g_raiseCalled.load(std::memory_order_acquire));
    QCOMPARE(g_raiseSignal.load(std::memory_order_acquire), secondSig);
    QVERIFY(g_raiseSawDefaultHandler.load(std::memory_order_acquire));
    QVERIFY(g_raiseSawUnblockedSignal.load(std::memory_order_acquire));
    QVERIFY(g_raiseSawTeardownIncomplete.load(std::memory_order_acquire));

    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);

    ShutdownSignalGuard::setBeforeTerminateFnForTesting(previousBeforeTerminate);
    ShutdownSignalGuard::setRaiseFnForTesting(previousRaise);

    int guard2Calls = 0;
    auto secondGuard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guard2Calls; });
    QTest::qWait(50);
    QCOMPARE(guard2Calls, 0);

    sigset_t unblockTerm{};
    sigemptyset(&unblockTerm);
    sigaddset(&unblockTerm, SIGTERM);
    QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockTerm, nullptr), 0);
    QCOMPARE(::raise(SIGTERM), 0);
    QTRY_COMPARE(guard2Calls, 1);
    QTest::qWait(50);
    QCOMPARE(guard2Calls, 1);

    secondGuard.reset();
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);
}

void ShutdownSignalGuardTest::delayedClaimAfterNextGuardInstallNeverWakesIt()
{
    runDelayedClaimScenario(DelayedClaimOrder::ReleaseAfterSecondGuard);
}

void ShutdownSignalGuardTest::delayedClaimAfterNextGuardSignalNeverTerminates()
{
    runDelayedClaimScenario(DelayedClaimOrder::ReleaseAfterSecondGuardSignal);
}

void ShutdownSignalGuardTest::delayedSecondSignalAfterNextGuardInstallNeverTerminates()
{
    runDelayedClaimScenario(DelayedClaimOrder::ReleaseSecondSignalTermThenIntAfterSecondGuard);
}

void ShutdownSignalGuardTest::delayedCrossSignalIntThenTermBeforeClaimNeverTerminates()
{
    runDelayedClaimScenario(DelayedClaimOrder::ReleaseSecondSignalIntThenTermAfterSecondGuard);
}

void ShutdownSignalGuardTest::runDelayedBeforeLoadScenario(
    int firstSig, int secondSig, bool signalSuccessorFirst, int intermediateGuards)
{
    struct sigaction customTerm{};
    customTerm.sa_handler = &sentinelSignalHandler;
    sigemptyset(&customTerm.sa_mask);
    sigaddset(&customTerm.sa_mask, SIGUSR1);
    customTerm.sa_flags = SA_NODEFER;

    struct sigaction customInt{};
    customInt.sa_handler = &sentinelSignalHandler;
    sigemptyset(&customInt.sa_mask);
    sigaddset(&customInt.sa_mask, SIGUSR2);
    customInt.sa_flags = SA_RESTART;

    struct sigaction originalTerm{};
    struct sigaction originalInt{};
    QCOMPARE(::sigaction(SIGTERM, &customTerm, &originalTerm), 0);
    QCOMPARE(::sigaction(SIGINT, &customInt, &originalInt), 0);
    const auto restoreOriginalActions = qScopeGuard([&] {
        ::sigaction(SIGTERM, &originalTerm, nullptr);
        ::sigaction(SIGINT, &originalInt, nullptr);
    });

    struct sigaction installedTerm{};
    struct sigaction installedInt{};
    QCOMPARE(::sigaction(SIGTERM, nullptr, &installedTerm), 0);
    QCOMPARE(::sigaction(SIGINT, nullptr, &installedInt), 0);

    sigset_t blockBoth{};
    sigemptyset(&blockBoth);
    sigaddset(&blockBoth, SIGTERM);
    sigaddset(&blockBoth, SIGINT);
    sigset_t previousMask{};
    QCOMPARE(::pthread_sigmask(SIG_BLOCK, &blockBoth, &previousMask), 0);
    const auto restoreMask = qScopeGuard([&] {
        ::pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
    });

    g_beforeLoadEntered.store(false, std::memory_order_release);
    g_beforeLoadRelease.store(false, std::memory_order_release);
    g_beforeLoadSignal.store(0, std::memory_order_release);

    const auto previousBeforeLoad = ShutdownSignalGuard::setBeforeLoadFnForTesting(nullptr);
    const auto restoreBeforeLoad = qScopeGuard([&] {
        g_beforeLoadRelease.store(true, std::memory_order_release);
        ShutdownSignalGuard::setBeforeLoadFnForTesting(previousBeforeLoad);
    });

    int guard1Calls = 0;
    auto guard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guard1Calls; });

    struct sigaction guard1Action{};
    QCOMPARE(::sigaction(secondSig, nullptr, &guard1Action), 0);
    QVERIFY(guard1Action.sa_handler != SIG_DFL);

    sigset_t unblockFirst{};
    sigemptyset(&unblockFirst);
    sigaddset(&unblockFirst, firstSig);
    QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockFirst, nullptr), 0);
    QCOMPARE(::raise(firstSig), 0);
    QTRY_COMPARE(guard1Calls, 1);
    QCOMPARE(::pthread_sigmask(SIG_BLOCK, &unblockFirst, nullptr), 0);

    ShutdownSignalGuard::setBeforeLoadFnForTesting(&pausedBeforeLoadHook);

    std::thread worker([secondSig] {
        sigset_t unblockSecond{};
        sigemptyset(&unblockSecond);
        sigaddset(&unblockSecond, secondSig);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockSecond, nullptr);
        ::pthread_kill(::pthread_self(), secondSig);
    });
    const auto joinWorker = qScopeGuard([&] {
        g_beforeLoadRelease.store(true, std::memory_order_release);
        if (worker.joinable()) worker.join();
    });

    QVERIFY(QTest::qWaitFor([] { return g_beforeLoadEntered.load(std::memory_order_acquire); }, 5000));
    QCOMPARE(g_beforeLoadSignal.load(std::memory_order_acquire), secondSig);

    // Destroy the first guard while the cross-signal handler is paused before
    // its first atomic state load.
    guard.reset();
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);

    ShutdownSignalGuard::setBeforeLoadFnForTesting(previousBeforeLoad);

    for (int i = 0; i < intermediateGuards; ++i) {
        ShutdownSignalGuard transient(this, [] {});
        struct sigaction transientAction{};
        QCOMPARE(::sigaction(secondSig, nullptr, &transientAction), 0);
        QVERIFY(transientAction.sa_handler != SIG_DFL);
        QVERIFY(transientAction.sa_handler != guard1Action.sa_handler);
    }

    int guard2Calls = 0;
    auto secondGuard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guard2Calls; });

    struct sigaction secondGuardFirst{};
    struct sigaction secondGuardSecond{};
    QCOMPARE(::sigaction(firstSig, nullptr, &secondGuardFirst), 0);
    QCOMPARE(::sigaction(secondSig, nullptr, &secondGuardSecond), 0);
    QVERIFY(secondGuardFirst.sa_handler != SIG_DFL);
    QVERIFY(secondGuardSecond.sa_handler != SIG_DFL);
    QVERIFY(secondGuardSecond.sa_handler != guard1Action.sa_handler);

    if (signalSuccessorFirst) {
        QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockFirst, nullptr), 0);
        QCOMPARE(::raise(firstSig), 0);
        QTRY_COMPARE(guard2Calls, 1);

        g_beforeLoadRelease.store(true, std::memory_order_release);
        worker.join();
        QTest::qWait(50);

        struct sigaction currentFirst{};
        struct sigaction currentSecond{};
        QCOMPARE(::sigaction(firstSig, nullptr, &currentFirst), 0);
        QCOMPARE(::sigaction(secondSig, nullptr, &currentSecond), 0);
        QVERIFY(currentFirst.sa_handler == SIG_DFL);
        QVERIFY(currentSecond.sa_handler == secondGuardSecond.sa_handler);
        QCOMPARE(guard1Calls, 1);
        QCOMPARE(guard2Calls, 1);
    } else {
        g_beforeLoadRelease.store(true, std::memory_order_release);
        worker.join();
        QTest::qWait(50);

        struct sigaction currentFirst{};
        struct sigaction currentSecond{};
        QCOMPARE(::sigaction(firstSig, nullptr, &currentFirst), 0);
        QCOMPARE(::sigaction(secondSig, nullptr, &currentSecond), 0);
        QVERIFY(currentFirst.sa_handler == secondGuardFirst.sa_handler);
        QVERIFY(currentSecond.sa_handler == secondGuardSecond.sa_handler);
        QCOMPARE(guard1Calls, 1);
        QCOMPARE(guard2Calls, 0);

        // After ignoring the retired guard's pre-load delivery, a real signal
        // for the successor guard must still invoke its callback exactly once.
        QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockFirst, nullptr), 0);
        QCOMPARE(::raise(firstSig), 0);
        QTRY_COMPARE(guard2Calls, 1);
        QTest::qWait(50);
        QCOMPARE(guard2Calls, 1);
    }

    secondGuard.reset();
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);
}

void ShutdownSignalGuardTest::delayedCrossSignalTermThenIntBeforeLoadNeverWakesIdleSuccessor()
{
    runDelayedBeforeLoadScenario(SIGTERM, SIGINT, false, 0);
}

void ShutdownSignalGuardTest::delayedCrossSignalTermThenIntBeforeLoadNeverTerminatesSignaledSuccessor()
{
    runDelayedBeforeLoadScenario(SIGTERM, SIGINT, true, 0);
}

void ShutdownSignalGuardTest::delayedCrossSignalIntThenTermBeforeLoadNeverWakesIdleSuccessor()
{
    runDelayedBeforeLoadScenario(SIGINT, SIGTERM, false, 0);
}

void ShutdownSignalGuardTest::delayedCrossSignalIntThenTermBeforeLoadNeverTerminatesSignaledSuccessor()
{
    runDelayedBeforeLoadScenario(SIGINT, SIGTERM, true, 0);
}

void ShutdownSignalGuardTest::delayedBeforeLoadSkipsQuarantinedSlotAcrossRingWrap()
{
    runDelayedBeforeLoadScenario(SIGTERM, SIGINT, true, 140);
}

void ShutdownSignalGuardTest::runFullQuarantineScenario(int firstSig, int secondSig)
{
    struct sigaction customTerm{};
    customTerm.sa_handler = &sentinelSignalHandler;
    sigemptyset(&customTerm.sa_mask);
    sigaddset(&customTerm.sa_mask, SIGUSR1);
    customTerm.sa_flags = SA_NODEFER;

    struct sigaction customInt{};
    customInt.sa_handler = &sentinelSignalHandler;
    sigemptyset(&customInt.sa_mask);
    sigaddset(&customInt.sa_mask, SIGUSR2);
    customInt.sa_flags = SA_RESTART;

    struct sigaction originalTerm{};
    struct sigaction originalInt{};
    QCOMPARE(::sigaction(SIGTERM, &customTerm, &originalTerm), 0);
    QCOMPARE(::sigaction(SIGINT, &customInt, &originalInt), 0);
    const auto restoreOriginalActions = qScopeGuard([&] {
        ::sigaction(SIGTERM, &originalTerm, nullptr);
        ::sigaction(SIGINT, &originalInt, nullptr);
    });

    struct sigaction installedTerm{};
    struct sigaction installedInt{};
    QCOMPARE(::sigaction(SIGTERM, nullptr, &installedTerm), 0);
    QCOMPARE(::sigaction(SIGINT, nullptr, &installedInt), 0);

    sigset_t blockBoth{};
    sigemptyset(&blockBoth);
    sigaddset(&blockBoth, SIGTERM);
    sigaddset(&blockBoth, SIGINT);
    sigset_t previousMask{};
    QCOMPARE(::pthread_sigmask(SIG_BLOCK, &blockBoth, &previousMask), 0);
    const auto restoreMask = qScopeGuard([&] {
        ::pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
    });

    std::array<int, kQuarantineSlotCount> readFds{};
    std::array<int, kQuarantineSlotCount> writeFds{};
    readFds.fill(-1);
    writeFds.fill(-1);
    for (std::size_t i = 0; i < kQuarantineSlotCount; ++i) {
        g_multiBeforeLoadReadFds[i].store(-1, std::memory_order_release);
    }

    const auto closePipes = qScopeGuard([&] {
        for (std::size_t i = 0; i < kQuarantineSlotCount; ++i) {
            g_multiBeforeLoadReadFds[i].store(-1, std::memory_order_release);
            if (readFds[i] >= 0) {
                ::close(readFds[i]);
                readFds[i] = -1;
            }
            if (writeFds[i] >= 0) {
                ::close(writeFds[i]);
                writeFds[i] = -1;
            }
        }
    });

    for (std::size_t i = 0; i < kQuarantineSlotCount; ++i) {
        int fds[2]{-1, -1};
        QCOMPARE(::pipe2(fds, O_CLOEXEC), 0);
        readFds[i] = fds[0];
        writeFds[i] = fds[1];
        g_multiBeforeLoadReadFds[i].store(readFds[i], std::memory_order_release);
    }

    g_multiBeforeLoadSignal.store(secondSig, std::memory_order_release);
    g_multiBeforeLoadEntered.store(0, std::memory_order_release);

    const auto previousBeforeLoad = ShutdownSignalGuard::setBeforeLoadFnForTesting(nullptr);
    const auto restoreBeforeLoad = qScopeGuard([&] {
        ShutdownSignalGuard::setBeforeLoadFnForTesting(previousBeforeLoad);
    });

    std::vector<std::thread> workers;
    workers.reserve(kQuarantineSlotCount);
    std::array<bool, kQuarantineSlotCount> released{};
    released.fill(false);

    const auto releaseWorker = [&](std::size_t index) {
        if (index < kQuarantineSlotCount && !released[index]) {
            released[index] = true;
            if (writeFds[index] >= 0) {
                const char wake = 1;
                const ssize_t written = ::write(writeFds[index], &wake, 1);
                (void)written;
            }
        }
        if (index < workers.size() && workers[index].joinable()) {
            workers[index].join();
        }
    };

    const auto joinWorkers = qScopeGuard([&] {
        for (std::size_t i = 0; i < kQuarantineSlotCount; ++i) {
            releaseWorker(i);
        }
    });

    sigset_t unblockFirst{};
    sigemptyset(&unblockFirst);
    sigaddset(&unblockFirst, firstSig);

    void (*oldestHandler)(int) = nullptr;
    for (std::size_t i = 0; i < kQuarantineSlotCount; ++i) {
        int guardCalls = 0;
        auto guard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guardCalls; });

        struct sigaction activeFirst{};
        struct sigaction activeSecond{};
        QCOMPARE(::sigaction(firstSig, nullptr, &activeFirst), 0);
        QCOMPARE(::sigaction(secondSig, nullptr, &activeSecond), 0);
        QVERIFY(activeFirst.sa_handler != SIG_DFL && activeFirst.sa_handler != &sentinelSignalHandler);
        QVERIFY(activeSecond.sa_handler != SIG_DFL && activeSecond.sa_handler != &sentinelSignalHandler);
        if (i == 0) {
            oldestHandler = activeSecond.sa_handler;
        }

        QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockFirst, nullptr), 0);
        QCOMPARE(::raise(firstSig), 0);
        const auto callbackDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (guardCalls == 0 && std::chrono::steady_clock::now() < callbackDeadline) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
        }
        QCOMPARE(guardCalls, 1);
        QCOMPARE(::pthread_sigmask(SIG_BLOCK, &unblockFirst, nullptr), 0);

        ShutdownSignalGuard::setBeforeLoadFnForTesting(&multiPausedBeforeLoadHook);
        workers.emplace_back([secondSig] {
            sigset_t unblockSecond{};
            sigemptyset(&unblockSecond);
            sigaddset(&unblockSecond, secondSig);
            ::pthread_sigmask(SIG_UNBLOCK, &unblockSecond, nullptr);
            ::pthread_kill(::pthread_self(), secondSig);
        });

        const int expectedEntered = static_cast<int>(i + 1);
        const auto enterDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (g_multiBeforeLoadEntered.load(std::memory_order_acquire) < expectedEntered
               && std::chrono::steady_clock::now() < enterDeadline) {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        QCOMPARE(g_multiBeforeLoadEntered.load(std::memory_order_acquire), expectedEntered);

        guard.reset();
        ShutdownSignalGuard::setBeforeLoadFnForTesting(previousBeforeLoad);
    }

    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);

    // With all signal slots quarantined, a new guard must refuse to steal a
    // quarantined slot and leave the prior signal dispositions untouched.
    int guard129Calls = 0;
    auto guard129 = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guard129Calls; });
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);

    // Releasing a quarantined handler while the unattached 129th guard is live
    // must neither wake nor terminate it, and must free that slot for reuse.
    releaseWorker(0);
    QTest::qWait(50);
    QCOMPARE(guard129Calls, 0);
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);

    guard129.reset();
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);

    // A subsequent guard must immediately acquire the newly completed slot and
    // handle a real SIGTERM cleanly once while other slots remain quarantined.
    int guard130Calls = 0;
    auto guard130 = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guard130Calls; });

    struct sigaction guard130Term{};
    struct sigaction guard130Int{};
    QCOMPARE(::sigaction(SIGTERM, nullptr, &guard130Term), 0);
    QCOMPARE(::sigaction(SIGINT, nullptr, &guard130Int), 0);
    QVERIFY(guard130Term.sa_handler == oldestHandler);
    QVERIFY(guard130Int.sa_handler == oldestHandler);

    releaseWorker(1);
    QTest::qWait(50);
    QCOMPARE(guard130Calls, 0);

    sigset_t unblockTerm{};
    sigemptyset(&unblockTerm);
    sigaddset(&unblockTerm, SIGTERM);
    QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockTerm, nullptr), 0);
    QCOMPARE(::raise(SIGTERM), 0);
    QTRY_COMPARE(guard130Calls, 1);
    QCOMPARE(::pthread_sigmask(SIG_BLOCK, &unblockTerm, nullptr), 0);

    releaseWorker(2);
    QTest::qWait(50);
    QCOMPARE(guard130Calls, 1);

    guard130.reset();
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);
}

void ShutdownSignalGuardTest::fullSlotQuarantineRefusesReuseUntilHandlerCompletesTermThenInt()
{
    runFullQuarantineScenario(SIGTERM, SIGINT);
}

void ShutdownSignalGuardTest::fullSlotQuarantineRefusesReuseUntilHandlerCompletesIntThenTerm()
{
    runFullQuarantineScenario(SIGINT, SIGTERM);
}

void ShutdownSignalGuardTest::teardownWaitsForInFlightForcedTerminationTermThenInt()
{
    runTeardownWaitsForForcedTerminationScenario(SIGTERM, SIGINT);
}

void ShutdownSignalGuardTest::teardownWaitsForInFlightForcedTerminationIntThenTerm()
{
    runTeardownWaitsForForcedTerminationScenario(SIGINT, SIGTERM);
}

void ShutdownSignalGuardTest::runSingleSignalDuringInstallScenario(int sig)
{
    const int otherSig = (sig == SIGTERM) ? SIGINT : SIGTERM;

    struct sigaction customTerm{};
    customTerm.sa_handler = &sentinelSignalHandler;
    sigemptyset(&customTerm.sa_mask);
    sigaddset(&customTerm.sa_mask, SIGUSR1);
    customTerm.sa_flags = SA_NODEFER;

    struct sigaction customInt{};
    customInt.sa_handler = &sentinelSignalHandler;
    sigemptyset(&customInt.sa_mask);
    sigaddset(&customInt.sa_mask, SIGUSR2);
    customInt.sa_flags = SA_RESTART;

    struct sigaction originalTerm{};
    struct sigaction originalInt{};
    QCOMPARE(::sigaction(SIGTERM, &customTerm, &originalTerm), 0);
    QCOMPARE(::sigaction(SIGINT, &customInt, &originalInt), 0);
    const auto restoreOriginalActions = qScopeGuard([&] {
        ::sigaction(SIGTERM, &originalTerm, nullptr);
        ::sigaction(SIGINT, &originalInt, nullptr);
    });

    struct sigaction installedTerm{};
    struct sigaction installedInt{};
    QCOMPARE(::sigaction(SIGTERM, nullptr, &installedTerm), 0);
    QCOMPARE(::sigaction(SIGINT, nullptr, &installedInt), 0);

    // Leave sig unblocked and otherSig blocked on the constructing thread so
    // the test verifies both temporary masking during installation and exact
    // signal-mask restoration afterward.
    sigset_t previousMask{};
    QCOMPARE(::pthread_sigmask(SIG_SETMASK, nullptr, &previousMask), 0);
    const auto restoreMask = qScopeGuard([&] {
        ::pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
    });

    sigset_t unblockTarget{};
    sigemptyset(&unblockTarget);
    sigaddset(&unblockTarget, sig);
    sigset_t blockOther{};
    sigemptyset(&blockOther);
    sigaddset(&blockOther, otherSig);
    QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockTarget, nullptr), 0);
    QCOMPARE(::pthread_sigmask(SIG_BLOCK, &blockOther, nullptr), 0);

    g_afterInstallEntered.store(false, std::memory_order_release);
    g_afterInstallRelease.store(false, std::memory_order_release);
    g_afterInstallSawBothBlocked.store(false, std::memory_order_release);
    g_beforeLoadEntered.store(false, std::memory_order_release);
    g_beforeLoadSignal.store(0, std::memory_order_release);
    g_installWorkerReturned.store(false, std::memory_order_release);

    const auto previousAfterInstall =
        ShutdownSignalGuard::setAfterInstallActionsFnForTesting(&pausedAfterInstallActionsHook);
    const auto previousBeforeLoad =
        ShutdownSignalGuard::setBeforeLoadFnForTesting(&observeBeforeLoadHook);
    const auto restoreHooks = qScopeGuard([&] {
        g_afterInstallRelease.store(true, std::memory_order_release);
        ShutdownSignalGuard::setAfterInstallActionsFnForTesting(previousAfterInstall);
        ShutdownSignalGuard::setBeforeLoadFnForTesting(previousBeforeLoad);
    });

    std::atomic<bool> driverSawEnter{false};
    std::atomic<bool> workerWaitedForInstall{false};
    std::thread worker;
    std::thread driver([&] {
        const auto afterInstallDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!g_afterInstallEntered.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < afterInstallDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!g_afterInstallEntered.load(std::memory_order_acquire)) {
            g_afterInstallRelease.store(true, std::memory_order_release);
            return;
        }
        driverSawEnter.store(true, std::memory_order_release);

        worker = std::thread([sig, otherSig] {
            sigset_t blockSet{};
            sigemptyset(&blockSet);
            sigaddset(&blockSet, otherSig);
            ::pthread_sigmask(SIG_BLOCK, &blockSet, nullptr);
            sigset_t unblockSet{};
            sigemptyset(&unblockSet);
            sigaddset(&unblockSet, sig);
            ::pthread_sigmask(SIG_UNBLOCK, &unblockSet, nullptr);
            ::pthread_kill(::pthread_self(), sig);
            g_installWorkerReturned.store(true, std::memory_order_release);
        });

        const auto loadDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!g_beforeLoadEntered.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() < loadDeadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (g_beforeLoadEntered.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            workerWaitedForInstall.store(
                !g_installWorkerReturned.load(std::memory_order_acquire), std::memory_order_release);
        }
        g_afterInstallRelease.store(true, std::memory_order_release);
    });
    const auto joinThreads = qScopeGuard([&] {
        g_afterInstallRelease.store(true, std::memory_order_release);
        if (driver.joinable()) driver.join();
        if (worker.joinable()) worker.join();
    });

    int calls = 0;
    auto guard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++calls; });

    sigset_t maskAfterInstall{};
    sigemptyset(&maskAfterInstall);
    QCOMPARE(::pthread_sigmask(SIG_SETMASK, nullptr, &maskAfterInstall), 0);
    QCOMPARE(sigismember(&maskAfterInstall, sig), 0);
    QCOMPARE(sigismember(&maskAfterInstall, otherSig), 1);

    driver.join();
    if (worker.joinable()) {
        worker.join();
    }

    QVERIFY(driverSawEnter.load(std::memory_order_acquire));
    QVERIFY(g_afterInstallSawBothBlocked.load(std::memory_order_acquire));
    QVERIFY(g_beforeLoadEntered.load(std::memory_order_acquire));
    QCOMPARE(g_beforeLoadSignal.load(std::memory_order_acquire), sig);
    QVERIFY(workerWaitedForInstall.load(std::memory_order_acquire));
    QVERIFY(g_installWorkerReturned.load(std::memory_order_acquire));

    QTRY_COMPARE(calls, 1);
    QTest::qWait(50);
    QCOMPARE(calls, 1);

    guard.reset();
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);
}

void ShutdownSignalGuardTest::singleSigtermDuringInstallInvokesCallbackOnce()
{
    runSingleSignalDuringInstallScenario(SIGTERM);
}

void ShutdownSignalGuardTest::singleSigintDuringInstallInvokesCallbackOnce()
{
    runSingleSignalDuringInstallScenario(SIGINT);
}

void ShutdownSignalGuardTest::firstSignalInvokesCallback()
{
    sigset_t unblockTerm{};
    sigemptyset(&unblockTerm);
    sigaddset(&unblockTerm, SIGTERM);
    sigset_t previousMask{};
    QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockTerm, &previousMask), 0);
    const auto restoreMask = qScopeGuard([&] {
        ::pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
    });

    int calls = 0;
    ShutdownSignalGuard guard(this, [&] { ++calls; });
    QCOMPARE(::raise(SIGTERM), 0);
    QTRY_COMPARE(calls, 1);
}

void ShutdownSignalGuardTest::callbackMayDestroyGuard()
{
    sigset_t unblockTerm{};
    sigemptyset(&unblockTerm);
    sigaddset(&unblockTerm, SIGTERM);
    sigset_t previousMask{};
    QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockTerm, &previousMask), 0);
    const auto restoreMask = qScopeGuard([&] {
        ::pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
    });

    int calls = 0;
    std::unique_ptr<ShutdownSignalGuard> guard;
    guard = std::make_unique<ShutdownSignalGuard>(this, [&] {
        ++calls;
        guard.reset();
    });
    QCOMPARE(::raise(SIGTERM), 0);
    QTRY_COMPARE(calls, 1);
    QVERIFY(guard == nullptr);
}

void ShutdownSignalGuardTest::secondSignalRestoresDefaultAndTerminates()
{
    const int status = waitForChildTermination("term-term");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGTERM);
}

void ShutdownSignalGuardTest::secondSigintTerminatesWithSigint()
{
    const int status = waitForChildTermination("int-int");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGINT);
}

void ShutdownSignalGuardTest::crossSignalTermThenIntTerminatesWithSigint()
{
    const int status = waitForChildTermination("term-int");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGINT);
}

void ShutdownSignalGuardTest::crossSignalIntThenTermTerminatesWithSigterm()
{
    const int status = waitForChildTermination("int-term");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGTERM);
}

void ShutdownSignalGuardTest::overlappingCrossSignalTermThenIntTerminatesSynchronouslyWithSigint()
{
    const int status = waitForChildTermination("overlap-term-int");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGINT);
}

void ShutdownSignalGuardTest::overlappingCrossSignalIntThenTermTerminatesSynchronouslyWithSigterm()
{
    const int status = waitForChildTermination("overlap-int-term");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGTERM);
}

void ShutdownSignalGuardTest::resumedFirstSignalDoesNotOverrideForcedTerminationTermThenInt()
{
    const int status = waitForChildTermination("overlap-resume-term-int");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGINT);
}

void ShutdownSignalGuardTest::resumedFirstSignalDoesNotOverrideForcedTerminationIntThenTerm()
{
    const int status = waitForChildTermination("overlap-resume-int-term");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGTERM);
}

void ShutdownSignalGuardTest::retiredDelayedWriteDuringForcedTerminationNeverWakesSuccessorTermThenInt()
{
    const int status = waitForChildTermination("delayed-write-forced-term-int");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGINT);
}

void ShutdownSignalGuardTest::retiredDelayedWriteDuringForcedTerminationNeverWakesSuccessorIntThenTerm()
{
    const int status = waitForChildTermination("delayed-write-forced-int-term");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGTERM);
}

void ShutdownSignalGuardTest::forcedTerminationDuringTeardownTerminatesSynchronouslyTermThenInt()
{
    const int status = waitForChildTermination("teardown-term-int");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGINT);
}

void ShutdownSignalGuardTest::forcedTerminationDuringTeardownTerminatesSynchronouslyIntThenTerm()
{
    const int status = waitForChildTermination("teardown-int-term");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGTERM);
}

void ShutdownSignalGuardTest::installOverlapTermThenIntTerminatesSynchronouslyWithSigint()
{
    const int status = waitForChildTermination("install-overlap-term-int");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGINT);
}

void ShutdownSignalGuardTest::installOverlapIntThenTermTerminatesSynchronouslyWithSigterm()
{
    const int status = waitForChildTermination("install-overlap-int-term");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGTERM);
}

void ShutdownSignalGuardTest::installOverlapResumeFirstTermThenIntTerminatesWithSigint()
{
    const int status = waitForChildTermination("install-overlap-resume-term-int");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGINT);
}

void ShutdownSignalGuardTest::installOverlapResumeFirstIntThenTermTerminatesWithSigterm()
{
    const int status = waitForChildTermination("install-overlap-resume-int-term");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGTERM);
}

void ShutdownSignalGuardTest::installOverlapUnpausedTermThenIntTerminatesWithSigint()
{
    for (int i = 0; i < 16; ++i) {
        const int status = waitForChildTermination("install-overlap-unpaused-term-int");
        QVERIFY2(status >= 0, qPrintable(QStringLiteral("Iteration %1 failed to wait").arg(i)));
        QVERIFY2(
            WIFSIGNALED(status),
            qPrintable(QStringLiteral("Iteration %1 expected signal termination, status=%2").arg(i).arg(status)));
        QCOMPARE(WTERMSIG(status), SIGINT);
    }
}

void ShutdownSignalGuardTest::installOverlapUnpausedIntThenTermTerminatesWithSigterm()
{
    for (int i = 0; i < 16; ++i) {
        const int status = waitForChildTermination("install-overlap-unpaused-int-term");
        QVERIFY2(status >= 0, qPrintable(QStringLiteral("Iteration %1 failed to wait").arg(i)));
        QVERIFY2(
            WIFSIGNALED(status),
            qPrintable(QStringLiteral("Iteration %1 expected signal termination, status=%2").arg(i).arg(status)));
        QCOMPARE(WTERMSIG(status), SIGTERM);
    }
}

void ShutdownSignalGuardTest::installOverlapSecondPausedTermThenIntTerminatesSynchronouslyWithSigint()
{
    for (int i = 0; i < 4; ++i) {
        const int status = waitForChildTermination("install-overlap-second-paused-term-int");
        QVERIFY2(status >= 0, qPrintable(QStringLiteral("Iteration %1 failed to wait").arg(i)));
        QVERIFY2(
            WIFSIGNALED(status),
            qPrintable(QStringLiteral("Iteration %1 expected signal termination, status=%2").arg(i).arg(status)));
        QCOMPARE(WTERMSIG(status), SIGINT);
    }
}

void ShutdownSignalGuardTest::installOverlapSecondPausedIntThenTermTerminatesSynchronouslyWithSigterm()
{
    for (int i = 0; i < 4; ++i) {
        const int status = waitForChildTermination("install-overlap-second-paused-int-term");
        QVERIFY2(status >= 0, qPrintable(QStringLiteral("Iteration %1 failed to wait").arg(i)));
        QVERIFY2(
            WIFSIGNALED(status),
            qPrintable(QStringLiteral("Iteration %1 expected signal termination, status=%2").arg(i).arg(status)));
        QCOMPARE(WTERMSIG(status), SIGTERM);
    }
}

void ShutdownSignalGuardTest::overlappingCrossSignalSecondPausedTermThenIntTerminatesSynchronouslyWithSigint()
{
    for (int i = 0; i < 4; ++i) {
        const int status = waitForChildTermination("overlap-second-paused-term-int");
        QVERIFY2(status >= 0, qPrintable(QStringLiteral("Iteration %1 failed to wait").arg(i)));
        QVERIFY2(
            WIFSIGNALED(status),
            qPrintable(QStringLiteral("Iteration %1 expected signal termination, status=%2").arg(i).arg(status)));
        QCOMPARE(WTERMSIG(status), SIGINT);
    }
}

void ShutdownSignalGuardTest::overlappingCrossSignalSecondPausedIntThenTermTerminatesSynchronouslyWithSigterm()
{
    for (int i = 0; i < 4; ++i) {
        const int status = waitForChildTermination("overlap-second-paused-int-term");
        QVERIFY2(status >= 0, qPrintable(QStringLiteral("Iteration %1 failed to wait").arg(i)));
        QVERIFY2(
            WIFSIGNALED(status),
            qPrintable(QStringLiteral("Iteration %1 expected signal termination, status=%2").arg(i).arg(status)));
        QCOMPARE(WTERMSIG(status), SIGTERM);
    }
}

int main(int argc, char **argv)
{
    const QByteArray childMode = qgetenv("MUZAITEN_SIGNAL_GUARD_CHILD_MODE");
    if (childMode == "term-term") {
        return runSignalTerminationChild(argc, argv, SIGTERM, SIGTERM, false);
    }
    if (childMode == "int-int") {
        return runSignalTerminationChild(argc, argv, SIGINT, SIGINT, false);
    }
    if (childMode == "term-int") {
        return runSignalTerminationChild(argc, argv, SIGTERM, SIGINT, true);
    }
    if (childMode == "int-term") {
        return runSignalTerminationChild(argc, argv, SIGINT, SIGTERM, true);
    }
    if (childMode == "overlap-term-int") {
        return runOverlappingCrossSignalChild(argc, argv, SIGTERM, SIGINT);
    }
    if (childMode == "overlap-int-term") {
        return runOverlappingCrossSignalChild(argc, argv, SIGINT, SIGTERM);
    }
    if (childMode == "overlap-second-paused-term-int") {
        return runOverlappingCrossSignalSecondPausedChild(argc, argv, SIGTERM, SIGINT);
    }
    if (childMode == "overlap-second-paused-int-term") {
        return runOverlappingCrossSignalSecondPausedChild(argc, argv, SIGINT, SIGTERM);
    }
    if (childMode == "overlap-resume-term-int") {
        return runOverlappingResumeBeforeTerminateChild(argc, argv, SIGTERM, SIGINT);
    }
    if (childMode == "overlap-resume-int-term") {
        return runOverlappingResumeBeforeTerminateChild(argc, argv, SIGINT, SIGTERM);
    }
    if (childMode == "delayed-write-forced-term-int") {
        return runDelayedWriteDuringForcedTerminationChild(argc, argv, SIGTERM, SIGINT);
    }
    if (childMode == "delayed-write-forced-int-term") {
        return runDelayedWriteDuringForcedTerminationChild(argc, argv, SIGINT, SIGTERM);
    }
    if (childMode == "teardown-term-int") {
        return runTeardownContentionChild(argc, argv, SIGTERM, SIGINT);
    }
    if (childMode == "teardown-int-term") {
        return runTeardownContentionChild(argc, argv, SIGINT, SIGTERM);
    }
    if (childMode == "install-overlap-term-int") {
        return runInstallOverlapChild(argc, argv, SIGTERM, SIGINT, false);
    }
    if (childMode == "install-overlap-int-term") {
        return runInstallOverlapChild(argc, argv, SIGINT, SIGTERM, false);
    }
    if (childMode == "install-overlap-resume-term-int") {
        return runInstallOverlapChild(argc, argv, SIGTERM, SIGINT, true);
    }
    if (childMode == "install-overlap-resume-int-term") {
        return runInstallOverlapChild(argc, argv, SIGINT, SIGTERM, true);
    }
    if (childMode == "install-overlap-unpaused-term-int") {
        return runInstallOverlapUnpausedChild(argc, argv, SIGTERM, SIGINT);
    }
    if (childMode == "install-overlap-unpaused-int-term") {
        return runInstallOverlapUnpausedChild(argc, argv, SIGINT, SIGTERM);
    }
    if (childMode == "install-overlap-second-paused-term-int") {
        return runInstallOverlapSecondPausedChild(argc, argv, SIGTERM, SIGINT);
    }
    if (childMode == "install-overlap-second-paused-int-term") {
        return runInstallOverlapSecondPausedChild(argc, argv, SIGINT, SIGTERM);
    }
    QCoreApplication app(argc, argv);
    ShutdownSignalGuardTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_shutdown_signal_guard.moc"
