#include "artwork/ArtworkSignerClient.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

namespace muzaiten::artwork {
namespace {

constexpr std::array<std::uint8_t, 4> kReqMagic{'M', 'A', 'S', '1'};
constexpr std::array<std::uint8_t, 4> kRespMagic{'M', 'A', 'R', '1'};
constexpr std::uint32_t kMaxRawImageBytes = 64U * 1024U * 1024U;
constexpr std::uint32_t kMaxResponseBodyBytes = 1024U * 1024U;

constexpr std::uint8_t kStatusOk = 0;
constexpr std::uint8_t kStatusError = 1;

constexpr std::uint8_t kFormatJpeg = 1;
constexpr std::uint8_t kFormatPng = 2;

constexpr std::uint8_t kFlagHasPdq = 1U << 0;
constexpr std::uint8_t kFlagPdqBalanced = 1U << 1;
constexpr std::uint8_t kFlagCoverShaped = 1U << 2;

std::once_flag gSigpipeOnce;

void ensureSigpipeIgnored() noexcept
{
    std::call_once(gSigpipeOnce, [] {
        (void)::signal(SIGPIPE, SIG_IGN);
    });
}

std::uint16_t readLe16(const std::uint8_t *p) noexcept
{
    return static_cast<std::uint16_t>(p[0])
        | static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8);
}

std::uint32_t readLe32(const std::uint8_t *p) noexcept
{
    return static_cast<std::uint32_t>(p[0])
        | (static_cast<std::uint32_t>(p[1]) << 8)
        | (static_cast<std::uint32_t>(p[2]) << 16)
        | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::string bytesToHexLower(std::span<const std::uint8_t> bytes)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (std::uint8_t b : bytes) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0FU]);
    }
    return out;
}

bool setNonBlocking(int fd) noexcept
{
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool isExecutableFile(const std::filesystem::path &path) noexcept
{
    if (path.empty()) return false;
    return ::access(path.c_str(), X_OK) == 0;
}

int remainingTimeoutMs(std::chrono::steady_clock::time_point deadline) noexcept
{
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return 0;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    return static_cast<int>(std::clamp<std::int64_t>(ms, 1, std::numeric_limits<int>::max()));
}

} // namespace

ArtworkSignerClient::ArtworkSignerClient()
    : ArtworkSignerClient(Options{})
{
}

ArtworkSignerClient::ArtworkSignerClient(Options options)
    : options_(std::move(options))
{
    if (options_.timeoutMs <= 0) {
        options_.timeoutMs = 5000;
    }
}

ArtworkSignerClient::~ArtworkSignerClient()
{
    shutdown();
}

pid_t ArtworkSignerClient::childPid() const noexcept
{
    return activePid_.load(std::memory_order_acquire);
}

void ArtworkSignerClient::cancelActive() noexcept
{
    cancelled_.store(true, std::memory_order_release);
    const pid_t pid = activePid_.load(std::memory_order_acquire);
    if (pid > 0) {
        if (::kill(-pid, SIGKILL) != 0) {
            (void)::kill(pid, SIGKILL);
        }
    }
}

void ArtworkSignerClient::shutdown()
{
    std::scoped_lock lock(mutex_);
    shutDown_ = true;
    stopLocked(/*killImmediately=*/cancelled_.load(std::memory_order_acquire));
}

std::string ArtworkSignerClient::resolveBinaryPath() const
{
    if (!options_.binaryOverride.empty()) {
        return options_.binaryOverride;
    }
    if (const char *envBin = std::getenv("MUZAITEN_ARTWORK_SIGNER_BIN"); envBin != nullptr && envBin[0] != '\0') {
        return std::string(envBin);
    }

    std::array<char, 4096> exeBuf{};
    const ssize_t exeLen = ::readlink("/proc/self/exe", exeBuf.data(), exeBuf.size() - 1);
    if (exeLen > 0) {
        exeBuf[static_cast<std::size_t>(exeLen)] = '\0';
        const std::filesystem::path exeDir = std::filesystem::path(exeBuf.data()).parent_path();
        const std::filesystem::path sibling = exeDir / "muzaiten-artwork-signer";
        if (isExecutableFile(sibling)) {
            return sibling.string();
        }
        const std::filesystem::path parentSibling = exeDir.parent_path() / "muzaiten-artwork-signer";
        if (isExecutableFile(parentSibling)) {
            return parentSibling.string();
        }
    }

    return "muzaiten-artwork-signer";
}

