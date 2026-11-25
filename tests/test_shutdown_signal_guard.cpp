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

constexpr std::size_t kQuarantineSlotCount = 128;

std::atomic<bool> g_hookEntered{false};
std::atomic<bool> g_hookRelease{false};
std::atomic<ssize_t> g_hookResult{0};
std::atomic<int> g_hookErrno{-1};

std::atomic<bool> g_beforeLoadEntered{false};
std::atomic<bool> g_beforeLoadRelease{false};
std::atomic<int> g_beforeLoadSignal{0};
std::atomic<int> g_multiBeforeLoadSignal{0};
std::atomic<int> g_multiBeforeLoadEntered{0};
std::array<std::atomic<int>, kQuarantineSlotCount> g_multiBeforeLoadReadFds{};

std::atomic<bool> g_beforeClaimEntered{false};
std::atomic<bool> g_beforeClaimRelease{false};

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

void pumpChildEvents(QCoreApplication &app, std::chrono::milliseconds duration)
{
    const auto end = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < end) {
        app.processEvents(QEventLoop::AllEvents, 10);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    app.processEvents(QEventLoop::AllEvents, 10);
}

int runRepeatedSignalChild(int argc, char **argv, int sig, bool waitForCallback)
{
    QCoreApplication app(argc, argv);
    sigset_t unblock{};
    sigemptyset(&unblock);
    sigaddset(&unblock, SIGTERM);
    sigaddset(&unblock, SIGINT);
    ::pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);

    int calls = 0;
    ShutdownSignalGuard guard(&app, [&] { ++calls; });
    ::raise(sig);
    if (waitForCallback) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (calls == 0 && std::chrono::steady_clock::now() < deadline) {
            app.processEvents(QEventLoop::AllEvents, 50);
        }
        if (calls != 1) {
            return 2;
        }
    }
    ::raise(sig);
    return 3;
}

int runOverlappingThenRepeatChild(int argc, char **argv, int pausedSig, int racingSig, int repeatSig)
{
    QCoreApplication app(argc, argv);
    sigset_t both{};
    sigemptyset(&both);
    sigaddset(&both, SIGTERM);
    sigaddset(&both, SIGINT);
    ::pthread_sigmask(SIG_BLOCK, &both, nullptr);

    int calls = 0;
    ShutdownSignalGuard guard(&app, [&] { ++calls; });

    g_beforeClaimEntered.store(false, std::memory_order_release);
    g_beforeClaimRelease.store(false, std::memory_order_release);
    ShutdownSignalGuard::setBeforeClaimFnForTesting(&pausedBeforeClaimHook);

    std::thread worker1([pausedSig] {
        sigset_t unblockPaused{};
        sigemptyset(&unblockPaused);
        sigaddset(&unblockPaused, pausedSig);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockPaused, nullptr);
        ::pthread_kill(::pthread_self(), pausedSig);
    });

    const auto claimDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!g_beforeClaimEntered.load(std::memory_order_acquire)
           && std::chrono::steady_clock::now() < claimDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!g_beforeClaimEntered.load(std::memory_order_acquire)) {
        ::_exit(2);
    }

    ShutdownSignalGuard::setBeforeClaimFnForTesting(nullptr);

    std::thread worker2([racingSig] {
        sigset_t unblockRacing{};
        sigemptyset(&unblockRacing);
        sigaddset(&unblockRacing, racingSig);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockRacing, nullptr);
        ::pthread_kill(::pthread_self(), racingSig);
    });
    worker2.join();

    g_beforeClaimRelease.store(true, std::memory_order_release);
    worker1.join();

    const auto callbackDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (calls == 0 && std::chrono::steady_clock::now() < callbackDeadline) {
        app.processEvents(QEventLoop::AllEvents, 20);
    }
    if (calls != 1) {
        ::_exit(3);
    }
    pumpChildEvents(app, std::chrono::milliseconds(50));
    if (calls != 1) {
        ::_exit(4);
    }

    struct sigaction currentTerm{};
    struct sigaction currentInt{};
    if (::sigaction(SIGTERM, nullptr, &currentTerm) != 0
        || ::sigaction(SIGINT, nullptr, &currentInt) != 0
        || (currentTerm.sa_flags & SA_SIGINFO) != 0
        || (currentInt.sa_flags & SA_SIGINFO) != 0
        || currentTerm.sa_handler != SIG_DFL
        || currentInt.sa_handler != SIG_DFL) {
        ::_exit(5);
    }

    sigset_t unblockRepeat{};
    sigemptyset(&unblockRepeat);
    sigaddset(&unblockRepeat, repeatSig);
    ::pthread_sigmask(SIG_UNBLOCK, &unblockRepeat, nullptr);
    ::raise(repeatSig);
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

    void runDelayedWriteScenario(DelayedWriteOrder order);
    void runDelayedClaimScenario(int retiredSig, int successorSig, bool signalSuccessorFirst);
    void runDelayedBeforeLoadScenario(int firstSig, int secondSig, bool signalSuccessorFirst, int intermediateGuards);
    void runFullQuarantineScenario(int firstSig, int secondSig);
    void runSingleSignalScenario(int sig);
    void runSequentialCrossSignalScenario(int firstSig, int secondSig);

