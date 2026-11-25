#include "app/ShutdownSignalGuard.h"

#include <QCoreApplication>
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
std::atomic<bool> g_beforeClaimEntered{false};
std::atomic<bool> g_beforeClaimRelease{false};
static_assert(std::atomic<bool>::is_always_lock_free);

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

int runSecondSignalChild(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    sigset_t unblock{};
    sigemptyset(&unblock);
    sigaddset(&unblock, SIGTERM);
    ::pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);

    int calls = 0;
    ShutdownSignalGuard guard(&app, [&] { ++calls; });
    ::raise(SIGTERM);
    ::raise(SIGTERM);
    return 0;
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
        ReleaseSecondSignalAfterSecondGuard,
    };

    void runDelayedWriteScenario(DelayedWriteOrder order);
    void runDelayedClaimScenario(DelayedClaimOrder order);

private slots:
    void concurrentWriteDuringTeardownNeverHitsEbadf();
    void delayedWriteAfterNextGuardInstallNeverWakesIt();
    void delayedWriteAfterNextGuardSignalNeverFiresTwice();
    void delayedClaimAfterNextGuardInstallNeverWakesIt();
    void delayedClaimAfterNextGuardSignalNeverTerminates();
    void delayedSecondSignalAfterNextGuardInstallNeverTerminates();
    void firstSignalInvokesCallback();
    void callbackMayDestroyGuard();
    void secondSignalRestoresDefaultAndTerminates();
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

    sigset_t blockTerm{};
    sigemptyset(&blockTerm);
    sigaddset(&blockTerm, SIGTERM);
    sigset_t previousMask{};
    QCOMPARE(::pthread_sigmask(SIG_BLOCK, &blockTerm, &previousMask), 0);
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

    if (order == DelayedClaimOrder::ReleaseSecondSignalAfterSecondGuard) {
        QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &blockTerm, nullptr), 0);
        QCOMPARE(::raise(SIGTERM), 0);
        QTRY_COMPARE(guard1Calls, 1);
        QCOMPARE(::pthread_sigmask(SIG_BLOCK, &blockTerm, nullptr), 0);
    }

    ShutdownSignalGuard::setBeforeClaimFnForTesting(&pausedBeforeClaimHook);

    std::thread worker([&] {
        sigset_t unblockTerm{};
        sigemptyset(&unblockTerm);
        sigaddset(&unblockTerm, SIGTERM);
        ::pthread_sigmask(SIG_UNBLOCK, &unblockTerm, nullptr);
        ::pthread_kill(::pthread_self(), SIGTERM);
    });
    const auto joinWorker = qScopeGuard([&] {
        g_beforeClaimRelease.store(true, std::memory_order_release);
        if (worker.joinable()) worker.join();
    });

    QVERIFY(QTest::qWaitFor([] { return g_beforeClaimEntered.load(std::memory_order_acquire); }, 5000));

    // Destroy the first guard while its signal handler is paused after loading
    // the initial generation state and before claiming or re-raising.
    guard.reset();
    verifyRestoredAction(SIGTERM, installedTerm, SIGUSR1, SIGUSR2);
    verifyRestoredAction(SIGINT, installedInt, SIGUSR2, SIGUSR1);

    ShutdownSignalGuard::setBeforeClaimFnForTesting(previousBeforeClaim);

    secondGuard = std::make_unique<ShutdownSignalGuard>(this, [&] { ++guard2Calls; });
    struct sigaction secondGuardTerm{};
    QCOMPARE(::sigaction(SIGTERM, nullptr, &secondGuardTerm), 0);
    QVERIFY(secondGuardTerm.sa_handler != SIG_DFL);

    if (order == DelayedClaimOrder::ReleaseAfterSecondGuardSignal) {
        QCOMPARE(::pthread_sigmask(SIG_UNBLOCK, &blockTerm, nullptr), 0);
        QCOMPARE(::raise(SIGTERM), 0);
        QTRY_COMPARE(guard2Calls, 1);

        g_beforeClaimRelease.store(true, std::memory_order_release);
        worker.join();
        QTest::qWait(50);

        struct sigaction currentTerm{};
        QCOMPARE(::sigaction(SIGTERM, nullptr, &currentTerm), 0);
        QVERIFY(currentTerm.sa_handler == secondGuardTerm.sa_handler);
        QCOMPARE(guard1Calls, 0);
        QCOMPARE(guard2Calls, 1);
    } else {
        g_beforeClaimRelease.store(true, std::memory_order_release);
        worker.join();
        QTest::qWait(50);

        struct sigaction currentTerm{};
        QCOMPARE(::sigaction(SIGTERM, nullptr, &currentTerm), 0);
        QVERIFY(currentTerm.sa_handler == secondGuardTerm.sa_handler);
        QCOMPARE(guard1Calls, order == DelayedClaimOrder::ReleaseSecondSignalAfterSecondGuard ? 1 : 0);
        QCOMPARE(guard2Calls, 0);

        // After ignoring the retired guard's signal, a real SIGTERM for the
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
    runDelayedClaimScenario(DelayedClaimOrder::ReleaseSecondSignalAfterSecondGuard);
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
    const QByteArray exe = QFile::encodeName(QCoreApplication::applicationFilePath());
    const pid_t pid = ::fork();
    QVERIFY(pid >= 0);
    if (pid == 0) {
        ::setenv("MUZAITEN_SIGNAL_GUARD_SECOND_SIGNAL_CHILD", "1", 1);
        char *const args[] = {const_cast<char *>(exe.constData()), nullptr};
        ::execv(exe.constData(), args);
        ::_exit(127);
    }

    int status = 0;
    pid_t waited = -1;
    do {
        waited = ::waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    QCOMPARE(waited, pid);
    QVERIFY2(WIFSIGNALED(status), qPrintable(QStringLiteral("Expected signal termination, status=%1").arg(status)));
    QCOMPARE(WTERMSIG(status), SIGTERM);
}

int main(int argc, char **argv)
{
    if (qEnvironmentVariableIntValue("MUZAITEN_SIGNAL_GUARD_SECOND_SIGNAL_CHILD") == 1) {
        return runSecondSignalChild(argc, argv);
    }
    QCoreApplication app(argc, argv);
    ShutdownSignalGuardTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_shutdown_signal_guard.moc"
