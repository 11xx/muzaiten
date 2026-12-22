#include "ipc/IpcSocket.h"

#include "native/Crypto.h"

#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace IpcSocket {

namespace {

#ifdef Q_OS_UNIX
static_assert(sizeof(sockaddr_un::sun_path) - 1 == static_cast<size_t>(kMaxUnixSocketPathBytes));
#endif

// RFC 3174 SHA-1 for wire compatibility with muzaiten-umber's runtime socket
// path derivation (muzaiten-<8 hex chars>.sock).
std::string sha1Hex(std::string_view input)
{
    uint32_t h0 = 0x67452301u;
    uint32_t h1 = 0xEFCDAB89u;
    uint32_t h2 = 0x98BADCFEu;
    uint32_t h3 = 0x10325476u;
    uint32_t h4 = 0xC3D2E1F0u;

    const auto processBlock = [&](const uint8_t block[64]) noexcept {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24u)
                | (static_cast<uint32_t>(block[i * 4 + 1]) << 16u)
                | (static_cast<uint32_t>(block[i * 4 + 2]) << 8u)
                | static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        uint32_t a = h0;
        uint32_t b = h1;
        uint32_t c = h2;
        uint32_t d = h3;
        uint32_t e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0;
            uint32_t k = 0;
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
            const uint32_t temp = std::rotl(a, 5) + f + e + k + w[i];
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

    const auto *bytes = reinterpret_cast<const uint8_t *>(input.data());
    const size_t len = input.size();
    size_t pos = 0;
    while (pos + 64 <= len) {
        processBlock(bytes + pos);
        pos += 64;
    }

    uint8_t tail[128]{};
    const size_t rem = len - pos;
    if (rem > 0) {
        std::memcpy(tail, bytes + pos, rem);
    }
    tail[rem] = 0x80u;
    const size_t paddedLen = (rem + 1 + 8 <= 64) ? 64 : 128;
    const uint64_t bitLen = static_cast<uint64_t>(len) * 8u;
    for (int i = 0; i < 8; ++i) {
        tail[paddedLen - 1 - static_cast<size_t>(i)] = static_cast<uint8_t>((bitLen >> (i * 8)) & 0xFFu);
    }
    processBlock(tail);
    if (paddedLen == 128) {
        processBlock(tail + 64);
    }

    static constexpr char kHex[] = "0123456789abcdef";
    const std::array<uint32_t, 5> digest{h0, h1, h2, h3, h4};
    std::string hex;
    hex.reserve(40);
    for (const uint32_t word : digest) {
        for (int shift = 28; shift >= 0; shift -= 4) {
            hex.push_back(kHex[(word >> shift) & 0xFu]);
        }
    }
    return hex;
}

QString cleanFsPath(const QString &raw)
{
    std::string norm = std::filesystem::path(raw.toStdString()).lexically_normal().string();
    while (norm.size() > 1 && norm.back() == '/') {
        norm.pop_back();
    }
    return QString::fromStdString(norm);
}

QString joinPath(const QString &base, const QString &leaf)
{
    return QString::fromStdString((std::filesystem::path(base.toStdString()) / leaf.toStdString()).string());
}

QString runtimeSocketBase()
{
    const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR").trimmed();
    if (!runtime.isEmpty()) {
        return cleanFsPath(runtime);
    }
    return {};
}

QString fallbackSocketPath(const QString &stateDir, const char *leafName)
{
    const QString hash = profileId(stateDir).left(16);
#ifdef Q_OS_UNIX
    const auto uid = static_cast<qulonglong>(::geteuid());
#else
    const qulonglong uid = 0;
#endif
    return QStringLiteral("/tmp/mzt-%1-%2/%3")
        .arg(QString::number(uid), hash, QString::fromLatin1(leafName));
}

bool isPrivateFallbackDir(const QByteArray &parentDir)
{
    constexpr QByteArrayView prefix("/tmp/mzt-");
    if (!parentDir.startsWith(prefix) || parentDir.size() <= prefix.size()) {
        return false;
    }
    return parentDir.indexOf('/', prefix.size()) < 0;
}

} // namespace

