#include "ipc/IpcSocket.h"

#include "native/Crypto.h"
#include "native/Utf8.h"

#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>

#if defined(__unix__) || defined(__APPLE__)
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace IpcSocket {

namespace {

#if defined(__unix__) || defined(__APPLE__)
static_assert(sizeof(sockaddr_un::sun_path) - 1 == kMaxUnixSocketPathBytes);
#endif

// RFC 3174 SHA-1 for wire compatibility with muzaiten-umber's runtime socket
// path derivation (muzaiten-<8 hex chars>.sock).
std::string sha1Hex(std::string_view input)
{
    std::uint32_t h0 = 0x67452301u;
    std::uint32_t h1 = 0xEFCDAB89u;
    std::uint32_t h2 = 0x98BADCFEu;
    std::uint32_t h3 = 0x10325476u;
    std::uint32_t h4 = 0xC3D2E1F0u;

    const auto processBlock = [&](const std::uint8_t block[64]) noexcept {
        std::uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24u)
                | (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16u)
                | (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8u)
                | static_cast<std::uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        std::uint32_t a = h0;
        std::uint32_t b = h1;
        std::uint32_t c = h2;
        std::uint32_t d = h3;
        std::uint32_t e = h4;
        for (int i = 0; i < 80; ++i) {
            std::uint32_t f = 0;
            std::uint32_t k = 0;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            const std::uint32_t temp = std::rotl(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = std::rotl(b, 30);
            b = a;
            a = temp;
        }
        h0 += a;
        h1 += b;
        h2 += c;
        h3 += d;
        h4 += e;
    };

    const auto *bytes = reinterpret_cast<const std::uint8_t *>(input.data());
    const std::size_t len = input.size();
    std::size_t pos = 0;
    while (pos + 64 <= len) {
        processBlock(bytes + pos);
        pos += 64;
    }

    std::uint8_t tail[128]{};
    const std::size_t rem = len - pos;
    if (rem > 0) {
        std::memcpy(tail, bytes + pos, rem);
    }
    tail[rem] = 0x80u;
    const std::size_t paddedLen = (rem + 1 + 8 <= 64) ? 64 : 128;
    const std::uint64_t bitLen = static_cast<std::uint64_t>(len) * 8u;
    for (int i = 0; i < 8; ++i) {
        tail[paddedLen - 1 - static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((bitLen >> (i * 8)) & 0xFFu);
    }
    processBlock(tail);
    if (paddedLen == 128) {
        processBlock(tail + 64);
    }

    static constexpr char kHex[] = "0123456789abcdef";
    const std::array<std::uint32_t, 5> digest{h0, h1, h2, h3, h4};
    std::string hex;
    hex.reserve(40);
    for (const std::uint32_t word : digest) {
        for (int shift = 28; shift >= 0; shift -= 4) {
            hex.push_back(kHex[(word >> shift) & 0xFu]);
        }
    }
    return hex;
}

std::string cleanFsPath(std::string_view raw)
{
    std::string norm = std::filesystem::path(raw).lexically_normal().string();
    while (norm.size() > 1 && norm.back() == '/') {
        norm.pop_back();
    }
    return norm;
}

std::string joinPath(std::string_view base, std::string_view leaf)
{
    return (std::filesystem::path(base) / std::filesystem::path(leaf)).string();
}

std::string runtimeSocketBase()
{
    const char *env = std::getenv("XDG_RUNTIME_DIR");
    if (env == nullptr) {
        return {};
    }
    const std::string runtime(muzaiten::native::trim(env));
    if (!runtime.empty()) {
        return cleanFsPath(runtime);
    }
    return {};
}

std::string fallbackSocketPath(std::string_view stateDir, std::string_view leafName)
{
    const std::string hash = profileId(stateDir).substr(0, 16);
#if defined(__unix__) || defined(__APPLE__)
    const auto uid = static_cast<unsigned long long>(::geteuid());
#else
    const unsigned long long uid = 0;
#endif
    return "/tmp/mzt-" + std::to_string(uid) + "-" + hash + "/" + std::string(leafName);
}

bool isPrivateFallbackDir(std::string_view parentDir)
{
    constexpr std::string_view prefix = "/tmp/mzt-";
    if (!parentDir.starts_with(prefix) || parentDir.size() <= prefix.size()) {
        return false;
    }
    return parentDir.find('/', prefix.size()) == std::string_view::npos;
}

} // namespace

std::string serverPath(std::string_view stateDir)
{
    // The state dir is the per-instance identity: every override mechanism
    // (flags, env, --state-root, dev-state, config file) funnels through it.
    const std::string fullSha1 = sha1Hex(stateDir);
    const std::string hash = fullSha1.substr(0, 8);

    const std::string base = runtimeSocketBase();
    if (!base.empty()) {
        const std::string natural = joinPath(base, "muzaiten-" + hash + ".sock");
        if (natural.size() <= kMaxAutoSocketPathBytes) {
            return natural;
        }
    }
    return fallbackSocketPath(stateDir, "r.sock");
}

std::string controlPath(std::string_view stateDir)
{
    const std::string base = runtimeSocketBase();
    if (!base.empty()) {
        const std::string natural = joinPath(base, "mzt-ctl-" + profileId(stateDir).substr(0, 24));
        if (natural.size() <= kMaxAutoSocketPathBytes) {
            return natural;
        }
    }
    return fallbackSocketPath(stateDir, "c.sock");
}

std::string profileId(std::string_view stateDir)
{
    return muzaiten::native::sha256Hex(stateDir);
}

std::string lockPath(std::string_view stateDir)
{
    return joinPath(stateDir, "muzaiten.lock");
}

std::string desktopLockPath(std::string_view stateDir)
{
    return joinPath(stateDir, "desktop.lock");
}

bool validateSocketPath(std::string_view socketPath, std::string *error)
{
    const std::string trimmed(muzaiten::native::trim(socketPath));
    if (trimmed.empty()) {
        if (error) *error = "IPC socket path is empty";
        return false;
    }
    if (trimmed.find('\0') != std::string::npos) {
        if (error) *error = "IPC socket path contains an embedded NUL byte";
        return false;
    }
    if (trimmed.size() > kMaxUnixSocketPathBytes) {
        if (error) {
            *error = "IPC socket path exceeds the " + std::to_string(kMaxUnixSocketPathBytes)
                + "-byte Unix socket limit (" + std::to_string(trimmed.size()) + " bytes): " + trimmed;
        }
        return false;
    }
    return true;
}

bool ensureSocketDirectory(std::string_view socketPath, std::string *error)
{
    if (!validateSocketPath(socketPath, error)) {
        return false;
    }
#if defined(__unix__) || defined(__APPLE__)
    const std::string encoded(muzaiten::native::trim(socketPath));
    const std::size_t slash = encoded.rfind('/');
    if (slash == std::string::npos || slash == 0) {
        return true;
    }
    const std::string parentDir = encoded.substr(0, slash);
    if (!isPrivateFallbackDir(parentDir)) {
        return true;
    }

    if (::mkdir(parentDir.c_str(), 0700) != 0 && errno != EEXIST) {
        if (error) {
            *error = "Could not create private socket directory " + parentDir + ": " + std::strerror(errno);
        }
        return false;
    }

    const int fd = ::open(parentDir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (error) {
            *error = "Refusing unsafe or unavailable private socket directory " + parentDir + ": " + std::strerror(errno);
        }
        return false;
    }
    struct stat st {};
    const bool statOk = ::fstat(fd, &st) == 0;
    if (!statOk) {
        const int err = errno;
        ::close(fd);
        if (error) {
            *error = "Could not inspect private socket directory " + parentDir + ": " + std::strerror(err);
        }
        return false;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) {
        ::close(fd);
        if (error) {
            *error = "Refusing private socket directory not owned by current user: " + parentDir;
        }
        return false;
    }
    if ((st.st_mode & 0777) != 0700) {
        if (::fchmod(fd, 0700) != 0 || ::fstat(fd, &st) != 0 || (st.st_mode & 0077) != 0) {
            ::close(fd);
            if (error) {
                *error = "Refusing private socket directory with non-private permissions: " + parentDir;
            }
            return false;
        }
    }
    ::close(fd);
#endif
    return true;
}

} // namespace IpcSocket