bool ArtworkSignerClient::ensureStartedLocked(std::string &errOut)
{
    if (pid_ > 0 && stdinFd_ >= 0 && stdoutFd_ >= 0) {
        int status = 0;
        const pid_t w = ::waitpid(pid_, &status, WNOHANG);
        if (w == 0) {
            return true;
        }
        // Child exited or died asynchronously; clean up and respawn.
        if (stdinFd_ >= 0) { ::close(stdinFd_); stdinFd_ = -1; }
        if (stdoutFd_ >= 0) { ::close(stdoutFd_); stdoutFd_ = -1; }
        pid_ = -1;
        activePid_.store(-1, std::memory_order_release);
    }

    ensureSigpipeIgnored();
    const std::string bin = resolveBinaryPath();
    if (bin.empty()) {
        errOut = "signer-binary-missing";
        return false;
    }

    int inPipe[2]{-1, -1};
    int outPipe[2]{-1, -1};
    if (::pipe2(inPipe, O_CLOEXEC) != 0) {
        errOut = "pipe-failed";
        return false;
    }
    if (::pipe2(outPipe, O_CLOEXEC) != 0) {
        ::close(inPipe[0]);
        ::close(inPipe[1]);
        errOut = "pipe-failed";
        return false;
    }

    const pid_t child = ::fork();
    if (child < 0) {
        ::close(inPipe[0]);
        ::close(inPipe[1]);
        ::close(outPipe[0]);
        ::close(outPipe[1]);
        errOut = "fork-failed";
        return false;
    }

    if (child == 0) {
        (void)::setpgid(0, 0);
        (void)::dup2(inPipe[0], STDIN_FILENO);
        (void)::dup2(outPipe[1], STDOUT_FILENO);
        const int devNull = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (devNull >= 0) {
            (void)::dup2(devNull, STDERR_FILENO);
            ::close(devNull);
        }
        ::close(inPipe[0]);
        ::close(inPipe[1]);
        ::close(outPipe[0]);
        ::close(outPipe[1]);

        char *const argv[] = {const_cast<char *>(bin.c_str()), nullptr};
        if (bin.find('/') != std::string::npos) {
            ::execv(bin.c_str(), argv);
        } else {
            ::execvp(bin.c_str(), argv);
        }
        ::_exit(127);
    }

    ::close(inPipe[0]);
    ::close(outPipe[1]);
    (void)setNonBlocking(inPipe[1]);
    (void)setNonBlocking(outPipe[0]);

    pid_ = child;
    activePid_.store(child, std::memory_order_release);
    stdinFd_ = inPipe[1];
    stdoutFd_ = outPipe[0];
    if (cancelled_.load(std::memory_order_acquire)) {
        stopLocked(/*killImmediately=*/true);
        errOut = "cancelled";
        return false;
    }
    return true;
}

void ArtworkSignerClient::stopLocked(bool killImmediately)
{
    if (stdinFd_ >= 0) {
        ::close(stdinFd_);
        stdinFd_ = -1;
    }
    if (stdoutFd_ >= 0) {
        ::close(stdoutFd_);
        stdoutFd_ = -1;
    }
    if (pid_ <= 0) {
        activePid_.store(-1, std::memory_order_release);
        return;
    }

    const pid_t child = pid_;
    pid_ = -1;

    if (killImmediately || cancelled_.load(std::memory_order_acquire)) {
        if (::kill(-child, SIGKILL) != 0) {
            (void)::kill(child, SIGKILL);
        }
        int status = 0;
        while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        activePid_.store(-1, std::memory_order_release);
        return;
    }

    // Closing stdin causes SignerMain to exit cleanly; wait briefly before escalating.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    for (;;) {
        int status = 0;
        const pid_t w = ::waitpid(child, &status, WNOHANG);
        if (w == child || (w < 0 && errno != EINTR)) {
            activePid_.store(-1, std::memory_order_release);
            return;
        }
        if (cancelled_.load(std::memory_order_acquire) || std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        ::usleep(5000);
    }

    if (::kill(-child, SIGKILL) != 0) {
        (void)::kill(child, SIGKILL);
    }
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    activePid_.store(-1, std::memory_order_release);
}