private slots:
    void concurrentWriteDuringTeardownNeverHitsEbadf();
    void delayedWriteAfterNextGuardInstallNeverWakesIt();
    void delayedWriteAfterNextGuardSignalNeverFiresTwice();
    void delayedClaimTermBeforeIdleSuccessorNeverWakesIt();
    void delayedClaimTermBeforeSignaledSuccessorNeverFiresTwice();
    void delayedClaimIntBeforeIdleSuccessorNeverWakesIt();
    void delayedClaimIntBeforeSignaledSuccessorNeverFiresTwice();
    void delayedCrossSignalTermThenIntBeforeLoadNeverWakesIdleSuccessor();
    void delayedCrossSignalTermThenIntBeforeLoadNeverFiresSignaledSuccessorTwice();
    void delayedCrossSignalIntThenTermBeforeLoadNeverWakesIdleSuccessor();
    void delayedCrossSignalIntThenTermBeforeLoadNeverFiresSignaledSuccessorTwice();
    void delayedBeforeLoadSkipsQuarantinedSlotAcrossRingWrap();
    void fullSlotQuarantineRefusesReuseUntilHandlerCompletesTermThenInt();
    void fullSlotQuarantineRefusesReuseUntilHandlerCompletesIntThenTerm();
    void singleSigtermInvokesCallbackOnce();
    void singleSigintInvokesCallbackOnce();
    void sequentialCrossSignalTermThenIntInvokesCallbackOnce();
    void sequentialCrossSignalIntThenTermInvokesCallbackOnce();
    void simultaneousTermAndIntInvokeCallbackOnceAndResetBothDispositions();
    void callbackMayDestroyGuard();
    void repeatedSigtermTerminatesViaDefaultDisposition();
    void repeatedSigtermAfterCallbackTerminatesViaDefaultDisposition();
    void repeatedSigintTerminatesViaDefaultDisposition();
    void repeatedSigintAfterCallbackTerminatesViaDefaultDisposition();
    void overlappingSignalsAllowSingleCallbackAndRepeatSigtermTerminates();
    void overlappingSignalsAllowSingleCallbackAndRepeatSigintTerminates();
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
        if (worker.joinable()) {
            worker.join();
        }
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

