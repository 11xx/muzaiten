#include "features/ArtworkPdq.h"
#include "features/ArtworkSignatures.h"

#include <sodium.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>
#include <vector>

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#define STBI_NO_SIMD
#define STBI_MAX_DIMENSIONS (1 << 15)
#include "stb_image.h"

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace {

constexpr std::array<std::uint8_t, 4> kReqMagic{'M', 'A', 'S', '1'};
constexpr std::array<std::uint8_t, 4> kRespMagic{'M', 'A', 'R', '1'};
constexpr std::uint32_t kMaxRawImageBytes = 64U * 1024U * 1024U;
constexpr int kMaxImageDimension = 10000;
constexpr std::uint64_t kMaxImagePixels = 40000000ULL;
constexpr std::uint64_t kAddressSpaceLimitBytes = 768ULL * 1024ULL * 1024ULL;
constexpr rlim_t kNoFileLimit = 16;

constexpr std::uint8_t kStatusOk = 0;
constexpr std::uint8_t kStatusError = 1;

constexpr std::uint8_t kFormatJpeg = 1;
constexpr std::uint8_t kFormatPng = 2;

constexpr std::uint8_t kFlagHasPdq = 1U << 0;
constexpr std::uint8_t kFlagPdqBalanced = 1U << 1;
constexpr std::uint8_t kFlagCoverShaped = 1U << 2;

void appendLe16(std::vector<std::uint8_t> &buf, std::uint16_t v)
{
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFU));
    buf.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFU));
}

void appendLe32(std::vector<std::uint8_t> &buf, std::uint32_t v)
{
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFU));
    buf.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFU));
    buf.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFU));
    buf.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFU));
}

std::uint32_t readLe32(const std::uint8_t *p) noexcept
{
    return static_cast<std::uint32_t>(p[0])
        | (static_cast<std::uint32_t>(p[1]) << 8)
        | (static_cast<std::uint32_t>(p[2]) << 16)
        | (static_cast<std::uint32_t>(p[3]) << 24);
}

enum class ReadResult {
    Ok,
    EofAtStart,
    Error,
};

ReadResult readExact(int fd, std::uint8_t *dst, std::size_t len, bool allowCleanEofAtStart) noexcept
{
    std::size_t offset = 0;
    while (offset < len) {
        const ssize_t n = ::read(fd, dst + offset, len - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            return ReadResult::Error;
        }
        if (n == 0) {
            if (allowCleanEofAtStart && offset == 0) return ReadResult::EofAtStart;
            return ReadResult::Error;
        }
        offset += static_cast<std::size_t>(n);
    }
    return ReadResult::Ok;
}

