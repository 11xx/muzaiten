#include "native/Fs.h"

#include "native/Crypto.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>

#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

namespace muzaiten::native {

namespace {

std::string errnoMessage(std::string_view action, const std::filesystem::path &path, int err)
{
    std::string msg(action);
    msg.append(" '");
    msg.append(path.string());
    msg.append("': ");
    msg.append(std::strerror(err));
    return msg;
}

bool writeAllFd(int fd, std::span<const uint8_t> bytes) noexcept
{
    size_t offset = 0;
    while (offset < bytes.size()) {
        const ssize_t written = ::write(fd, bytes.data() + offset, bytes.size() - offset);
        if (written > 0) {
            offset += static_cast<size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
}

bool fsyncFd(int fd) noexcept
{
    for (;;) {
        if (::fsync(fd) == 0) {
            return true;
        }
        if (errno == EINTR) {
            continue;
        }
        return false;
    }
}

std::filesystem::path resolveHomeDir()
{
    if (const char *home = std::getenv("HOME"); home != nullptr && home[0] == '/') {
        return std::filesystem::path(home);
    }
    if (const passwd *pw = ::getpwuid(::getuid()); pw != nullptr && pw->pw_dir != nullptr && pw->pw_dir[0] == '/') {
        return std::filesystem::path(pw->pw_dir);
    }
    return {};
}

std::filesystem::path resolveXdgDir(const char *envVar, const char *fallbackRelative)
{
    if (const char *val = std::getenv(envVar); val != nullptr && val[0] == '/') {
        return std::filesystem::path(val);
    }
    if (fallbackRelative == nullptr) {
        return {};
    }
    const auto home = resolveHomeDir();
    if (home.empty()) {
        return {};
    }
    return home / fallbackRelative;
}

} // namespace

std::expected<void, std::string> ensureDir(const std::filesystem::path &path, mode_t mode)
{
    if (path.empty()) {
        return std::unexpected(std::string("ensureDir: empty path"));
    }

    std::filesystem::path current;
    for (const auto &part : path) {
        current /= part;
        if (current.empty() || current == "/") {
            continue;
        }
        if (::mkdir(current.c_str(), mode) == 0) {
            continue;
        }
        const int err = errno;
        if (err == EEXIST) {
            struct stat st{};
            if (::stat(current.c_str(), &st) != 0) {
                return std::unexpected(errnoMessage("stat", current, errno));
            }
            if (!S_ISDIR(st.st_mode)) {
                return std::unexpected("ensureDir: '" + current.string() + "' exists and is not a directory");
            }
            continue;
        }
        return std::unexpected(errnoMessage("mkdir", current, err));
    }
    return {};
}

std::expected<void, std::string> ensurePrivateDir(const std::filesystem::path &path)
{
    if (path.empty()) {
        return std::unexpected(std::string("ensurePrivateDir: empty path"));
    }

    const auto parent = path.parent_path();
    if (!parent.empty()) {
        if (auto res = ensureDir(parent, 0755); !res) {
            return res;
        }
    }

    if (::mkdir(path.c_str(), 0700) != 0) {
        const int err = errno;
        if (err != EEXIST) {
            return std::unexpected(errnoMessage("mkdir", path, err));
        }
    }

    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) {
        return std::unexpected(errnoMessage("lstat", path, errno));
    }
    if (!S_ISDIR(st.st_mode)) {
        return std::unexpected("ensurePrivateDir: '" + path.string() + "' is not a real directory");
    }
    if ((st.st_mode & 0777) != 0700) {
        if (::chmod(path.c_str(), 0700) != 0) {
            return std::unexpected(errnoMessage("chmod", path, errno));
        }
    }
    return {};
}

std::expected<void, std::string> fsyncDir(const std::filesystem::path &dirPath)
{
    const std::filesystem::path target = dirPath.empty() ? std::filesystem::path(".") : dirPath;
    const int fd = ::open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return std::unexpected(errnoMessage("open directory", target, errno));
    }
    int rc = 0;
    do {
        rc = ::fsync(fd);
    } while (rc != 0 && errno == EINTR);
    const int savedErr = errno;
    ::close(fd);
    if (rc != 0 && savedErr != EINVAL && savedErr != EROFS) {
        return std::unexpected(errnoMessage("fsync directory", target, savedErr));
    }
    return {};
}

std::expected<void, std::string> atomicWriteFile(
    const std::filesystem::path &path,
    std::span<const uint8_t> bytes,
    mode_t mode)
{
    if (path.empty() || path.filename().empty()) {
        return std::unexpected(std::string("atomicWriteFile: invalid path"));
    }

    const std::filesystem::path parentDir = path.has_parent_path() && !path.parent_path().empty()
        ? path.parent_path()
        : std::filesystem::path(".");

    std::filesystem::path tmpPath;
    int fd = -1;
    for (int attempt = 0; attempt < 32; ++attempt) {
        tmpPath = parentDir / ("." + path.filename().string() + "." + randomHex(8) + ".tmp");
        fd = ::open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
        if (fd >= 0) {
            break;
        }
        if (errno == EEXIST) {
            continue;
        }
        return std::unexpected(errnoMessage("open temp file", tmpPath, errno));
    }
    if (fd < 0) {
        return std::unexpected("atomicWriteFile: failed to create unique temporary file in '" + parentDir.string() + "'");
    }

    // Tighten mode explicitly if requested permissions have no group/other bits.
    if ((mode & 0077) == 0) {
        if (::fchmod(fd, mode) != 0) {
            const int err = errno;
            ::close(fd);
            ::unlink(tmpPath.c_str());
            return std::unexpected(errnoMessage("fchmod", tmpPath, err));
        }
    }

    if (!writeAllFd(fd, bytes)) {
        const int err = errno;
        ::close(fd);
        ::unlink(tmpPath.c_str());
        return std::unexpected(errnoMessage("write", tmpPath, err));
    }

    if (!fsyncFd(fd)) {
        const int err = errno;
        ::close(fd);
        ::unlink(tmpPath.c_str());
        return std::unexpected(errnoMessage("fsync", tmpPath, err));
    }

    if (::close(fd) != 0) {
        const int err = errno;
        ::unlink(tmpPath.c_str());
        return std::unexpected(errnoMessage("close", tmpPath, err));
    }

    if (::rename(tmpPath.c_str(), path.c_str()) != 0) {
        const int err = errno;
        ::unlink(tmpPath.c_str());
        return std::unexpected(errnoMessage("rename", path, err));
    }

    return fsyncDir(parentDir);
}

std::expected<void, std::string> atomicWriteFile(
    const std::filesystem::path &path,
    std::string_view text,
    mode_t mode)
{
    return atomicWriteFile(
        path,
        std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(text.data()), text.size()),
        mode);
}

