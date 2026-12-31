#include "native/Process.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace muzaiten::native {

namespace {

void closeFd(int &fd) noexcept
{
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

bool setNonBlocking(int fd) noexcept
{
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

int openPidFd(pid_t pid) noexcept
{
#ifdef SYS_pidfd_open
    return static_cast<int>(::syscall(SYS_pidfd_open, pid, 0u));
#else
    (void)pid;
    errno = ENOSYS;
    return -1;
#endif
}

std::vector<std::string> buildEnvStrings(const ProcessSpec &spec)
{
    std::map<std::string, std::string> envMap;
    if (spec.inheritEnvironment && environ != nullptr) {
        for (char **entry = environ; *entry != nullptr; ++entry) {
            const std::string_view sv(*entry);
            const size_t eq = sv.find('=');
            if (eq != std::string_view::npos && eq > 0) {
                envMap.emplace(std::string(sv.substr(0, eq)), std::string(sv.substr(eq + 1)));
            }
        }
        for (const auto &key : spec.unsetEnv) {
            envMap.erase(key);
        }
    }
    for (const auto &[k, v] : spec.env) {
        envMap[k] = v;
    }

    std::vector<std::string> out;
    out.reserve(envMap.size());
    for (const auto &[k, v] : envMap) {
        out.push_back(k + "=" + v);
    }
    return out;
}

std::string findEnvValue(const std::vector<std::string> &envStrings, std::string_view key)
{
    const std::string prefix = std::string(key) + "=";
    for (const auto &entry : envStrings) {
        if (entry.starts_with(prefix)) {
            return entry.substr(prefix.size());
        }
    }
    return {};
}

std::expected<std::string, std::string> resolveExecutable(
    const std::string &executable,
    const std::vector<std::string> &envStrings)
{
    if (executable.empty()) {
        return std::unexpected(std::string("ProcessSpec executable is empty"));
    }
    if (executable.find('/') != std::string::npos) {
        struct stat st{};
        if (::stat(executable.c_str(), &st) != 0) {
            return std::unexpected("executable '" + executable + "': " + std::strerror(errno));
        }
        if (S_ISDIR(st.st_mode)) {
            return std::unexpected("executable '" + executable + "' is a directory");
        }
        if (::access(executable.c_str(), X_OK) != 0) {
            return std::unexpected("executable '" + executable + "': " + std::strerror(errno));
        }
        return executable;
    }

    std::string pathEnv = findEnvValue(envStrings, "PATH");
    if (pathEnv.empty()) {
        if (const char *hostPath = std::getenv("PATH"); hostPath != nullptr && hostPath[0] != '\0') {
            pathEnv = hostPath;
        } else {
            pathEnv = "/usr/bin:/bin";
        }
    }

    size_t start = 0;
    while (start <= pathEnv.size()) {
        const size_t colon = pathEnv.find(':', start);
        const std::string_view dir = (colon == std::string::npos)
            ? std::string_view(pathEnv).substr(start)
            : std::string_view(pathEnv).substr(start, colon - start);

        std::string candidate;
        if (dir.empty()) {
            candidate = "./" + executable;
        } else {
            candidate.assign(dir);
            if (candidate.back() != '/') {
                candidate.push_back('/');
            }
            candidate.append(executable);
        }

        struct stat st{};
        if (::stat(candidate.c_str(), &st) == 0 && !S_ISDIR(st.st_mode) && ::access(candidate.c_str(), X_OK) == 0) {
            return candidate;
        }

        if (colon == std::string::npos) {
            break;
        }
        start = colon + 1;
    }

    return std::unexpected("executable not found in PATH: " + executable);
}

struct SpawnedChild {
    pid_t pid = -1;
    int stdinFd = -1;
    int stdoutFd = -1;
    int stderrFd = -1;
};

void writeChildErrAndExit(int errFd, int code) noexcept
{
    const int val = code != 0 ? code : EIO;
    (void)::write(errFd, &val, sizeof(val));
    ::_exit(127);
}

std::expected<SpawnedChild, std::string> spawnChild(const ProcessSpec &spec)
{
    const auto envStrings = buildEnvStrings(spec);
    auto resolvedPath = resolveExecutable(spec.executable, envStrings);
    if (!resolvedPath) {
        return std::unexpected(std::move(resolvedPath.error()));
    }

    std::vector<std::string> argvStrings;
    argvStrings.reserve(1 + spec.args.size());
    argvStrings.push_back(spec.executable);
    for (const auto &arg : spec.args) {
        argvStrings.push_back(arg);
    }

    std::vector<char *> argvPtrs;
    argvPtrs.reserve(argvStrings.size() + 1);
    for (auto &s : argvStrings) {
        argvPtrs.push_back(s.data());
    }
    argvPtrs.push_back(nullptr);

    std::vector<char *> envPtrs;
    envPtrs.reserve(envStrings.size() + 1);
    for (const auto &s : envStrings) {
        envPtrs.push_back(const_cast<char *>(s.c_str()));
    }
    envPtrs.push_back(nullptr);

    const std::string cwdStr = spec.workingDirectory.string();
    const char *cwdPtr = cwdStr.empty() ? nullptr : cwdStr.c_str();
    const char *execPathPtr = resolvedPath->c_str();

    // Use a unix stream socketpair for stdin so parent writes can use
    // send(..., MSG_NOSIGNAL) without risking SIGPIPE.
    int stdinPair[2] = {-1, -1};
    int stdoutPipe[2] = {-1, -1};
    int stderrPipe[2] = {-1, -1};
    int errPipe[2] = {-1, -1};

    auto cleanupAll = [&]() noexcept {
        closeFd(stdinPair[0]);
        closeFd(stdinPair[1]);
        closeFd(stdoutPipe[0]);
        closeFd(stdoutPipe[1]);
        closeFd(stderrPipe[0]);
        closeFd(stderrPipe[1]);
        closeFd(errPipe[0]);
        closeFd(errPipe[1]);
    };

    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, stdinPair) != 0) {
        const int err = errno;
        cleanupAll();
        return std::unexpected(std::string("socketpair(stdin) failed: ") + std::strerror(err));
    }
    if (::pipe2(stdoutPipe, O_CLOEXEC) != 0) {
        const int err = errno;
        cleanupAll();
        return std::unexpected(std::string("pipe2(stdout) failed: ") + std::strerror(err));
    }
    if (!spec.mergeStderrToStdout) {
        if (::pipe2(stderrPipe, O_CLOEXEC) != 0) {
            const int err = errno;
            cleanupAll();
            return std::unexpected(std::string("pipe2(stderr) failed: ") + std::strerror(err));
        }
    }
    if (::pipe2(errPipe, O_CLOEXEC) != 0) {
        const int err = errno;
        cleanupAll();
        return std::unexpected(std::string("pipe2(err) failed: ") + std::strerror(err));
    }

    const pid_t parentPid = ::getpid();
    const pid_t pid = ::fork();
    if (pid < 0) {
        const int err = errno;
        cleanupAll();
        return std::unexpected(std::string("fork failed: ") + std::strerror(err));
    }

    if (pid == 0) {
        // Child process: strictly async-signal-safe syscalls only.
        if (spec.newProcessGroup) {
            if (::setpgid(0, 0) != 0) {
                writeChildErrAndExit(errPipe[1], errno);
            }
        }
        if (spec.killOnParentDeath) {
            (void)::prctl(PR_SET_PDEATHSIG, SIGTERM);
            if (::getppid() != parentPid) {
                ::_exit(127);
            }
        }

        if (::dup2(stdinPair[0], STDIN_FILENO) < 0) {
            writeChildErrAndExit(errPipe[1], errno);
        }
        if (::dup2(stdoutPipe[1], STDOUT_FILENO) < 0) {
            writeChildErrAndExit(errPipe[1], errno);
        }
        if (spec.mergeStderrToStdout) {
            if (::dup2(stdoutPipe[1], STDERR_FILENO) < 0) {
                writeChildErrAndExit(errPipe[1], errno);
            }
        } else {
            if (::dup2(stderrPipe[1], STDERR_FILENO) < 0) {
                writeChildErrAndExit(errPipe[1], errno);
            }
        }

        closeFd(stdinPair[0]);
        closeFd(stdinPair[1]);
        closeFd(stdoutPipe[0]);
        closeFd(stdoutPipe[1]);
        closeFd(stderrPipe[0]);
        closeFd(stderrPipe[1]);
        closeFd(errPipe[0]);

        if (cwdPtr != nullptr) {
            if (::chdir(cwdPtr) != 0) {
                writeChildErrAndExit(errPipe[1], errno);
            }
        }

        ::execve(execPathPtr, argvPtrs.data(), envPtrs.data());
        writeChildErrAndExit(errPipe[1], errno);
    }

    // Parent process.
    if (spec.newProcessGroup) {
        // Best-effort mirror of child setpgid to eliminate race before signaling.
        (void)::setpgid(pid, pid);
    }

    closeFd(stdinPair[0]);
    closeFd(stdoutPipe[1]);
    closeFd(stderrPipe[1]);
    closeFd(errPipe[1]);

    // Check whether child failed before/at execve.
    int childErrno = 0;
    ssize_t errRead = 0;
    do {
        errRead = ::read(errPipe[0], &childErrno, sizeof(childErrno));
    } while (errRead < 0 && errno == EINTR);
    closeFd(errPipe[0]);

    if (errRead > 0) {
        closeFd(stdinPair[1]);
        closeFd(stdoutPipe[0]);
        closeFd(stderrPipe[0]);
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        return std::unexpected(
            "failed to start '" + spec.executable + "': " + std::strerror(childErrno));
    }

    (void)::shutdown(stdinPair[1], SHUT_RD);
    (void)setNonBlocking(stdinPair[1]);
    (void)setNonBlocking(stdoutPipe[0]);
    if (stderrPipe[0] >= 0) {
        (void)setNonBlocking(stderrPipe[0]);
    }

    SpawnedChild child;
    child.pid = pid;
    child.stdinFd = stdinPair[1];
    child.stdoutFd = stdoutPipe[0];
    child.stderrFd = stderrPipe[0];
    return child;
}

void decodeWaitStatus(int status, int &exitCode, int &termSignal) noexcept
{
    if (WIFEXITED(status)) {
        exitCode = WEXITSTATUS(status);
        termSignal = 0;
    } else if (WIFSIGNALED(status)) {
        exitCode = -1;
        termSignal = WTERMSIG(status);
    }
}

// Reports whether the child has exited without reaping it. Until it is reaped
// its PID, and so the ID of its process group, cannot be reused.
bool hasExitedUnreaped(pid_t pid) noexcept
{
    siginfo_t info{};
    int rc = 0;
    do {
        rc = ::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT);
    } while (rc != 0 && errno == EINTR);
    return rc != 0 || info.si_pid == pid;
}