bool ArtworkSignerClient::writeAllWithDeadlineLocked(int fd, std::span<const std::uint8_t> data,
                                                     std::chrono::steady_clock::time_point deadline)
{
    std::size_t offset = 0;
    while (offset < data.size()) {
        if (cancelled_.load(std::memory_order_acquire)) return false;
        const ssize_t n = ::write(fd, data.data() + offset, data.size() - offset);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const int waitMs = remainingTimeoutMs(deadline);
            if (waitMs <= 0) return false;
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            const int pr = ::poll(&pfd, 1, std::min(waitMs, 50));
            if (pr == 0) continue;
            if (pr < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

bool ArtworkSignerClient::readExactWithDeadlineLocked(int fd, std::span<std::uint8_t> out,
                                                      std::chrono::steady_clock::time_point deadline)
{
    std::size_t offset = 0;
    while (offset < out.size()) {
        if (cancelled_.load(std::memory_order_acquire)) return false;
        const ssize_t n = ::read(fd, out.data() + offset, out.size() - offset);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
            continue;
        }
        if (n == 0) return false;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            const int waitMs = remainingTimeoutMs(deadline);
            if (waitMs <= 0) return false;
            struct pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            const int pr = ::poll(&pfd, 1, std::min(waitMs, 50));
            if (pr == 0) continue;
            if (pr < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

ArtworkSignResult ArtworkSignerClient::exchangeOnceLocked(std::span<const std::uint8_t> rawBytes,
                                                          bool &transportBroken)
{
    transportBroken = false;
    ArtworkSignResult out;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(options_.timeoutMs);

    std::array<std::uint8_t, 8> reqHdr{};
    std::memcpy(reqHdr.data(), kReqMagic.data(), 4);
    const auto len32 = static_cast<std::uint32_t>(rawBytes.size());
    reqHdr[4] = static_cast<std::uint8_t>(len32 & 0xFFU);
    reqHdr[5] = static_cast<std::uint8_t>((len32 >> 8) & 0xFFU);
    reqHdr[6] = static_cast<std::uint8_t>((len32 >> 16) & 0xFFU);
    reqHdr[7] = static_cast<std::uint8_t>((len32 >> 24) & 0xFFU);

    if (!writeAllWithDeadlineLocked(stdinFd_, reqHdr, deadline)
        || !writeAllWithDeadlineLocked(stdinFd_, rawBytes, deadline)) {
        transportBroken = true;
        out.error = (std::chrono::steady_clock::now() >= deadline) ? "timeout" : "helper-io-failed";
        return out;
    }

    std::array<std::uint8_t, 8> respHdr{};
    if (!readExactWithDeadlineLocked(stdoutFd_, respHdr, deadline)) {
        transportBroken = true;
        out.error = (std::chrono::steady_clock::now() >= deadline) ? "timeout" : "helper-exited";
        return out;
    }
    if (std::memcmp(respHdr.data(), kRespMagic.data(), 4) != 0) {
        transportBroken = true;
        out.error = "protocol-error";
        return out;
    }
    const std::uint32_t bodyLen = readLe32(respHdr.data() + 4);
    if (bodyLen == 0 || bodyLen > kMaxResponseBodyBytes) {
        transportBroken = true;
        out.error = "protocol-error";
        return out;
    }

    std::vector<std::uint8_t> body(bodyLen);
    if (!readExactWithDeadlineLocked(stdoutFd_, body, deadline)) {
        transportBroken = true;
        out.error = (std::chrono::steady_clock::now() >= deadline) ? "timeout" : "helper-exited";
        return out;
    }

    const std::uint8_t status = body[0];
    if (status == kStatusError) {
        if (body.size() < 3) {
            transportBroken = true;
            out.error = "protocol-error";
            return out;
        }
        const std::uint16_t errLen = readLe16(body.data() + 1);
        if (3U + errLen > body.size()) {
            transportBroken = true;
            out.error = "protocol-error";
            return out;
        }
        out.error.assign(reinterpret_cast<const char *>(body.data() + 3), errLen);
        if (out.error.empty()) out.error = "sign-failed";
        return out;
    }

    if (status != kStatusOk || body.size() < 96) {
        transportBroken = true;
        out.error = "protocol-error";
        return out;
    }

    const std::uint8_t fmtCode = body[1];
    if (fmtCode == kFormatJpeg) {
        out.format = "image/jpeg";
    } else if (fmtCode == kFormatPng) {
        out.format = "image/png";
    } else {
        transportBroken = true;
        out.error = "protocol-error";
        return out;
    }

    out.width = readLe32(body.data() + 2);
    out.height = readLe32(body.data() + 6);
    out.cropX = static_cast<int>(static_cast<std::int32_t>(readLe32(body.data() + 10)));
    out.cropY = static_cast<int>(static_cast<std::int32_t>(readLe32(body.data() + 14)));
    out.cropWidth = static_cast<int>(static_cast<std::int32_t>(readLe32(body.data() + 18)));
    out.cropHeight = static_cast<int>(static_cast<std::int32_t>(readLe32(body.data() + 22)));
    const std::uint8_t flags = body[26];
    out.hasPdq = (flags & kFlagHasPdq) != 0;
    out.pdqBalanced = (flags & kFlagPdqBalanced) != 0;
    out.coverShaped = (flags & kFlagCoverShaped) != 0;
    std::memcpy(out.sha256.data(), body.data() + 27, 32);
    out.sha256Hex = bytesToHexLower(out.sha256);
    std::memcpy(out.pdq2.data(), body.data() + 59, 33);

    const std::uint16_t phLen = readLe16(body.data() + 92);
    const std::uint16_t palLen = readLe16(body.data() + 94);
    if (96U + static_cast<std::size_t>(phLen) + static_cast<std::size_t>(palLen) != body.size()) {
        transportBroken = true;
        out.error = "protocol-error";
        return out;
    }
    out.placeholder.assign(body.begin() + 96, body.begin() + 96 + phLen);
    out.palette.assign(body.begin() + 96 + phLen, body.end());
    out.ok = true;
    return out;
}

ArtworkSignResult ArtworkSignerClient::sign(std::span<const std::uint8_t> rawBytes)
{
    ArtworkSignResult out;
    if (rawBytes.empty()) {
        out.error = "empty-input";
        return out;
    }
    if (rawBytes.size() > kMaxRawImageBytes) {
        out.error = "size-exceeded";
        return out;
    }

    std::scoped_lock lock(mutex_);
    if (shutDown_ || cancelled_.load(std::memory_order_acquire)) {
        out.error = "client-shutdown";
        return out;
    }

    const bool wasAlreadyRunning = (pid_ > 0);
    std::string startErr;
    if (!ensureStartedLocked(startErr)) {
        out.error = std::move(startErr);
        return out;
    }

    bool transportBroken = false;
    out = exchangeOnceLocked(rawBytes, transportBroken);
    if (!transportBroken) {
        return out;
    }

    stopLocked(/*killImmediately=*/true);

    // If the helper was already running before this call (e.g. killed mid-session),
    // transparently respawn once and retry the request unless cancelled.
    if (wasAlreadyRunning && out.error != "timeout" && !cancelled_.load(std::memory_order_acquire)) {
        startErr.clear();
        if (!ensureStartedLocked(startErr)) {
            out.error = std::move(startErr);
            return out;
        }
        bool retryBroken = false;
        out = exchangeOnceLocked(rawBytes, retryBroken);
        if (retryBroken) {
            stopLocked(/*killImmediately=*/true);
        }
    }

    return out;
}

} // namespace muzaiten::artwork