bool writeAll(int fd, const std::uint8_t *src, std::size_t len) noexcept
{
    std::size_t offset = 0;
    while (offset < len) {
        const ssize_t n = ::write(fd, src + offset, len - offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        offset += static_cast<std::size_t>(n);
    }
    return true;
}

bool sendFrame(std::span<const std::uint8_t> body) noexcept
{
    if (body.size() > std::numeric_limits<std::uint32_t>::max()) return false;
    std::array<std::uint8_t, 8> hdr{};
    std::memcpy(hdr.data(), kRespMagic.data(), 4);
    const auto bodyLen = static_cast<std::uint32_t>(body.size());
    hdr[4] = static_cast<std::uint8_t>(bodyLen & 0xFFU);
    hdr[5] = static_cast<std::uint8_t>((bodyLen >> 8) & 0xFFU);
    hdr[6] = static_cast<std::uint8_t>((bodyLen >> 16) & 0xFFU);
    hdr[7] = static_cast<std::uint8_t>((bodyLen >> 24) & 0xFFU);
    return writeAll(STDOUT_FILENO, hdr.data(), hdr.size())
        && writeAll(STDOUT_FILENO, body.data(), body.size());
}

bool sendError(std::string_view code)
{
    std::vector<std::uint8_t> body;
    body.reserve(3 + code.size());
    body.push_back(kStatusError);
    appendLe16(body, static_cast<std::uint16_t>(std::min<std::size_t>(code.size(), 65535)));
    body.insert(body.end(),
                reinterpret_cast<const std::uint8_t *>(code.data()),
                reinterpret_cast<const std::uint8_t *>(code.data() + std::min<std::size_t>(code.size(), 65535)));
    return sendFrame(body);
}

std::uint8_t detectFormatMagic(std::span<const std::uint8_t> raw) noexcept
{
    if (raw.size() >= 3 && raw[0] == 0xFFU && raw[1] == 0xD8U && raw[2] == 0xFFU) {
        return kFormatJpeg;
    }
    static constexpr std::array<std::uint8_t, 8> kPngMagic{0x89U, 0x50U, 0x4EU, 0x47U, 0x0DU, 0x0AU, 0x1AU, 0x0AU};
    if (raw.size() >= kPngMagic.size() && std::memcmp(raw.data(), kPngMagic.data(), kPngMagic.size()) == 0) {
        return kFormatPng;
    }
    return 0;
}

bool dimensionsAllowed(int width, int height) noexcept
{
    if (width <= 0 || height <= 0) return false;
    if (width > kMaxImageDimension || height > kMaxImageDimension) return false;
    const auto pixels = static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
    return pixels > 0 && pixels <= kMaxImagePixels;
}

void setRlimitClamped(int resource, rlim_t target) noexcept
{
    struct rlimit cur{};
    if (::getrlimit(resource, &cur) != 0) return;
    struct rlimit next = cur;
    if (cur.rlim_max == RLIM_INFINITY || target < cur.rlim_max) {
        next.rlim_max = target;
    }
    if (cur.rlim_cur == RLIM_INFINITY || target < cur.rlim_cur) {
        next.rlim_cur = target;
    }
    if (next.rlim_cur > next.rlim_max) {
        next.rlim_cur = next.rlim_max;
    }
    (void)::setrlimit(resource, &next);
}

void hardenProcess() noexcept
{
    (void)::signal(SIGPIPE, SIG_IGN);
    (void)::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    setRlimitClamped(RLIMIT_CORE, 0);
    setRlimitClamped(RLIMIT_NOFILE, kNoFileLimit);
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
    bool underSanitizer = false;
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
    underSanitizer = true;
#endif
#endif
    if (!underSanitizer) {
        setRlimitClamped(RLIMIT_AS, static_cast<rlim_t>(kAddressSpaceLimitBytes));
    }
#endif
}

bool handlePayload(std::span<const std::uint8_t> raw)
{
    if (raw.empty()) {
        return sendError("empty-input");
    }
    if (raw.size() > kMaxRawImageBytes) {
        return sendError("size-exceeded");
    }

    const std::uint8_t fmt = detectFormatMagic(raw);
    if (fmt == 0) {
        return sendError("unsupported-format");
    }

    // Fast pre-decode IHDR check for PNG (rejects oversized headers even on minimal/truncated files).
    if (fmt == kFormatPng && raw.size() >= 24
        && raw[12] == 'I' && raw[13] == 'H' && raw[14] == 'D' && raw[15] == 'R') {
        const std::uint32_t pngW = (static_cast<std::uint32_t>(raw[16]) << 24)
            | (static_cast<std::uint32_t>(raw[17]) << 16)
            | (static_cast<std::uint32_t>(raw[18]) << 8)
            | static_cast<std::uint32_t>(raw[19]);
        const std::uint32_t pngH = (static_cast<std::uint32_t>(raw[20]) << 24)
            | (static_cast<std::uint32_t>(raw[21]) << 16)
            | (static_cast<std::uint32_t>(raw[22]) << 8)
            | static_cast<std::uint32_t>(raw[23]);
        if (pngW == 0 || pngH == 0 || pngW > static_cast<std::uint32_t>(kMaxImageDimension)
            || pngH > static_cast<std::uint32_t>(kMaxImageDimension)
            || static_cast<std::uint64_t>(pngW) * static_cast<std::uint64_t>(pngH) > kMaxImagePixels) {
            return sendError("dimensions-exceeded");
        }
    }

    int infoW = 0;
    int infoH = 0;
    int infoComp = 0;
    if (!stbi_info_from_memory(raw.data(), static_cast<int>(raw.size()), &infoW, &infoH, &infoComp)) {
        const char *reason = stbi_failure_reason();
        if (reason != nullptr && std::strstr(reason, "too large") != nullptr) {
            return sendError("dimensions-exceeded");
        }
        return sendError("decode-failed");
    }
    if (!dimensionsAllowed(infoW, infoH)) {
        return sendError("dimensions-exceeded");
    }

    int decW = 0;
    int decH = 0;
    int decComp = 0;
    unsigned char *rgb = stbi_load_from_memory(raw.data(), static_cast<int>(raw.size()), &decW, &decH, &decComp, 3);
    if (!rgb) {
        return sendError("decode-failed");
    }
    if (!dimensionsAllowed(decW, decH)) {
        stbi_image_free(rgb);
        return sendError("dimensions-exceeded");
    }

    const auto sigs = muzaiten::features::computeArtworkSignaturesRgb888(rgb, decW, decH);
    stbi_image_free(rgb);

    if (!sigs.valid()) {
        return sendError("signature-failed");
    }

    std::array<std::uint8_t, 32> sha256{};
    crypto_hash_sha256(sha256.data(), raw.data(), raw.size());

    const bool balanced = muzaiten::features::pdqIsBalanced(sigs.pdq2);
    const bool shaped = muzaiten::features::coverIsShaped(decW, decH);
    std::uint8_t flags = kFlagHasPdq;
    if (balanced) flags |= kFlagPdqBalanced;
    if (shaped) flags |= kFlagCoverShaped;

    if (sigs.placeholder.size() > 65535 || sigs.palette.size() > 65535) {
        return sendError("signature-failed");
    }

    std::vector<std::uint8_t> body;
    body.reserve(96 + sigs.placeholder.size() + sigs.palette.size());
    body.push_back(kStatusOk);
    body.push_back(fmt);
    appendLe32(body, static_cast<std::uint32_t>(decW));
    appendLe32(body, static_cast<std::uint32_t>(decH));
    appendLe32(body, static_cast<std::uint32_t>(sigs.crop.x));
    appendLe32(body, static_cast<std::uint32_t>(sigs.crop.y));
    appendLe32(body, static_cast<std::uint32_t>(sigs.crop.width));
    appendLe32(body, static_cast<std::uint32_t>(sigs.crop.height));
    body.push_back(flags);
    body.insert(body.end(), sha256.begin(), sha256.end());
    body.insert(body.end(), sigs.pdq2.begin(), sigs.pdq2.end());
    appendLe16(body, static_cast<std::uint16_t>(sigs.placeholder.size()));
    appendLe16(body, static_cast<std::uint16_t>(sigs.palette.size()));
    body.insert(body.end(), sigs.placeholder.begin(), sigs.placeholder.end());
    body.insert(body.end(), sigs.palette.begin(), sigs.palette.end());
    return sendFrame(body);
}

} // namespace