void signalTarget(pid_t pid, bool processGroup, int sig) noexcept
{
    if (pid <= 0) {
        return;
    }
    if (processGroup) {
        (void)::kill(-pid, sig);
    } else {
        (void)::kill(pid, sig);
    }
}

} // namespace

// ---------------------------------------------------------------------------
// runSync
// ---------------------------------------------------------------------------

ProcessResult runSync(
    const ProcessSpec &spec,
    std::chrono::milliseconds timeout,
    std::string_view stdinData,
    size_t maxOutputBytes,
    const std::function<bool()> &cancelled)
{
    ProcessResult result;
    if (cancelled && cancelled()) {
        result.cancelled = true;
        return result;
    }
    auto childRes = spawnChild(spec);
    if (!childRes) {
        result.error = std::move(childRes.error());
        return result;
    }

    SpawnedChild child = *childRes;
    size_t stdinOffset = 0;
    if (stdinData.empty()) {
        closeFd(child.stdinFd);
    }

    const bool hasTimeout = timeout.count() > 0;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    char buf[16384];

    auto readPipe = [&](int &fd, std::string &dest, bool &truncated) {
        for (;;) {
            const ssize_t n = ::read(fd, buf, sizeof(buf));
            if (n > 0) {
                const auto count = static_cast<size_t>(n);
                if (dest.size() < maxOutputBytes) {
                    const size_t room = maxOutputBytes - dest.size();
                    const size_t take = std::min(room, count);
                    dest.append(buf, take);
                    if (take < count) {
                        truncated = true;
                    }
                } else {
                    truncated = true;
                }
                continue;
            }
            if (n == 0) {
                closeFd(fd);
                return;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            closeFd(fd);
            return;
        }
    };

    while (child.stdinFd >= 0 || child.stdoutFd >= 0 || child.stderrFd >= 0) {
        if (cancelled && cancelled()) {
            result.cancelled = true;
            break;
        }

        pollfd fds[3];
        int fdKind[3];
        nfds_t nfds = 0;

        if (child.stdinFd >= 0) {
            fds[nfds] = pollfd{child.stdinFd, POLLOUT, 0};
            fdKind[nfds++] = 0;
        }
        if (child.stdoutFd >= 0) {
            fds[nfds] = pollfd{child.stdoutFd, POLLIN, 0};
            fdKind[nfds++] = 1;
        }
        if (child.stderrFd >= 0) {
            fds[nfds] = pollfd{child.stderrFd, POLLIN, 0};
            fdKind[nfds++] = 2;
        }

        int pollMs = cancelled ? 100 : -1;
        if (hasTimeout) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                result.timedOut = true;
                break;
            }
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            const int remMs = static_cast<int>(std::max<int64_t>(1, rem));
            pollMs = pollMs < 0 ? remMs : std::min(pollMs, remMs);
        }

        const int rc = ::poll(fds, nfds, pollMs);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            result.error = std::string("poll failed: ") + std::strerror(errno);
            break;
        }
        if (rc == 0 && hasTimeout && std::chrono::steady_clock::now() >= deadline) {
            result.timedOut = true;
            break;
        }

        for (nfds_t i = 0; i < nfds; ++i) {
            const short rev = fds[i].revents;
            if (rev == 0) {
                continue;
            }
            if (fdKind[i] == 0) {
                if ((rev & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                    closeFd(child.stdinFd);
                } else if ((rev & POLLOUT) != 0) {
                    const size_t rem = stdinData.size() - stdinOffset;
                    const ssize_t n = ::send(child.stdinFd, stdinData.data() + stdinOffset, rem, MSG_NOSIGNAL);
                    if (n > 0) {
                        stdinOffset += static_cast<size_t>(n);
                        if (stdinOffset >= stdinData.size()) {
                            closeFd(child.stdinFd);
                        }
                    } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                        closeFd(child.stdinFd);
                    }
                }
            } else if (fdKind[i] == 1) {
                readPipe(child.stdoutFd, result.stdoutData, result.stdoutTruncated);
            } else if (fdKind[i] == 2) {
                readPipe(child.stderrFd, result.stderrData, result.stderrTruncated);
            }
        }
    }

    closeFd(child.stdinFd);
    closeFd(child.stdoutFd);
    closeFd(child.stderrFd);

    int status = 0;
    bool reaped = false;

    if (result.timedOut || result.cancelled || !result.error.empty()) {
        signalTarget(child.pid, spec.newProcessGroup, SIGTERM);
        const auto graceEnd = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        while (!hasExitedUnreaped(child.pid) && std::chrono::steady_clock::now() < graceEnd) {
            ::poll(nullptr, 0, 10);
        }
        // Processes the child started may outlive it, so the group is always
        // killed, and before the child is reaped.
        signalTarget(child.pid, spec.newProcessGroup, SIGKILL);
    } else if (hasTimeout || cancelled) {
        // Pipes closed, wait for exit bounded by remaining timeout/cancellation.
        for (;;) {
            const pid_t w = ::waitpid(child.pid, &status, WNOHANG);
            if (w == child.pid) {
                reaped = true;
                break;
            }
            if (w < 0 && errno != EINTR) {
                reaped = true;
                break;
            }
            if (cancelled && cancelled()) {
                result.cancelled = true;
                signalTarget(child.pid, spec.newProcessGroup, SIGKILL);
                break;
            }
            if (hasTimeout && std::chrono::steady_clock::now() >= deadline) {
                result.timedOut = true;
                signalTarget(child.pid, spec.newProcessGroup, SIGTERM);
                ::poll(nullptr, 0, 50);
                signalTarget(child.pid, spec.newProcessGroup, SIGKILL);
                break;
            }
            ::poll(nullptr, 0, 5);
        }
    }

    if (!reaped) {
        pid_t w = 0;
        do {
            w = ::waitpid(child.pid, &status, 0);
        } while (w < 0 && errno == EINTR);
        if (w == child.pid) {
            reaped = true;
        }
    }

    if (reaped) {
        decodeWaitStatus(status, result.exitCode, result.termSignal);
    }
    return result;
}