void ShutdownSignalGuardTest::runDelayedClaimScenario(int retiredSig, int successorSig, bool signalSuccessorFirst)
{
    const int otherSuccessorSig = (successorSig == SIGTERM) ? SIGINT : SIGTERM;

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

    const auto previousBeforeClaim = ShutdownSignalGuard::setBeforeClaimFnForTesting(&pausedBeforeClaimHook);
    const auto restoreBeforeClaim = qScopeGuard([&] {
        g_beforeClaimRelease.store(true, std::memory_order_release);
        ShutdownSignalGuard::setBeforeClaimFnForTesting(previousBeforeClaim);
    });

    int guard1Calls = 0;
    auto guard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guard1Calls; });

    struct sigaction guard1Action{};
    QCOMPARE(::sigaction(retiredSig, nullptr, &guard1Action), 0);
    QVERIFY(guard1Action.sa_handler != SIG_DFL);

    std::thread worker([retiredSig] {
        sigset_t unblockRetired{};
        sigemptyset(&unblockRetired);
        sigaddset(&unblockRetired, retiredSig);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockRetired, nullptr);
        ::pthread_kill(::pthread_self(), retiredSig);
    });
    const auto joinWorker = qScopeGuard([&] {
        g_beforeClaimRelease.store(true, std::memory_order_release);
        if (worker.joinable()) {
            worker.join();
        }
    });

    QVERIFY(QTest::qWaitFor([] { return g_beforeClaimEntered.load(std::memory_order_acquire); }, 5000));

    // Destroy the first guard while its signal handler is paused after loading
    // the initial generation state and before claiming signal receipt.
    guard.reset();
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);

    ShutdownSignalGuard::setBeforeClaimFnForTesting(previousBeforeClaim);

    int guard2Calls = 0;
    auto secondGuard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guard2Calls; });

    struct sigaction secondGuardTarget{};
    struct sigaction secondGuardOther{};
    QCOMPARE(::sigaction(successorSig, nullptr, &secondGuardTarget), 0);
    QCOMPARE(::sigaction(otherSuccessorSig, nullptr, &secondGuardOther), 0);
    QVERIFY(secondGuardTarget.sa_handler != SIG_DFL);
    QVERIFY(secondGuardOther.sa_handler != SIG_DFL);
    QVERIFY(secondGuardTarget.sa_handler != guard1Action.sa_handler);

    sigset_t unblockSuccessor{};
    sigemptyset(&unblockSuccessor);
    sigaddset(&unblockSuccessor, successorSig);

    if (signalSuccessorFirst) {
        QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockSuccessor, nullptr), 0);
        QCOMPARE(::raise(successorSig), 0);
        QTRY_COMPARE(guard2Calls, 1);

        g_beforeClaimRelease.store(true, std::memory_order_release);
        worker.join();
        QTest::qWait(50);

        struct sigaction currentTarget{};
        struct sigaction currentOther{};
        QCOMPARE(::sigaction(successorSig, nullptr, &currentTarget), 0);
        QCOMPARE(::sigaction(otherSuccessorSig, nullptr, &currentOther), 0);
        QVERIFY(currentTarget.sa_handler == SIG_DFL);
        QVERIFY(currentOther.sa_handler == secondGuardOther.sa_handler);
        QCOMPARE(guard1Calls, 0);
        QCOMPARE(guard2Calls, 1);
    } else {
        g_beforeClaimRelease.store(true, std::memory_order_release);
        worker.join();
        QTest::qWait(50);

        struct sigaction currentTarget{};
        struct sigaction currentOther{};
        QCOMPARE(::sigaction(successorSig, nullptr, &currentTarget), 0);
        QCOMPARE(::sigaction(otherSuccessorSig, nullptr, &currentOther), 0);
        QVERIFY(currentTarget.sa_handler == secondGuardTarget.sa_handler);
        QVERIFY(currentOther.sa_handler == secondGuardOther.sa_handler);
        QCOMPARE(guard1Calls, 0);
        QCOMPARE(guard2Calls, 0);

        // After ignoring the retired guard's signal, a real signal for the
        // successor guard must still fire its callback exactly once.
        QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockSuccessor, nullptr), 0);
        QCOMPARE(::raise(successorSig), 0);
        QTRY_COMPARE(guard2Calls, 1);
        QTest::qWait(50);
        QCOMPARE(guard2Calls, 1);
    }

    secondGuard.reset();
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);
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
        if (worker.joinable()) {
            worker.join();
        }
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
    // must not wake it, and must free that slot for reuse.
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

void ShutdownSignalGuardTest::runSingleSignalScenario(int sig)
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

    sigset_t unblockTarget{};
    sigemptyset(&unblockTarget);
    sigaddset(&unblockTarget, sig);
    sigset_t previousMask{};
    QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockTarget, &previousMask), 0);
    const auto restoreMask = qScopeGuard([&] {
        ::pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
    });

    int calls = 0;
    auto guard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++calls; });

    struct sigaction guardOther{};
    QCOMPARE(::sigaction(otherSig, nullptr, &guardOther), 0);
    QVERIFY(guardOther.sa_handler != SIG_DFL);

    QCOMPARE(::raise(sig), 0);
    QTRY_COMPARE(calls, 1);
    QTest::qWait(50);
    QCOMPARE(calls, 1);

    struct sigaction currentTarget{};
    struct sigaction currentOther{};
    QCOMPARE(::sigaction(sig, nullptr, &currentTarget), 0);
    QCOMPARE(::sigaction(otherSig, nullptr, &currentOther), 0);
    QVERIFY(currentTarget.sa_handler == SIG_DFL);
    QVERIFY(currentOther.sa_handler == guardOther.sa_handler);

    guard.reset();
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);
}