QString serverPath(const QString &stateDir)
{
    // The state dir is the per-instance identity: every override mechanism
    // (flags, env, --state-root, dev-state, config file) funnels through it.
    const QByteArray identity = stateDir.toUtf8();
    const std::string fullSha1 = sha1Hex(std::string_view(identity.constData(), static_cast<size_t>(identity.size())));
    const QString hash = QString::fromLatin1(fullSha1.data(), 8);

    const QString base = runtimeSocketBase();
    if (!base.isEmpty()) {
        const QString natural = joinPath(base, QStringLiteral("muzaiten-%1.sock").arg(hash));
        if (natural.toUtf8().size() <= kMaxAutoSocketPathBytes) {
            return natural;
        }
    }
    return fallbackSocketPath(stateDir, "r.sock");
}

QString controlPath(const QString &stateDir)
{
    const QString base = runtimeSocketBase();
    if (!base.isEmpty()) {
        const QString natural = joinPath(base, QStringLiteral("mzt-ctl-") + profileId(stateDir).left(24));
        if (natural.toUtf8().size() <= kMaxAutoSocketPathBytes) {
            return natural;
        }
    }
    return fallbackSocketPath(stateDir, "c.sock");
}

QString profileId(const QString &stateDir)
{
    const QByteArray utf8 = stateDir.toUtf8();
    const std::string hex = muzaiten::native::sha256Hex(
        std::string_view(utf8.constData(), static_cast<size_t>(utf8.size())));
    return QString::fromLatin1(hex.data(), static_cast<qsizetype>(hex.size()));
}

QString lockPath(const QString &stateDir)
{
    return joinPath(stateDir, QStringLiteral("muzaiten.lock"));
}

QString desktopLockPath(const QString &stateDir)
{
    return joinPath(stateDir, QStringLiteral("desktop.lock"));
}

bool validateSocketPath(const QString &socketPath, QString *error)
{
    const QString trimmed = socketPath.trimmed();
    if (trimmed.isEmpty()) {
        if (error) *error = QStringLiteral("IPC socket path is empty");
        return false;
    }
    const QByteArray encoded = trimmed.toUtf8();
    if (encoded.contains('\0')) {
        if (error) *error = QStringLiteral("IPC socket path contains an embedded NUL byte");
        return false;
    }
    if (encoded.size() > kMaxUnixSocketPathBytes) {
        if (error) {
            *error = QStringLiteral("IPC socket path exceeds the %1-byte Unix socket limit (%2 bytes): %3")
                         .arg(kMaxUnixSocketPathBytes)
                         .arg(encoded.size())
                         .arg(trimmed);
        }
        return false;
    }
    return true;
}

bool ensureSocketDirectory(const QString &socketPath, QString *error)
{
    if (!validateSocketPath(socketPath, error)) {
        return false;
    }
#ifdef Q_OS_UNIX
    const QByteArray encoded = socketPath.trimmed().toUtf8();
    const qsizetype slash = encoded.lastIndexOf('/');
    if (slash <= 0) {
        return true;
    }
    const QByteArray parentDir = encoded.left(slash);
    if (!isPrivateFallbackDir(parentDir)) {
        return true;
    }

    if (::mkdir(parentDir.constData(), 0700) != 0 && errno != EEXIST) {
        if (error) {
            *error = QStringLiteral("Could not create private socket directory %1: %2")
                         .arg(QString::fromUtf8(parentDir), QString::fromLocal8Bit(std::strerror(errno)));
        }
        return false;
    }

    const int fd = ::open(parentDir.constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (error) {
            *error = QStringLiteral("Refusing unsafe or unavailable private socket directory %1: %2")
                         .arg(QString::fromUtf8(parentDir), QString::fromLocal8Bit(std::strerror(errno)));
        }
        return false;
    }
    struct stat st {};
    const bool statOk = ::fstat(fd, &st) == 0;
    if (!statOk) {
        const int err = errno;
        ::close(fd);
        if (error) {
            *error = QStringLiteral("Could not inspect private socket directory %1: %2")
                         .arg(QString::fromUtf8(parentDir), QString::fromLocal8Bit(std::strerror(err)));
        }
        return false;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) {
        ::close(fd);
        if (error) {
            *error = QStringLiteral("Refusing private socket directory not owned by current user: %1")
                         .arg(QString::fromUtf8(parentDir));
        }
        return false;
    }
    if ((st.st_mode & 0777) != 0700) {
        if (::fchmod(fd, 0700) != 0 || ::fstat(fd, &st) != 0 || (st.st_mode & 0077) != 0) {
            ::close(fd);
            if (error) {
                *error = QStringLiteral("Refusing private socket directory with non-private permissions: %1")
                             .arg(QString::fromUtf8(parentDir));
            }
            return false;
        }
    }
    ::close(fd);
#endif
    return true;
}

} // namespace IpcSocket
