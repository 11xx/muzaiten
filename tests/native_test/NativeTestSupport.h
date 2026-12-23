#pragma once

#include "NativeTest.h"
#include "native/EventLoop.h"
#include "native/Process.h"
#include "native/ScopeGuard.h"
#include "native/Signal.h"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <tuple>
#include <utility>
#include <vector>

namespace nt {

// Re-exports of Qt-free scope guards from muzaiten::native.
template <class Fn>
using ScopeGuard = muzaiten::native::ScopeExit<Fn>;

using muzaiten::native::makeScopeGuard;
using muzaiten::native::ScopedValueRollback;

// RAII unique temporary directory created under $TMPDIR (fallback /tmp) or a
// caller-supplied parent directory. Removed recursively on destruction unless
// auto-removal is disabled.
class TempDir final {
public:
    explicit TempDir(std::string_view prefix = "muzaiten-test-");
    static TempDir createIn(const std::filesystem::path &parent, std::string_view prefix = "muzaiten-test-");
    ~TempDir();

    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;
    TempDir(TempDir &&other) noexcept;
    TempDir &operator=(TempDir &&other) noexcept;

    [[nodiscard]] bool isValid() const noexcept { return valid_; }
    [[nodiscard]] const std::filesystem::path &path() const noexcept { return path_; }
    [[nodiscard]] std::string pathString() const { return path_.string(); }

    [[nodiscard]] std::filesystem::path filePath(std::string_view rel) const;
    [[nodiscard]] std::string filePathString(std::string_view rel) const;

    [[nodiscard]] bool mkpath(std::string_view rel) const;
    [[nodiscard]] bool writeFile(std::string_view rel, std::string_view bytes) const;
    [[nodiscard]] bool writeFile(std::string_view rel, std::span<const std::uint8_t> bytes) const;
    [[nodiscard]] std::optional<std::string> readFile(std::string_view rel) const;

    void setAutoRemove(bool autoRemove) noexcept { autoRemove_ = autoRemove; }
    [[nodiscard]] bool autoRemove() const noexcept { return autoRemove_; }

private:
    TempDir(std::filesystem::path path, bool valid) noexcept;

    std::filesystem::path path_;
    bool valid_ = false;
    bool autoRemove_ = true;
};

// RAII unique temporary file created under $TMPDIR (fallback /tmp) or a
// caller-supplied parent directory. Closes its descriptor and unlinks the file
// on destruction unless auto-removal is disabled.
class TempFile final {
public:
    explicit TempFile(std::string_view prefix = "muzaiten-test-", std::string_view suffix = "");
    static TempFile createIn(
        const std::filesystem::path &parent,
        std::string_view prefix = "muzaiten-test-",
        std::string_view suffix = "");
    ~TempFile();

    TempFile(const TempFile &) = delete;
    TempFile &operator=(const TempFile &) = delete;
    TempFile(TempFile &&other) noexcept;
    TempFile &operator=(TempFile &&other) noexcept;

    [[nodiscard]] bool isValid() const noexcept { return valid_; }
    [[nodiscard]] bool isOpen() const noexcept { return fd_ >= 0; }
    [[nodiscard]] int fd() const noexcept { return fd_; }
    [[nodiscard]] const std::filesystem::path &path() const noexcept { return path_; }
    [[nodiscard]] std::string pathString() const { return path_.string(); }

    [[nodiscard]] bool write(std::string_view bytes);
    [[nodiscard]] bool write(std::span<const std::uint8_t> bytes);
    [[nodiscard]] std::optional<std::string> readAll() const;
    void close() noexcept;

    void setAutoRemove(bool autoRemove) noexcept { autoRemove_ = autoRemove; }
    [[nodiscard]] bool autoRemove() const noexcept { return autoRemove_; }

private:
    TempFile(std::filesystem::path path, int fd, bool valid) noexcept;
    void cleanup() noexcept;