void ShutdownSignalGuardTest::runSequentialCrossSignalScenario(int firstSig, int secondSig)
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

    sigset_t unblockBoth{};
    sigemptyset(&unblockBoth);
    sigaddset(&unblockBoth, SIGTERM);
    sigaddset(&unblockBoth, SIGINT);
    sigset_t previousMask{};
    QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &unblockBoth, &previousMask), 0);
    const auto restoreMask = qScopeGuard([&] {
        ::pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
    });

    int calls = 0;
    auto guard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++calls; });

    QCOMPARE(::raise(firstSig), 0);
    QTRY_COMPARE(calls, 1);

    QCOMPARE(::raise(secondSig), 0);
    QTest::qWait(50);
    QCOMPARE(calls, 1);

    struct sigaction currentFirst{};
    struct sigaction currentSecond{};
    QCOMPARE(::sigaction(firstSig, nullptr, &currentFirst), 0);
    QCOMPARE(::sigaction(secondSig, nullptr, &currentSecond), 0);
    QVERIFY(currentFirst.sa_handler == SIG_DFL);
    QVERIFY(currentSecond.sa_handler == SIG_DFL);

    guard.reset();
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

void ShutdownSignalGuardTest::delayedClaimTermBeforeIdleSuccessorNeverWakesIt()
{
    runDelayedClaimScenario(SIGTERM, SIGINT, false);
}

void ShutdownSignalGuardTest::delayedClaimTermBeforeSignaledSuccessorNeverFiresTwice()
{
    runDelayedClaimScenario(SIGTERM, SIGINT, true);
}

void ShutdownSignalGuardTest::delayedClaimIntBeforeIdleSuccessorNeverWakesIt()
{
    runDelayedClaimScenario(SIGINT, SIGTERM, false);
}

void ShutdownSignalGuardTest::delayedClaimIntBeforeSignaledSuccessorNeverFiresTwice()
{
    runDelayedClaimScenario(SIGINT, SIGTERM, true);
}

void ShutdownSignalGuardTest::delayedCrossSignalTermThenIntBeforeLoadNeverWakesIdleSuccessor()
{
    runDelayedBeforeLoadScenario(SIGTERM, SIGINT, false, 0);
}

void ShutdownSignalGuardTest::delayedCrossSignalTermThenIntBeforeLoadNeverFiresSignaledSuccessorTwice()
{
    runDelayedBeforeLoadScenario(SIGTERM, SIGINT, true, 0);
}

void ShutdownSignalGuardTest::delayedCrossSignalIntThenTermBeforeLoadNeverWakesIdleSuccessor()
{
    runDelayedBeforeLoadScenario(SIGINT, SIGTERM, false, 0);
}

void ShutdownSignalGuardTest::delayedCrossSignalIntThenTermBeforeLoadNeverFiresSignaledSuccessorTwice()
{
    runDelayedBeforeLoadScenario(SIGINT, SIGTERM, true, 0);
}

void ShutdownSignalGuardTest::delayedBeforeLoadSkipsQuarantinedSlotAcrossRingWrap()
{
    runDelayedBeforeLoadScenario(SIGTERM, SIGINT, true, 140);
}

void ShutdownSignalGuardTest::fullSlotQuarantineRefusesReuseUntilHandlerCompletesTermThenInt()
{
    runFullQuarantineScenario(SIGTERM, SIGINT);
}

void ShutdownSignalGuardTest::fullSlotQuarantineRefusesReuseUntilHandlerCompletesIntThenTerm()
{
    runFullQuarantineScenario(SIGINT, SIGTERM);
}

void ShutdownSignalGuardTest::singleSigtermInvokesCallbackOnce()
{
    runSingleSignalScenario(SIGTERM);
}

void ShutdownSignalGuardTest::singleSigintInvokesCallbackOnce()
{
    runSingleSignalScenario(SIGINT);
}

void ShutdownSignalGuardTest::sequentialCrossSignalTermThenIntInvokesCallbackOnce()
{
    runSequentialCrossSignalScenario(SIGTERM, SIGINT);
}