int main()
{
    if (sodium_init() < 0) return 1;
    hardenProcess();

    std::vector<std::uint8_t> payload;
    for (;;) {
        std::array<std::uint8_t, 8> hdr{};
        const ReadResult r = readExact(STDIN_FILENO, hdr.data(), hdr.size(), /*allowCleanEofAtStart=*/true);
        if (r == ReadResult::EofAtStart) {
            return 0;
        }
        if (r == ReadResult::Error) {
            return 1;
        }
        if (std::memcmp(hdr.data(), kReqMagic.data(), 4) != 0) {
            (void)sendError("protocol-error");
            return 1;
        }
        const std::uint32_t len = readLe32(hdr.data() + 4);
        if (len == 0) {
            if (!sendError("empty-input")) return 1;
            continue;
        }
        if (len > kMaxRawImageBytes) {
            (void)sendError("size-exceeded");
            return 1;
        }
        payload.resize(len);
        if (readExact(STDIN_FILENO, payload.data(), payload.size(), /*allowCleanEofAtStart=*/false) != ReadResult::Ok) {
            return 1;
        }
        if (!handlePayload(payload)) {
            return 1;
        }
        // Release unusually large allocations between images so RSS stays bounded.
        if (payload.capacity() > 4U * 1024U * 1024U) {
            std::vector<std::uint8_t>().swap(payload);
        }
    }
}
