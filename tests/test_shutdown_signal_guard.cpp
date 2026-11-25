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

private slots:
    void concurrentWriteDuringTeardownNeverHitsEbadf();
    void firstSignalInvokesCallback();
    void secondSignalRestoresDefaultAndTerminates();
};

void ShutdownSignalGuardTest::concurrentWriteDuringTeardownNeverHitsEbadf()
{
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

    // Destroy the guard on the Qt thread while the worker thread's signal
    // handler is paused right before write(). The process-lifetime pipe must
    // remain valid so the resumed write() succeeds without EBADF.
    guard.reset();
    g_hookRelease.store(true, std::memory_order_release);
    worker.join();

    QCOMPARE(g_hookResult.load(std::memory_order_acquire), ssize_t(1));
    QCOMPARE(g_hookErrno.load(std::memory_order_acquire), 0);
    QCOMPARE(guard1Calls, 0);

    // A subsequent guard must drain any trailing bytes written after the prior
    // guard's teardown instead of firing a spurious shutdown callback.
    ShutdownSignalGuard::setWriteFnForTesting(previousWrite);
    int guard2Calls = 0;
    ShutdownSignalGuard secondGuard(this, [&] { ++guard2Calls; });
    QTest::qWait(50);
    QCOMPARE(guard2Calls, 0);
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