// ---------------------------------------------------------------------------
// AsyncProcess
// ---------------------------------------------------------------------------

AsyncProcess::AsyncProcess(
    EventLoop &loop,
    pid_t pid,
    bool newProcessGroup,
    int stdinFd,
    int stdoutFd,
    int stderrFd,
    int pidFd,
    Callbacks callbacks)
    : loop_(loop)
    , pid_(pid)
    , newProcessGroup_(newProcessGroup)
    , running_(true)
    , stdinFd_(stdinFd)
    , stdoutFd_(stdoutFd)
    , stderrFd_(stderrFd)
    , pidFd_(pidFd)
    , callbacks_(std::move(callbacks))
{
    attachWatches();
}

AsyncProcess::~AsyncProcess()
{
    alive_.invalidate();
    cleanupWatches();

    if (running_ && pid_ > 0) {
        signalTarget(pid_, newProcessGroup_, SIGKILL);
        int status = 0;
        while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
        }
        running_ = false;
    }

    closeFd(stdinFd_);
    closeFd(stdoutFd_);
    closeFd(stderrFd_);
    closeFd(pidFd_);
}

std::expected<std::unique_ptr<AsyncProcess>, std::string> AsyncProcess::start(
    EventLoop &loop,
    const ProcessSpec &spec,
    Callbacks callbacks)
{
    auto childRes = spawnChild(spec);
    if (!childRes) {
        return std::unexpected(std::move(childRes.error()));
    }
    const SpawnedChild child = *childRes;
    const int pidFd = openPidFd(child.pid);
    return std::unique_ptr<AsyncProcess>(new AsyncProcess(
        loop,
        child.pid,
        spec.newProcessGroup,
        child.stdinFd,
        child.stdoutFd,
        child.stderrFd,
        pidFd,
        std::move(callbacks)));
}