void ShutdownSignalGuardTest::sequentialCrossSignalIntThenTermInvokesCallbackOnce()
{
    runSequentialCrossSignalScenario(SIGINT, SIGTERM);
}

void ShutdownSignalGuardTest::simultaneousTermAndIntInvokeCallbackOnceAndResetBothDispositions()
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

    for (int i = 0; i < 16; ++i) {
        int calls = 0;
        auto guard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++calls; });

        std::atomic<int> ready{0};
        std::atomic<bool> go{false};

        auto spawnWorker = [&](int sig) {
            return std::thread([sig, &ready, &go] {
                sigset_t unblockSig{};
                sigemptyset(&unblockSig);
                sigaddset(&unblockSig, sig);
                ::pthread_sigmask(SIG_UNBLOCK, &unblockSig, nullptr);
                ready.fetch_add(1, std::memory_order_acq_rel);
                while (!go.load(std::memory_order_acquire)) {
                }
                ::pthread_kill(::pthread_self(), sig);
            });
        };

        std::thread termWorker = spawnWorker(SIGTERM);
        std::thread intWorker = spawnWorker(SIGINT);
        while (ready.load(std::memory_order_acquire) < 2) {
            std::this_thread::yield();
        }
        go.store(true, std::memory_order_release);
        termWorker.join();
        intWorker.join();

        struct sigaction currentTerm{};
        struct sigaction currentInt{};
        QCOMPARE(::sigaction(SIGTERM, nullptr, &currentTerm), 0);
        QCOMPARE(::sigaction(SIGINT, nullptr, &currentInt), 0);
        QVERIFY(currentTerm.sa_handler == SIG_DFL);
        QVERIFY(currentInt.sa_handler == SIG_DFL);

        QTRY_COMPARE(calls, 1);
        QTest::qWait(20);
        QCOMPARE(calls, 1);

        guard.reset();
        verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
        verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);
    }
}

void ShutdownSignalGuardTest::callbackMayDestroyGuard()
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
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);
}

void ShutdownSignalGuardTest::repeatedSigtermTerminatesViaDefaultDisposition()
{
    const int status = waitForChildTermination("term-term");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGTERM);
}

void ShutdownSignalGuardTest::repeatedSigtermAfterCallbackTerminatesViaDefaultDisposition()
{
    const int status = waitForChildTermination("term-term-after-callback");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGTERM);
}

void ShutdownSignalGuardTest::repeatedSigintTerminatesViaDefaultDisposition()
{
    const int status = waitForChildTermination("int-int");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGINT);
}

void ShutdownSignalGuardTest::repeatedSigintAfterCallbackTerminatesViaDefaultDisposition()
{
    const int status = waitForChildTermination("int-int-after-callback");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGINT);
}

void ShutdownSignalGuardTest::overlappingSignalsAllowSingleCallbackAndRepeatSigtermTerminates()
{
    const int status = waitForChildTermination("overlap-repeat-term");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGTERM);
}

void ShutdownSignalGuardTest::overlappingSignalsAllowSingleCallbackAndRepeatSigintTerminates()
{
    const int status = waitForChildTermination("overlap-repeat-int");
    QVERIFY(status >= 0);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGINT);
}

int main(int argc, char **argv)
{
    const QByteArray childMode = qgetenv("MUZAITEN_SIGNAL_GUARD_CHILD_MODE");
    if (childMode == "term-term") {
        return runRepeatedSignalChild(argc, argv, SIGTERM, false);
    }
    if (childMode == "term-term-after-callback") {
        return runRepeatedSignalChild(argc, argv, SIGTERM, true);
    }
    if (childMode == "int-int") {
        return runRepeatedSignalChild(argc, argv, SIGINT, false);
    }
    if (childMode == "int-int-after-callback") {
        return runRepeatedSignalChild(argc, argv, SIGINT, true);
    }
    if (childMode == "overlap-repeat-term") {
        return runOverlappingThenRepeatChild(argc, argv, SIGTERM, SIGINT, SIGTERM);
    }
    if (childMode == "overlap-repeat-int") {
        return runOverlappingThenRepeatChild(argc, argv, SIGINT, SIGTERM, SIGINT);
    }
    QCoreApplication app(argc, argv);
    ShutdownSignalGuardTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_shutdown_signal_guard.moc"