    std::filesystem::path path_;
    int fd_ = -1;
    bool valid_ = false;
    bool autoRemove_ = true;
};

// Standalone file helpers.
[[nodiscard]] std::optional<std::string> readFile(const std::filesystem::path &path);
[[nodiscard]] std::optional<std::vector<std::uint8_t>> readFileBytes(const std::filesystem::path &path);
[[nodiscard]] bool writeFile(const std::filesystem::path &path, std::string_view bytes);
[[nodiscard]] bool writeFile(const std::filesystem::path &path, std::span<const std::uint8_t> bytes);
[[nodiscard]] bool copyFile(const std::filesystem::path &from, const std::filesystem::path &to, bool overwrite = false);
[[nodiscard]] bool fileExists(const std::filesystem::path &path) noexcept;
[[nodiscard]] std::optional<std::uint64_t> fileSize(const std::filesystem::path &path) noexcept;

// Cryptographic hash and UUID helpers backed by muzaiten::native::Crypto.
// randomUuid() returns a lowercase canonical UUID v4 (xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx).
[[nodiscard]] std::string randomUuid();
[[nodiscard]] std::string sha256Hex(std::string_view data);
[[nodiscard]] std::string sha256Hex(std::span<const std::uint8_t> data);
[[nodiscard]] std::string md5Hex(std::string_view data);
[[nodiscard]] std::string md5Hex(std::span<const std::uint8_t> data);

// Resolves an executable name against PATH (or verifies an explicit path).
[[nodiscard]] std::optional<std::filesystem::path> findExecutable(std::string_view name);

// RAII environment variable guard. Captures the previous state (unset vs set,
// including empty values) and restores it on destruction.
class ScopedEnv final {
public:
    ScopedEnv(std::string name, std::string_view value);
    [[nodiscard]] static ScopedEnv unset(std::string name);
    [[nodiscard]] static ScopedEnv preserve(std::string name);
    ~ScopedEnv();

    ScopedEnv(const ScopedEnv &) = delete;
    ScopedEnv &operator=(const ScopedEnv &) = delete;
    ScopedEnv(ScopedEnv &&other) noexcept;
    ScopedEnv &operator=(ScopedEnv &&other) noexcept;

    [[nodiscard]] const std::optional<std::string> &previousValue() const noexcept { return previous_; }

private:
    enum class Mode { Set, Unset, Preserve };
    ScopedEnv(std::string name, Mode mode, std::string_view value);
    void restore() noexcept;

    std::string name_;
    std::optional<std::string> previous_;
    bool active_ = false;
};

// Zero-Qt signal recorder for muzaiten::native::Signal<Args...>.
template <typename... Args>
class SignalSpy final {
public:
    using Tuple = std::tuple<std::decay_t<Args>...>;

    explicit SignalSpy(muzaiten::native::Signal<Args...> &signal)
        : conn_(signal.connectScoped([this](const Args &...args) {
              calls_.emplace_back(args...);
          }))
    {
    }

    [[nodiscard]] std::size_t count() const noexcept { return calls_.size(); }
    [[nodiscard]] std::size_t size() const noexcept { return calls_.size(); }
    [[nodiscard]] bool empty() const noexcept { return calls_.empty(); }
    void clear() noexcept { calls_.clear(); }

    [[nodiscard]] const Tuple &at(std::size_t index) const { return calls_.at(index); }
    [[nodiscard]] const Tuple &operator[](std::size_t index) const { return calls_[index]; }
    [[nodiscard]] const Tuple &first() const { return calls_.front(); }
    [[nodiscard]] const Tuple &last() const { return calls_.back(); }

    template <std::size_t I = 0>
    [[nodiscard]] const auto &arg(std::size_t callIndex) const
    {
        return std::get<I>(calls_.at(callIndex));
    }

    // Waits until at least one new emission arrives after wait() is called.
    [[nodiscard]] bool wait(int timeoutMs = 5000)
    {
        const std::size_t before = calls_.size();
        return ::nt::waitFor([this, before] { return calls_.size() > before; }, timeoutMs);
    }

    // Waits until total recorded count reaches at least expectedCount.
    [[nodiscard]] bool waitForCount(std::size_t expectedCount, int timeoutMs = 5000)
    {
        return ::nt::waitFor([this, expectedCount] { return calls_.size() >= expectedCount; }, timeoutMs);
    }