void AsyncProcess::attachWatches()
{
    if (stdoutFd_ >= 0) {
        loop_.addFd(stdoutFd_, EPOLLIN, [this, tok = alive_.token()](uint32_t) {
            if (tok.alive()) {
                handleStdoutReadable();
            }
        });
    }
    if (stderrFd_ >= 0) {
        loop_.addFd(stderrFd_, EPOLLIN, [this, tok = alive_.token()](uint32_t) {
            if (tok.alive()) {
                handleStderrReadable();
            }
        });
    }
    if (pidFd_ >= 0) {
        loop_.addFd(pidFd_, EPOLLIN, [this, tok = alive_.token()](uint32_t) {
            if (tok.alive()) {
                handleChildExit();
            }
        });
    } else {
        fallbackPollTimer_ = loop_.scheduleEvery(std::chrono::milliseconds(15), [this, tok = alive_.token()]() {
            if (!tok.alive() || !running_) {
                return;
            }
            if (terminating_ && hasExitedUnreaped(pid_)) {
                (void)killGroup(SIGKILL);
            }
            int status = 0;
            const pid_t w = ::waitpid(pid_, &status, WNOHANG);
            if (w == pid_) {
                drainFdToCallback(stdoutFd_, callbacks_.onStdout);
                drainFdToCallback(stderrFd_, callbacks_.onStderr);
                cleanupWatches();
                closeFd(stdinFd_);
                closeFd(stdoutFd_);
                closeFd(stderrFd_);
                running_ = false;
                int exitCode = -1;
                int termSig = 0;
                decodeWaitStatus(status, exitCode, termSig);
                if (callbacks_.onExit) {
                    callbacks_.onExit(exitCode, termSig);
                }
            }
        });
    }
}

