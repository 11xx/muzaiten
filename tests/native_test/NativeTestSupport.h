#pragma once

#include "NativeTest.h"
#include "native/Process.h"
#include "native/Signal.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace nt {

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

// Returns the directory containing the currently running test executable.
[[nodiscard]] std::filesystem::path executableDir();

} // namespace nt