std::expected<std::vector<uint8_t>, std::string> readFile(
    const std::filesystem::path &path,
    size_t maxBytes)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return std::unexpected(errnoMessage("open", path, errno));
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        const int err = errno;
        ::close(fd);
        return std::unexpected(errnoMessage("fstat", path, err));
    }
    if (S_ISDIR(st.st_mode)) {
        ::close(fd);
        return std::unexpected("readFile: '" + path.string() + "' is a directory");
    }

    std::vector<uint8_t> out;
    if (S_ISREG(st.st_mode) && st.st_size > 0) {
        const auto fileSize = static_cast<size_t>(st.st_size);
        if (fileSize > maxBytes) {
            ::close(fd);
            return std::unexpected(
                "readFile: '" + path.string() + "' size " + std::to_string(fileSize)
                + " exceeds limit " + std::to_string(maxBytes));
        }
        out.reserve(fileSize);
    }

    uint8_t chunk[16384];
    for (;;) {
        const ssize_t n = ::read(fd, chunk, sizeof(chunk));
        if (n > 0) {
            const auto count = static_cast<size_t>(n);
            if (out.size() + count > maxBytes) {
                ::close(fd);
                return std::unexpected(
                    "readFile: '" + path.string() + "' exceeds limit " + std::to_string(maxBytes));
            }
            out.insert(out.end(), chunk, chunk + count);
            continue;
        }
        if (n == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        const int err = errno;
        ::close(fd);
        return std::unexpected(errnoMessage("read", path, err));
    }

    ::close(fd);
    return out;
}

std::expected<std::string, std::string> readFileText(
    const std::filesystem::path &path,
    size_t maxBytes)
{
    auto bytes = readFile(path, maxBytes);
    if (!bytes) {
        return std::unexpected(std::move(bytes.error()));
    }
    return std::string(reinterpret_cast<const char *>(bytes->data()), bytes->size());
}

std::filesystem::path xdgConfigHome()
{
    return resolveXdgDir("XDG_CONFIG_HOME", ".config");
}

std::filesystem::path xdgDataHome()
{
    return resolveXdgDir("XDG_DATA_HOME", ".local/share");
}

std::filesystem::path xdgCacheHome()
{
    return resolveXdgDir("XDG_CACHE_HOME", ".cache");
}

std::filesystem::path xdgStateHome()
{
    return resolveXdgDir("XDG_STATE_HOME", ".local/state");
}

std::filesystem::path xdgRuntimeDir()
{
    return resolveXdgDir("XDG_RUNTIME_DIR", nullptr);
}

} // namespace muzaiten::native
