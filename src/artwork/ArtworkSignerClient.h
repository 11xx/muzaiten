#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <sys/types.h>
#include <vector>

namespace muzaiten::artwork {

struct ArtworkSignResult {
    bool ok = false;
    // The helper examined this image and turned it down. Asking again gives
    // the same answer, unlike a helper that is missing, slow or killed.
    bool refused = false;
    std::string error;
    std::array<std::uint8_t, 32> sha256{};
    std::string sha256Hex;
    std::string format; // "image/jpeg" or "image/png"
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    int cropX = 0;
    int cropY = 0;
    int cropWidth = 0;
    int cropHeight = 0;
    std::array<std::uint8_t, 33> pdq2{};
    bool hasPdq = false;
    bool pdqBalanced = false;
    bool coverShaped = false;
    std::vector<std::uint8_t> placeholder;
    std::vector<std::uint8_t> palette;
};

// Pure Qt-free C++20 client managing a persistent sandboxed
// `muzaiten-artwork-signer` child process over stdin/stdout pipes.
// Enforces per-image timeouts, isolates helper crashes/OOMs, and
// transparently restarts the helper on subsequent calls.
class ArtworkSignerClient final {
public:
    struct Options {
        std::string binaryOverride;
        int timeoutMs = 5000;
    };

    ArtworkSignerClient();
    explicit ArtworkSignerClient(Options options);
    ~ArtworkSignerClient();

    ArtworkSignerClient(const ArtworkSignerClient &) = delete;
    ArtworkSignerClient &operator=(const ArtworkSignerClient &) = delete;

    // Signs untouched raw JPEG/PNG bytes via the persistent helper subprocess.
    // Thread-safe. Starts or restarts the helper on demand.
    [[nodiscard]] ArtworkSignResult sign(std::span<const std::uint8_t> rawBytes);

    // Current helper process ID, or -1 if not currently running.
    [[nodiscard]] pid_t childPid() const noexcept;

    // Lock-free immediate cancellation of any active helper subprocess during shutdown.
    void cancelActive() noexcept;

    // Cleanly stops and reaps the helper process.
    void shutdown();

private:
    std::string resolveBinaryPath() const;
    bool ensureStartedLocked(std::string &errOut);
    void stopLocked(bool killImmediately);
    bool writeAllWithDeadlineLocked(int fd, std::span<const std::uint8_t> data,
                                    std::chrono::steady_clock::time_point deadline);
    bool readExactWithDeadlineLocked(int fd, std::span<std::uint8_t> out,
                                     std::chrono::steady_clock::time_point deadline);
    ArtworkSignResult exchangeOnceLocked(std::span<const std::uint8_t> rawBytes, bool &transportBroken);

    Options options_;
    mutable std::mutex mutex_;
    pid_t pid_ = -1;
    std::atomic<pid_t> activePid_{-1};
    std::atomic<bool> cancelled_{false};
    int stdinFd_ = -1;
    int stdoutFd_ = -1;
    bool shutDown_ = false;
};

} // namespace muzaiten::artwork
