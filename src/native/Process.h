#pragma once

#include "native/EventLoop.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace muzaiten::native {

struct ProcessSpec {
    std::string executable;
    std::vector<std::string> args;
    std::filesystem::path workingDirectory;
    bool inheritEnvironment = true;
    std::vector<std::pair<std::string, std::string>> env;
    std::vector<std::string> unsetEnv;
    bool newProcessGroup = true;
    bool killOnParentDeath = true;
    bool mergeStderrToStdout = false;
};

struct ProcessResult {
    int exitCode = -1;
    int termSignal = 0;
    bool timedOut = false;
    bool cancelled = false;
    bool stdoutTruncated = false;
    bool stderrTruncated = false;
    std::string stdoutData;
    std::string stderrData;
    std::string error;

    [[nodiscard]] bool ok() const noexcept
    {
        return error.empty() && !timedOut && !cancelled && termSignal == 0 && exitCode == 0;
    }
};

// Runs a subprocess synchronously, concurrently draining stdout and stderr
// via poll() with bounded output caps so neither pipe can deadlock.
// timeout <= 0 disables the timeout. On timeout or cancellation the whole
// process group is stopped, first with SIGTERM and then with SIGKILL.
[[nodiscard]] ProcessResult runSync(
    const ProcessSpec &spec,
    std::chrono::milliseconds timeout = std::chrono::milliseconds{0},
    std::string_view stdinData = {},
    size_t maxOutputBytes = 16 * 1024 * 1024,
    const std::function<bool()> &cancelled = {});

// Asynchronous subprocess integrated with EventLoop.
// Uses pidfd_open on Linux for instant exit notification (with timer fallback)
// and drains remaining stdout/stderr before delivering onExit.
class AsyncProcess {
public:
    struct Callbacks {
        std::move_only_function<void(std::span<const uint8_t>)> onStdout;
        std::move_only_function<void(std::span<const uint8_t>)> onStderr;
        std::move_only_function<void(int exitCode, int termSignal)> onExit;
    };

    ~AsyncProcess();

    AsyncProcess(const AsyncProcess &) = delete;
    AsyncProcess &operator=(const AsyncProcess &) = delete;
    AsyncProcess(AsyncProcess &&) = delete;
    AsyncProcess &operator=(AsyncProcess &&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<AsyncProcess>, std::string> start(
        EventLoop &loop,
        const ProcessSpec &spec,
        Callbacks callbacks);

    bool writeStdin(std::span<const uint8_t> data);
    bool writeStdin(std::string_view data);
    void closeStdin();

    bool sendSignal(int sig) const noexcept;
    bool killGroup(int sig) const noexcept;

    // Sends SIGTERM to the process (or process group), escalating to SIGKILL
    // after gracePeriod if the child has not exited. What is left of the group
    // is killed once the child itself has exited.
    void terminate(std::chrono::milliseconds gracePeriod = std::chrono::milliseconds{2000});

    [[nodiscard]] pid_t pid() const noexcept { return pid_; }
    [[nodiscard]] bool isRunning() const noexcept { return running_; }

private:
    AsyncProcess(
        EventLoop &loop,
        pid_t pid,
        bool newProcessGroup,
        int stdinFd,
        int stdoutFd,
        int stderrFd,
        int pidFd,
        Callbacks callbacks);

    void attachWatches();
    void handleStdoutReadable();
    void handleStderrReadable();
    void handleStdinWritable();
    void handleChildExit();
    void drainFdToCallback(int &fd, std::move_only_function<void(std::span<const uint8_t>)> &cb);
    void cleanupWatches() noexcept;

    EventLoop &loop_;
    AliveGuard alive_;
    pid_t pid_ = -1;
    bool newProcessGroup_ = true;
    bool running_ = false;
    bool terminating_ = false;

    int stdinFd_ = -1;
    int stdoutFd_ = -1;
    int stderrFd_ = -1;
    int pidFd_ = -1;
    bool stdinWatchActive_ = false;
    bool closeStdinAfterFlush_ = false;
    std::deque<uint8_t> stdinQueue_;

    EventLoop::TimerId fallbackPollTimer_ = 0;
    EventLoop::TimerId killEscalationTimer_ = 0;
    Callbacks callbacks_;
};

} // namespace muzaiten::native