    auto begin() const noexcept { return calls_.begin(); }
    auto end() const noexcept { return calls_.end(); }

private:
    std::vector<Tuple> calls_;
    muzaiten::native::ScopedConnection conn_;
};

template <typename... Args>
SignalSpy(muzaiten::native::Signal<Args...> &) -> SignalSpy<Args...>;

// Thin wrapper over muzaiten::native::ProcessSpec / runSync for subprocess tests.
using ProcessSpec = muzaiten::native::ProcessSpec;
using ProcessResult = muzaiten::native::ProcessResult;

[[nodiscard]] ProcessResult runProcess(
    const ProcessSpec &spec,
    int timeoutMs = 30000,
    std::string_view stdinData = {});

[[nodiscard]] ProcessResult runProcess(
    std::string executable,
    std::vector<std::string> args = {},
    int timeoutMs = 30000,
    std::string_view stdinData = {});

// Interactive EventLoop-backed child process for tests (replacing QProcess).
// Wraps muzaiten::native::AsyncProcess with buffered stdout/stderr reads,
// re-entrancy-safe callbacks, and EventLoop-pumping wait helpers. Destroying
// the object cleanly terminates, kills, and reaps any still-running child and
// releases all pipe descriptors and epoll watches.
class AsyncProcess final {
public:
    AsyncProcess() = default;
    ~AsyncProcess();

    AsyncProcess(const AsyncProcess &) = delete;
    AsyncProcess &operator=(const AsyncProcess &) = delete;
    AsyncProcess(AsyncProcess &&) = delete;
    AsyncProcess &operator=(AsyncProcess &&) = delete;

    bool start(const ProcessSpec &spec);
    bool start(
        std::string executable,
        std::vector<std::string> args = {},
        std::vector<std::pair<std::string, std::string>> envOverrides = {},
        std::filesystem::path workingDir = {});

    [[nodiscard]] pid_t pid() const noexcept { return pid_; }
    [[nodiscard]] bool isRunning() const noexcept { return proc_ != nullptr && proc_->isRunning(); }
    [[nodiscard]] bool hasStarted() const noexcept { return started_; }
    [[nodiscard]] bool hasFinished() const noexcept { return finished_; }
    [[nodiscard]] int exitCode() const noexcept { return exitCode_; }
    [[nodiscard]] int termSignal() const noexcept { return termSignal_; }
    [[nodiscard]] bool exitedNormally() const noexcept { return finished_ && termSignal_ == 0; }
    [[nodiscard]] bool crashed() const noexcept { return finished_ && termSignal_ != 0; }
    [[nodiscard]] const std::string &startError() const noexcept { return startError_; }

    bool write(std::string_view data);
    bool write(std::span<const std::uint8_t> data);
    void closeWriteChannel();

    [[nodiscard]] std::string readAllStandardOutput();
    [[nodiscard]] std::string readAllStandardError();
    [[nodiscard]] std::string_view peekStandardOutput() const noexcept { return stdoutBuf_; }
    [[nodiscard]] std::string_view peekStandardError() const noexcept { return stderrBuf_; }
    [[nodiscard]] bool hasStandardOutput() const noexcept { return !stdoutBuf_.empty(); }
    [[nodiscard]] bool hasStandardError() const noexcept { return !stderrBuf_.empty(); }

    void onReadyReadStdout(std::function<void()> cb) { onReadyReadStdout_ = std::move(cb); }
    void onReadyReadStderr(std::function<void()> cb) { onReadyReadStderr_ = std::move(cb); }
    void onFinished(std::nullptr_t) { onFinished_ = nullptr; }
    void onFinished(std::function<void(int exitCode, int termSignal)> cb) { onFinished_ = std::move(cb); }

    template <typename Fn>
        requires (std::invocable<Fn> && !std::invocable<Fn, int, int>)
    void onFinished(Fn &&cb)
    {
        onFinished_ = [fn = std::forward<Fn>(cb)](int, int) { fn(); };
    }

    [[nodiscard]] bool waitForStarted(int timeoutMs = 5000);
    [[nodiscard]] bool waitForReadyReadStdout(int timeoutMs = 5000);
    [[nodiscard]] bool waitForReadyReadStderr(int timeoutMs = 5000);
    [[nodiscard]] bool waitForFinished(int timeoutMs = 5000);

    bool sendSignal(int sig);
    void terminate(int gracePeriodMs = 0);
    void kill();

private:
    void resetProcess() noexcept;

    muzaiten::native::AliveGuard alive_;
    std::unique_ptr<muzaiten::native::AsyncProcess> proc_;
    pid_t pid_ = -1;
    bool started_ = false;
    bool finished_ = false;
    int exitCode_ = -1;
    int termSignal_ = 0;
    std::string startError_;
    std::string stdoutBuf_;
    std::string stderrBuf_;
    std::function<void()> onReadyReadStdout_;
    std::function<void()> onReadyReadStderr_;
    std::function<void(int, int)> onFinished_;
};

// Returns the directory containing the currently running test executable.
[[nodiscard]] std::filesystem::path executableDir();

} // namespace nt