void AsyncProcess::cleanupWatches() noexcept
{
    if (fallbackPollTimer_ != 0) {
        loop_.cancelTimer(fallbackPollTimer_);
        fallbackPollTimer_ = 0;
    }
    if (killEscalationTimer_ != 0) {
        loop_.cancelTimer(killEscalationTimer_);
        killEscalationTimer_ = 0;
    }
    if (stdinWatchActive_ && stdinFd_ >= 0) {
        loop_.removeFd(stdinFd_);
        stdinWatchActive_ = false;
    }
    if (stdoutFd_ >= 0) {
        loop_.removeFd(stdoutFd_);
    }
    if (stderrFd_ >= 0) {
        loop_.removeFd(stderrFd_);
    }
    if (pidFd_ >= 0) {
        loop_.removeFd(pidFd_);
    }
}

bool AsyncProcess::writeStdin(std::span<const uint8_t> data)
{
    if (stdinFd_ < 0 || closeStdinAfterFlush_) {
        return false;
    }
    if (data.empty()) {
        return true;
    }

    size_t offset = 0;
    if (stdinQueue_.empty()) {
        // Opportunistic immediate non-blocking send.
        const ssize_t n = ::send(stdinFd_, data.data(), data.size(), MSG_NOSIGNAL);
        if (n > 0) {
            offset = static_cast<size_t>(n);
        } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            if (stdinWatchActive_) {
                loop_.removeFd(stdinFd_);
                stdinWatchActive_ = false;
            }
            closeFd(stdinFd_);
            return false;
        }
    }

    if (offset < data.size()) {
        stdinQueue_.insert(stdinQueue_.end(), data.begin() + static_cast<ptrdiff_t>(offset), data.end());
        if (!stdinWatchActive_) {
            stdinWatchActive_ = loop_.addFd(stdinFd_, EPOLLOUT, [this, tok = alive_.token()](uint32_t) {
                if (tok.alive()) {
                    handleStdinWritable();
                }
            });
        }
    }
    return true;
}

