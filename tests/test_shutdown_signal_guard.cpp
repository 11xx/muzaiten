#include "app/ShutdownSignalGuard.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QFile>
#include <QScopeGuard>
#include <QTest>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <memory>
#include <pthread.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {

std::atomic<bool> g_hookEntered{false};
std::atomic<bool> g_hookRelease{false};
std::atomic<ssize_t> g_hookResult{0};
std::atomic<int> g_hookErrno{-1};
std::atomic<bool> g_beforeLoadEntered{false};
std::atomic<bool> g_beforeLoadRelease{false};
std::atomic<int> g_beforeLoadSignal{0};
std::atomic<bool> g_beforeClaimEntered{false};
std::atomic<bool> g_beforeClaimRelease{false};
std::atomic<bool> g_beforeTerminateEntered{false};
std::atomic<bool> g_beforeTerminateRelease{false};
std::atomic<int> g_beforeTerminateSignal{0};
std::atomic<bool> g_teardownStarted{false};
std::atomic<bool> g_teardownFinished{false};
std::atomic<bool> g_raiseCalled{false};
std::atomic<int> g_raiseSignal{0};
std::atomic<bool> g_raiseSawDefaultHandler{false};
std::atomic<bool> g_raiseSawUnblockedSignal{false};
std::atomic<bool> g_raiseSawTeardownIncomplete{false};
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

void pausedBeforeClaimHook()
{
    g_beforeClaimEntered.store(true, std::memory_order_release);
    while (!g_beforeClaimRelease.load(std::memory_order_acquire)) {
    }
}

void pausedBeforeTerminateHook(int sig)
{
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
    void runTeardownWaitsForForcedTerminationScenario(int firstSig, int secondSig);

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
    void teardownWaitsForInFlightForcedTerminationTermThenInt();
    void teardownWaitsForInFlightForcedTerminationIntThenTerm();
    void firstSignalInvokesCallback();
    void callbackMayDestroyGuard();
    void secondSignalRestoresDefaultAndTerminates();
    void secondSigintTerminatesWithSigint();
    void crossSignalTermThenIntTerminatesWithSigint();
    void crossSignalIntThenTermTerminatesWithSigterm();
    void forcedTerminationDuringTeardownTerminatesSynchronouslyTermThenInt();
    void forcedTerminationDuringTeardownTerminatesSynchronouslyIntThenTerm();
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

void ShutdownSignalGuardTest::teardownWaitsForInFlightForcedTerminationTermThenInt()
{
    runTeardownWaitsForForcedTerminationScenario(SIGTERM, SIGINT);
}

void ShutdownSignalGuardTest::teardownWaitsForInFlightForcedTerminationIntThenTerm()
{
    runTeardownWaitsForForcedTerminationScenario(SIGINT, SIGTERM);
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
    if (childMode == "teardown-term-int") {
        return runTeardownContentionChild(argc, argv, SIGTERM, SIGINT);
    }
    if (childMode == "teardown-int-term") {
        return runTeardownContentionChild(argc, argv, SIGINT, SIGTERM);
    }
    QCoreApplication app(argc, argv);
    ShutdownSignalGuardTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_shutdown_signal_guard.moc"
