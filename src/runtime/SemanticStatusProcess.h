#pragma once

#include "native/EventLoop.h"

#include <QByteArray>
#include <QString>
#include <QStringList>

#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

// Native POSIX subprocess wrapper driven by muzaiten::native::EventLoop
// (pipe2 + pidfd + epoll). Creates a dedicated session by default so cancel()
// reaps the entire descendant process group without leaking helpers.
class SemanticStatusProcess final {
public:
    enum ProcessState {
        NotRunning = 0,
        Starting = 1,
        Running = 2,
    };

    enum ExitStatus {
        NormalExit = 0,
        CrashExit = 1,
    };

    std::function<void()> onReadyReadStdout;
    std::function<void()> onReadyReadStderr;
    std::function<void(int exitCode, ExitStatus status)> onFinished;
    std::function<void(const QString &error)> onFailedToStart;

    SemanticStatusProcess() = default;

    ~SemanticStatusProcess()
    {
        m_alive.invalidate();
        if (m_pid > 0) {
            killOwnedGroup();
            int st = 0;
            while (::waitpid(m_pid, &st, 0) < 0 && errno == EINTR) {}
            m_pid = -1;
        }
        cleanupFds();
    }

    SemanticStatusProcess(const SemanticStatusProcess &) = delete;
    SemanticStatusProcess &operator=(const SemanticStatusProcess &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    void setCreateNewSession(bool enable) { m_createNewSession = enable; }
    void setProgram(const QString &program) { m_program = program; }
    void setArguments(const QStringList &arguments) { m_arguments = arguments; }

    ProcessState state() const { return m_state; }
    ExitStatus exitStatus() const { return m_exitStatus; }
    int exitCode() const { return m_exitCode; }
    qint64 processId() const { return m_pid > 0 ? static_cast<qint64>(m_pid) : 0; }
    QString errorString() const { return m_errorString; }

    QByteArray readAllStandardOutput()
    {
        drainPipe(m_stdoutFd, m_stdoutRegistered, m_stdoutBuf, false);
        QByteArray out;
        out.swap(m_stdoutBuf);
        return out;
    }

    QByteArray readAllStandardError()
    {
        drainPipe(m_stderrFd, m_stderrRegistered, m_stderrBuf, false);
        QByteArray out;
        out.swap(m_stderrBuf);
        return out;
    }

    void start(const QString &program, const QStringList &arguments)
    {
        m_program = program;
        m_arguments = arguments;
        start();
    }

    void start()
    {
        if (m_state != NotRunning) return;
        m_loop = &muzaiten::native::EventLoop::requireCurrent();
        m_stdoutBuf.clear();
        m_stderrBuf.clear();
        m_errorString.clear();
        m_exitCode = 0;
        m_exitStatus = NormalExit;

        const std::string resolved = resolveExecutable(m_program.toStdString());
        if (resolved.empty()) {
            scheduleStartFailure(QStringLiteral("Executable not found: %1").arg(m_program));
            return;
        }

        int stdoutPipe[2] = {-1, -1};
        int stderrPipe[2] = {-1, -1};
        int errPipe[2] = {-1, -1};
        if (::pipe2(stdoutPipe, O_CLOEXEC) != 0) {
            scheduleStartFailure(QString::fromLocal8Bit(std::strerror(errno)));
            return;
        }
        if (::pipe2(stderrPipe, O_CLOEXEC) != 0) {
            ::close(stdoutPipe[0]);
            ::close(stdoutPipe[1]);
            scheduleStartFailure(QString::fromLocal8Bit(std::strerror(errno)));
            return;
        }
        if (::pipe2(errPipe, O_CLOEXEC) != 0) {
            ::close(stdoutPipe[0]);
            ::close(stdoutPipe[1]);
            ::close(stderrPipe[0]);
            ::close(stderrPipe[1]);
            scheduleStartFailure(QString::fromLocal8Bit(std::strerror(errno)));
            return;
        }

        std::vector<std::string> argStorage;
        argStorage.reserve(static_cast<size_t>(m_arguments.size()) + 1);
        argStorage.push_back(resolved);
        for (const QString &a : m_arguments) {
            argStorage.push_back(a.toStdString());
        }
        std::vector<char *> argv;
        argv.reserve(argStorage.size() + 1);
        for (std::string &s : argStorage) {
            argv.push_back(s.data());
        }
        argv.push_back(nullptr);

        const pid_t child = ::fork();
        if (child < 0) {
            const int err = errno;
            ::close(stdoutPipe[0]);
            ::close(stdoutPipe[1]);
            ::close(stderrPipe[0]);
            ::close(stderrPipe[1]);
            ::close(errPipe[0]);
            ::close(errPipe[1]);
            scheduleStartFailure(QString::fromLocal8Bit(std::strerror(err)));
            return;
        }

        if (child == 0) {
            ::close(stdoutPipe[0]);
            ::close(stderrPipe[0]);
            ::close(errPipe[0]);
            if (m_createNewSession) {
                (void)::setsid();
            }
            const int devNull = ::open("/dev/null", O_RDONLY);
            if (devNull >= 0) {
                (void)::dup2(devNull, STDIN_FILENO);
                if (devNull != STDIN_FILENO) ::close(devNull);
            }
            if (::dup2(stdoutPipe[1], STDOUT_FILENO) < 0 || ::dup2(stderrPipe[1], STDERR_FILENO) < 0) {
                const int err = errno;
                (void)::write(errPipe[1], &err, sizeof(err));
                ::_exit(127);
            }
            if (stdoutPipe[1] > STDERR_FILENO) ::close(stdoutPipe[1]);
            if (stderrPipe[1] > STDERR_FILENO) ::close(stderrPipe[1]);
            ::execv(resolved.c_str(), argv.data());
            const int err = errno;
            (void)::write(errPipe[1], &err, sizeof(err));
            ::_exit(127);
        }

        ::close(stdoutPipe[1]);
        ::close(stderrPipe[1]);
        ::close(errPipe[1]);

        int execErr = 0;
        ssize_t errRead = 0;
        do {
            errRead = ::read(errPipe[0], &execErr, sizeof(execErr));
        } while (errRead < 0 && errno == EINTR);
        ::close(errPipe[0]);

        if (errRead > 0) {
            ::close(stdoutPipe[0]);
            ::close(stderrPipe[0]);
            int st = 0;
            while (::waitpid(child, &st, 0) < 0 && errno == EINTR) {}
            scheduleStartFailure(QString::fromLocal8Bit(std::strerror(execErr)));
            return;
        }

        setNonBlocking(stdoutPipe[0]);
        setNonBlocking(stderrPipe[0]);
        m_pid = child;
        m_stdoutFd = stdoutPipe[0];
        m_stderrFd = stderrPipe[0];
        m_state = Running;

        const auto token = m_alive.token();
        m_stdoutRegistered = m_loop->addFd(m_stdoutFd, EPOLLIN | EPOLLHUP | EPOLLERR, [this, token](uint32_t) {
            if (token.alive()) {
                drainPipe(m_stdoutFd, m_stdoutRegistered, m_stdoutBuf, true);
            }
        });
        m_stderrRegistered = m_loop->addFd(m_stderrFd, EPOLLIN | EPOLLHUP | EPOLLERR, [this, token](uint32_t) {
            if (token.alive()) {
                drainPipe(m_stderrFd, m_stderrRegistered, m_stderrBuf, false);
            }
        });

#ifdef SYS_pidfd_open
        m_pidFd = static_cast<int>(::syscall(SYS_pidfd_open, m_pid, 0));
#endif
        if (m_pidFd >= 0) {
            (void)::fcntl(m_pidFd, F_SETFD, FD_CLOEXEC);
            m_pidRegistered = m_loop->addFd(m_pidFd, EPOLLIN | EPOLLHUP | EPOLLERR, [this, token](uint32_t) {
                if (token.alive()) {
                    handleExit();
                }
            });
        } else {
            m_pollTimer.setLoop(m_loop);
            m_pollTimer.setSingleShot(false);
            m_pollTimer.setInterval(20);
            m_pollTimer.onTimeout([this, token]() {
                if (token.alive()) {
                    pollChildExit();
                }
            });
            m_pollTimer.start();
        }

        if (m_cancelRequested) {
            killOwnedGroup();
        }
    }

    void terminate()
    {
        if (m_state != Running || m_pid <= 0) return;
        if (m_createNewSession) {
            (void)::kill(-m_pid, SIGTERM);
        }
        (void)::kill(m_pid, SIGTERM);
    }

    void kill()
    {
        if (m_state != Running || m_pid <= 0) return;
        killOwnedGroup();
    }

    void cancel()
    {
        m_cancelRequested = true;
        if (m_state == Running) {
            killOwnedGroup();
        }
    }

private:
    static void setNonBlocking(int fd)
    {
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) {
            (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
    }

    static std::string resolveExecutable(const std::string &name)
    {
        if (name.empty()) return {};
        const auto isExec = [](const std::filesystem::path &candidate) {
            struct stat st{};
            return ::stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(candidate.c_str(), X_OK) == 0;
        };
        if (name.find('/') != std::string::npos) {
            return isExec(std::filesystem::path(name)) ? name : std::string{};
        }
        const char *pathEnv = std::getenv("PATH");
        if (pathEnv == nullptr || pathEnv[0] == '\0') return {};
        std::string_view remaining(pathEnv);
        while (!remaining.empty()) {
            const size_t sep = remaining.find(':');
            const std::string_view dir = (sep == std::string_view::npos) ? remaining : remaining.substr(0, sep);
            const auto candidate = (dir.empty() ? std::filesystem::path(".") : std::filesystem::path(dir)) / name;
            if (isExec(candidate)) return candidate.string();
            if (sep == std::string_view::npos) break;
            remaining.remove_prefix(sep + 1);
        }
        return {};
    }

    void scheduleStartFailure(const QString &msg)
    {
        m_errorString = msg;
        m_state = NotRunning;
        auto *loop = m_loop != nullptr ? m_loop : &muzaiten::native::EventLoop::requireCurrent();
        const auto token = m_alive.token();
        muzaiten::native::postGuarded(*loop, token, [this, msg] {
            if (onFailedToStart) {
                onFailedToStart(msg);
            }
        });
    }

    void killOwnedGroup()
    {
        if (m_state != Running || m_pid <= 0) return;
        if (m_createNewSession) {
            (void)::kill(-m_pid, SIGKILL);
        }
        (void)::kill(m_pid, SIGKILL);
    }

    void closeWatchedFd(int &fd, bool &registered)
    {
        if (registered && m_loop != nullptr && fd >= 0) {
            m_loop->removeFd(fd);
        }
        registered = false;
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }

    void drainPipe(int &fd, bool &registered, QByteArray &buf, bool isStdout)
    {
        if (fd < 0) return;
        bool gotData = false;
        char tmp[16384];
        for (;;) {
            const ssize_t n = ::read(fd, tmp, sizeof(tmp));
            if (n > 0) {
                buf.append(tmp, static_cast<qsizetype>(n));
                gotData = true;
                continue;
            }
            if (n == 0) {
                closeWatchedFd(fd, registered);
                break;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            closeWatchedFd(fd, registered);
            break;
        }
        if (gotData) {
            if (isStdout && onReadyReadStdout) {
                onReadyReadStdout();
            } else if (!isStdout && onReadyReadStderr) {
                onReadyReadStderr();
            }
        }
    }

    void pollChildExit()
    {
        if (m_pid <= 0) return;
        int wstatus = 0;
        const pid_t res = ::waitpid(m_pid, &wstatus, WNOHANG);
        if (res == m_pid) {
            completeExit(wstatus);
        } else if (res < 0 && errno != EINTR) {
            completeExit(0);
        }
    }

    void handleExit()
    {
        if (m_pid <= 0) return;
        int wstatus = 0;
        pid_t res = 0;
        do {
            res = ::waitpid(m_pid, &wstatus, WNOHANG);
        } while (res < 0 && errno == EINTR);
        if (res == 0) {
            do {
                res = ::waitpid(m_pid, &wstatus, 0);
            } while (res < 0 && errno == EINTR);
        }
        completeExit(res == m_pid ? wstatus : 0);
    }

    void completeExit(int wstatus)
    {
        if (m_pid <= 0) return;
        m_pid = -1;
        closeWatchedFd(m_pidFd, m_pidRegistered);
        m_pollTimer.stop();

        // Drain any remaining buffered pipe output before delivering onFinished.
        drainPipe(m_stdoutFd, m_stdoutRegistered, m_stdoutBuf, true);
        drainPipe(m_stderrFd, m_stderrRegistered, m_stderrBuf, false);
        cleanupFds();

        if (WIFEXITED(wstatus)) {
            m_exitStatus = NormalExit;
            m_exitCode = WEXITSTATUS(wstatus);
        } else if (WIFSIGNALED(wstatus)) {
            m_exitStatus = CrashExit;
            m_exitCode = 128 + WTERMSIG(wstatus);
        } else {
            m_exitStatus = CrashExit;
            m_exitCode = -1;
        }
        m_state = NotRunning;
        if (onFinished) {
            onFinished(m_exitCode, m_exitStatus);
        }
    }

    void cleanupFds()
    {
        m_pollTimer.stop();
        closeWatchedFd(m_stdoutFd, m_stdoutRegistered);
        closeWatchedFd(m_stderrFd, m_stderrRegistered);
        closeWatchedFd(m_pidFd, m_pidRegistered);
    }

    muzaiten::native::EventLoop *m_loop = nullptr;
    QString m_program;
    QStringList m_arguments;
    bool m_createNewSession = true;
    bool m_cancelRequested = false;
    ProcessState m_state = NotRunning;
    ExitStatus m_exitStatus = NormalExit;
    int m_exitCode = 0;
    QString m_errorString;
    pid_t m_pid = -1;
    int m_stdoutFd = -1;
    int m_stderrFd = -1;
    int m_pidFd = -1;
    bool m_stdoutRegistered = false;
    bool m_stderrRegistered = false;
    bool m_pidRegistered = false;
    muzaiten::native::NativeTimer m_pollTimer;
    QByteArray m_stdoutBuf;
    QByteArray m_stderrBuf;
    muzaiten::native::AliveGuard m_alive;
};