bool AsyncProcess::writeStdin(std::string_view data)
{
    return writeStdin(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(data.data()),
        data.size()));
}

void AsyncProcess::closeStdin()
{
    if (stdinFd_ < 0) {
        return;
    }
    if (!stdinQueue_.empty()) {
        closeStdinAfterFlush_ = true;
        return;
    }
    if (stdinWatchActive_) {
        loop_.removeFd(stdinFd_);
        stdinWatchActive_ = false;
    }
    closeFd(stdinFd_);
}

void AsyncProcess::handleStdinWritable()
{
    if (stdinFd_ < 0) {
        return;
    }
    uint8_t chunk[8192];
    while (!stdinQueue_.empty()) {
        const size_t count = std::min(stdinQueue_.size(), sizeof(chunk));
        for (size_t i = 0; i < count; ++i) {
            chunk[i] = stdinQueue_[i];
        }
        const ssize_t n = ::send(stdinFd_, chunk, count, MSG_NOSIGNAL);
        if (n > 0) {
            stdinQueue_.erase(stdinQueue_.begin(), stdinQueue_.begin() + n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        }
        // Peer closed or error.
        stdinQueue_.clear();
        if (stdinWatchActive_) {
            loop_.removeFd(stdinFd_);
            stdinWatchActive_ = false;
        }
        closeFd(stdinFd_);
        return;
    }

    if (stdinWatchActive_) {
        loop_.removeFd(stdinFd_);
        stdinWatchActive_ = false;
    }
    if (closeStdinAfterFlush_) {
        closeFd(stdinFd_);
    }
}

void AsyncProcess::drainFdToCallback(
    int &fd,
    std::move_only_function<void(std::span<const uint8_t>)> &cb)
{
    if (fd < 0) {
        return;
    }
    uint8_t buf[16384];
    const auto tok = alive_.token();
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            if (cb) {
                cb(std::span<const uint8_t>(buf, static_cast<size_t>(n)));
                if (!tok.alive()) {
                    return;
                }
            }
            continue;
        }
        if (n == 0) {
            loop_.removeFd(fd);
            closeFd(fd);
            return;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return;
        }
        loop_.removeFd(fd);
        closeFd(fd);
        return;
    }
}

void AsyncProcess::handleStdoutReadable()
{
    drainFdToCallback(stdoutFd_, callbacks_.onStdout);
}

void AsyncProcess::handleStderrReadable()
{
    drainFdToCallback(stderrFd_, callbacks_.onStderr);
}

void AsyncProcess::handleChildExit()
{
    if (!running_) {
        return;
    }
    const auto tok = alive_.token();
    drainFdToCallback(stdoutFd_, callbacks_.onStdout);
    if (!tok.alive()) {
        return;
    }
    drainFdToCallback(stderrFd_, callbacks_.onStderr);
    if (!tok.alive()) {
        return;
    }

    cleanupWatches();
    closeFd(stdinFd_);
    closeFd(stdoutFd_);
    closeFd(stderrFd_);
    closeFd(pidFd_);

    if (terminating_) {
        // Members of the group may ignore the SIGTERM that ended their leader.
        // The unreaped child still reserves the group ID.
        (void)killGroup(SIGKILL);
    }
    int status = 0;
    pid_t w = 0;
    do {
        w = ::waitpid(pid_, &status, 0);
    } while (w < 0 && errno == EINTR);

    running_ = false;
    int exitCode = -1;
    int termSig = 0;
    if (w == pid_) {
        decodeWaitStatus(status, exitCode, termSig);
    }
    if (callbacks_.onExit) {
        callbacks_.onExit(exitCode, termSig);
    }
}

bool AsyncProcess::sendSignal(int sig) const noexcept
{
    if (!running_ || pid_ <= 0) {
        return false;
    }
    return ::kill(pid_, sig) == 0;
}

bool AsyncProcess::killGroup(int sig) const noexcept
{
    if (!running_ || pid_ <= 0) {
        return false;
    }
    if (newProcessGroup_) {
        return ::kill(-pid_, sig) == 0;
    }
    return ::kill(pid_, sig) == 0;
}

void AsyncProcess::terminate(std::chrono::milliseconds gracePeriod)
{
    if (!running_) {
        return;
    }
    terminating_ = true;
    (void)killGroup(SIGTERM);
    if (killEscalationTimer_ != 0) {
        loop_.cancelTimer(killEscalationTimer_);
        killEscalationTimer_ = 0;
    }
    killEscalationTimer_ = loop_.scheduleAfter(gracePeriod, [this, tok = alive_.token()]() {
        if (tok.alive() && running_) {
            (void)killGroup(SIGKILL);
        }
    });
}

} // namespace muzaiten::native
