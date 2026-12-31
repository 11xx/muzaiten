#include "native/Fs.h"

#include "native/Crypto.h"

#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits.h>
#include <utility>

#include <fcntl.h>
#include <pwd.h>
#include <sys/file.h>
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

    // Strip trailing slashes so O_NOFOLLOW checks the leaf entry rather than
    // following a symlink leaf.
    std::filesystem::path cleanPath = path;
    while (cleanPath.has_relative_path() && cleanPath.filename().empty()) {
        cleanPath = cleanPath.parent_path();
    }

    const auto parent = cleanPath.parent_path();
    if (!parent.empty()) {
        if (auto res = ensureDir(parent, 0755); !res) {
            return res;
        }
    }

    if (::mkdir(cleanPath.c_str(), 0700) != 0) {
        const int err = errno;
        if (err != EEXIST) {
            return std::unexpected(errnoMessage("mkdir", cleanPath, err));
        }
    }

    const int fd = ::open(cleanPath.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        const int err = errno;
        if (err == ELOOP || err == ENOTDIR) {
            return std::unexpected("ensurePrivateDir: '" + cleanPath.string() + "' is not a real directory");
        }
        return std::unexpected(errnoMessage("open", cleanPath, err));
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        const int err = errno;
        ::close(fd);
        return std::unexpected(errnoMessage("fstat", cleanPath, err));
    }
    if (!S_ISDIR(st.st_mode)) {
        ::close(fd);
        return std::unexpected("ensurePrivateDir: '" + cleanPath.string() + "' is not a real directory");
    }
    if ((st.st_mode & 0777) != 0700) {
        if (::fchmod(fd, 0700) != 0) {
            const int err = errno;
            ::close(fd);
            return std::unexpected(errnoMessage("fchmod", cleanPath, err));
        }
    }
    ::close(fd);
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
    std::string stem = "." + path.filename().string();
    for (int attempt = 0; attempt < 32; ++attempt) {
        tmpPath = parentDir / (stem + "." + randomHex(8) + ".tmp");
        fd = ::open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
        if (fd >= 0) {
            break;
        }
        if (errno == EEXIST) {
            continue;
        }
        if (errno == ENAMETOOLONG && !stem.empty()) {
            // The destination's name is valid but leaves no room for a suffix.
            stem.clear();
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

namespace {

constexpr bool isUnreservedByte(unsigned char c) noexcept
{
    return (c >= 'A' && c <= 'Z')
        || (c >= 'a' && c <= 'z')
        || (c >= '0' && c <= '9')
        || c == '-' || c == '.' || c == '_' || c == '~';
}

constexpr bool isFileUrlPathSafeByte(unsigned char c) noexcept
{
    if (isUnreservedByte(c)) {
        return true;
    }
    switch (c) {
    case '/':
    case ':':
    case '@':
    case '!':
    case '$':
    case '&':
    case '\'':
    case '(':
    case ')':
    case '*':
    case '+':
    case ',':
    case ';':
    case '=':
        return true;
    default:
        return false;
    }
}

void appendPercentEncoded(std::string &out, unsigned char byte)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    out.push_back('%');
    out.push_back(kHex[(byte >> 4u) & 0x0Fu]);
    out.push_back(kHex[byte & 0x0Fu]);
}

int hexNibble(char c) noexcept
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string currentHostName()
{
    char buf[256]{};
    if (::gethostname(buf, sizeof(buf) - 1) == 0) {
        buf[sizeof(buf) - 1] = '\0';
        return std::string(buf);
    }
    return {};
}

std::string currentAppName()
{
    char exe[PATH_MAX]{};
    const ssize_t n = ::readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        const char *slash = std::strrchr(exe, '/');
        return slash != nullptr ? std::string(slash + 1) : std::string(exe);
    }
    return "muzaiten";
}

std::string readSingleLineTrimmed(const char *path)
{
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return {};
    }
    char buf[256]{};
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) {
        return {};
    }
    std::string value(buf, static_cast<size_t>(n));
    const size_t nl = value.find_first_of("\r\n");
    if (nl != std::string::npos) {
        value.resize(nl);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
        value.pop_back();
    }
    return value;
}

std::string currentMachineId()
{
    std::string id = readSingleLineTrimmed("/etc/machine-id");
    if (id.empty()) {
        id = readSingleLineTrimmed("/var/lib/dbus/machine-id");
    }
    return id;
}

std::string currentBootId()
{
    return readSingleLineTrimmed("/proc/sys/kernel/random/boot_id");
}

std::string readRawSymlinkPath(const std::string &path)
{
    std::vector<char> buf(256);
    for (;;) {
        const ssize_t n = ::readlink(path.c_str(), buf.data(), buf.size());
        if (n < 0) {
            return {};
        }
        if (static_cast<size_t>(n) < buf.size()) {
            return std::string(buf.data(), static_cast<size_t>(n));
        }
        if (buf.size() >= 65536) {
            return {};
        }
        buf.resize(buf.size() * 2);
    }
}

bool isProcZombieOrDead(pid_t pid)
{
    const std::string statPath = "/proc/" + std::to_string(static_cast<long>(pid)) + "/stat";
    const int fd = ::open(statPath.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    char buf[512]{};
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) {
        return false;
    }
    const std::string_view sv(buf, static_cast<size_t>(n));
    const size_t paren = sv.rfind(')');
    if (paren == std::string_view::npos || paren + 2 >= sv.size()) {
        return false;
    }
    const char state = sv[paren + 2];
    return state == 'Z' || state == 'X' || state == 'x';
}

bool isProcessAliveWithName(pid_t pid, std::string_view expectedName)
{
    if (pid <= 0) {
        return false;
    }
    if (::kill(pid, 0) != 0 && errno == ESRCH) {
        return false;
    }
    const std::string procDir = "/proc/" + std::to_string(static_cast<long>(pid));
    struct stat procSt{};
    if (::stat(procDir.c_str(), &procSt) == 0) {
        if (procSt.st_uid != ::geteuid()) {
            return false;
        }
    } else if (errno == ENOENT) {
        return false;
    }
    if (isProcZombieOrDead(pid)) {
        return false;
    }
    if (expectedName.empty()) {
        return true;
    }

    const std::string exePath = readRawSymlinkPath(procDir + "/exe");
    if (!exePath.empty()) {
        std::string_view exeView(exePath);
        constexpr std::string_view kDeletedSuffix = " (deleted)";
        if (exeView.ends_with(kDeletedSuffix)) {
            exeView.remove_suffix(kDeletedSuffix.size());
        }
        const size_t slash = exeView.rfind('/');
        const std::string_view base = slash != std::string_view::npos ? exeView.substr(slash + 1) : exeView;
        if (base == expectedName) {
            return true;
        }
    }

    const std::string comm = readSingleLineTrimmed((procDir + "/comm").c_str());
    if (!comm.empty()) {
        if (comm == expectedName) {
            return true;
        }
        // Linux truncates /proc/<pid>/comm to 15 bytes (TASK_COMM_LEN - 1).
        if (comm.size() == 15 && expectedName.size() > 15 && expectedName.starts_with(comm)) {
            return true;
        }
        return false;
    }

    // If /proc/<pid>/exe was readable and did not match expectedName, treat the
    // PID as reused. Only assume alive if neither exe nor comm could be read.
    return exePath.empty();
}

struct ParsedLockRecord {
    long pid = 0;
    std::string_view app;
    std::string_view host;
    std::string_view machineId;
    std::string_view bootId;
    bool complete = false;
};

ParsedLockRecord parseLockRecord(std::string_view record) noexcept
{
    ParsedLockRecord out;
    std::string_view lines[5];
    size_t count = 0;
    size_t pos = 0;
    while (pos < record.size() && count < 5) {
        const size_t nl = record.find('\n', pos);
        std::string_view line = nl == std::string_view::npos
            ? record.substr(pos)
            : record.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        lines[count++] = line;
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1;
    }
    if (count < 3 || lines[0].empty() || lines[1].empty() || lines[2].empty()) {
        return out;
    }
    long pid = 0;
    const auto [ptr, ec] = std::from_chars(lines[0].data(), lines[0].data() + lines[0].size(), pid, 10);
    if (ec != std::errc{} || ptr != lines[0].data() + lines[0].size() || pid <= 0) {
        return out;
    }
    out.pid = pid;
    out.app = lines[1];
    out.host = lines[2];
    if (count >= 4) {
        out.machineId = lines[3];
    }
    if (count >= 5) {
        out.bootId = lines[4];
    }
    out.complete = true;
    return out;
}

std::string lockRecord(std::string_view role)
{
    return std::to_string(static_cast<long>(::getpid())) + "\n" + currentAppName() + "\n" + currentHostName()
        + "\n" + currentMachineId() + "\n" + currentBootId() + "\n" + (role.empty() ? "" : std::string(role) + "\n");
}

// Locks a lock file unless it has an owner. A rival may hold an empty file for
// the moment it takes to look for a record, so that is retried for up to a second.
// Only an owner writes to the file, so a busy one with a record is taken.
bool flockUnowned(int fd) noexcept
{
    for (int attempt = 0; attempt < 1000; ++attempt) {
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
            return true;
        }
        if (errno != EWOULDBLOCK && errno != EINTR) {
            return false;
        }
        struct stat st{};
        if (::fstat(fd, &st) == 0 && st.st_size > 0) {
            return false;
        }
        ::usleep(1000);
    }
    return false;
}

bool sameFileNode(const std::filesystem::path &path, const struct stat &expected) noexcept
{
    struct stat current{};
    return ::lstat(path.c_str(), &current) == 0
        && current.st_dev == expected.st_dev
        && current.st_ino == expected.st_ino;
}

} // namespace

std::string percentEncodePath(std::string_view path)
{
    std::string out;
    out.reserve(path.size());
    for (const char ch : path) {
        const auto byte = static_cast<unsigned char>(ch);
        if (isUnreservedByte(byte) || byte == '/') {
            out.push_back(ch);
        } else {
            appendPercentEncoded(out, byte);
        }
    }
    return out;
}

std::string urlEncodeComponent(std::string_view value)
{
    std::string out;
    out.reserve(value.size());
    for (const char ch : value) {
        const auto byte = static_cast<unsigned char>(ch);
        if (isUnreservedByte(byte)) {
            out.push_back(ch);
        } else {
            appendPercentEncoded(out, byte);
        }
    }
    return out;
}

std::string fileUrlFromLocalPath(std::string_view nativePath)
{
    std::string out;
    out.reserve(nativePath.size() + 16);
    if (!nativePath.empty() && nativePath.front() == '/') {
        out.append("file://");
    } else {
        out.append("file:");
    }
    for (const char ch : nativePath) {
        const auto byte = static_cast<unsigned char>(ch);
        if (isFileUrlPathSafeByte(byte)) {
            out.push_back(ch);
        } else {
            appendPercentEncoded(out, byte);
        }
    }
    return out;
}

std::optional<std::string> localPathFromFileUrl(std::string_view url)
{
    // Strict RFC 8089 local file URL with empty host: "file:///..."
    if (url.size() < 8) {
        return std::nullopt;
    }
    const auto lowerChar = [](char c) noexcept -> char {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    if (lowerChar(url[0]) != 'f' || lowerChar(url[1]) != 'i'
        || lowerChar(url[2]) != 'l' || lowerChar(url[3]) != 'e'
        || url[4] != ':' || url[5] != '/' || url[6] != '/' || url[7] != '/') {
        return std::nullopt;
    }

    const std::string_view encodedPath = url.substr(7); // starts with '/'
    std::string decoded;
    decoded.reserve(encodedPath.size());
    for (size_t i = 0; i < encodedPath.size(); ++i) {
        const char ch = encodedPath[i];
        const auto byte = static_cast<unsigned char>(ch);
        if (ch == '?' || ch == '#') {
            return std::nullopt;
        }
        if (ch == '%') {
            if (i + 2 >= encodedPath.size()) {
                return std::nullopt;
            }
            const int hi = hexNibble(encodedPath[i + 1]);
            const int lo = hexNibble(encodedPath[i + 2]);
            if (hi < 0 || lo < 0) {
                return std::nullopt;
            }
            const auto value = static_cast<unsigned char>((hi << 4) | lo);
            if (value == 0) {
                return std::nullopt;
            }
            decoded.push_back(static_cast<char>(value));
            i += 2;
            continue;
        }
        // Reject characters disallowed unencoded in strict URL mode.
        if (byte <= 0x20 || byte >= 0x7F
            || ch == '<' || ch == '>' || ch == '"' || ch == '{' || ch == '}'
            || ch == '|' || ch == '\\' || ch == '^' || ch == '`'
            || ch == '[' || ch == ']') {
            return std::nullopt;
        }
        decoded.push_back(ch);
    }
    if (decoded.empty()) {
        return std::nullopt;
    }
    return decoded;
}

// ---------------------------------------------------------------------------
// LockFile
// ---------------------------------------------------------------------------

LockFile::LockFile(std::filesystem::path path)
    : path_(std::move(path))
{
}

LockFile::~LockFile()
{
    unlock();
}

LockFile::LockFile(LockFile &&other) noexcept
    : path_(std::move(other.path_))
    , fd_(std::exchange(other.fd_, -1))
    , dev_(std::exchange(other.dev_, 0))
    , ino_(std::exchange(other.ino_, 0))
    , staleLockTimeMs_(other.staleLockTimeMs_)
    , kernelOwnership_(other.kernelOwnership_)
{
}

LockFile &LockFile::operator=(LockFile &&other) noexcept
{
    if (this != &other) {
        unlock();
        path_ = std::move(other.path_);
        fd_ = std::exchange(other.fd_, -1);
        dev_ = std::exchange(other.dev_, 0);
        ino_ = std::exchange(other.ino_, 0);
        staleLockTimeMs_ = other.staleLockTimeMs_;
        kernelOwnership_ = other.kernelOwnership_;
    }
    return *this;
}

// An empty or partial record names no owner, so it cannot protect one on another
// computer. A starter writes its record right after creating the file, so one
// that is still unfinished later was left by a program that was killed.
bool LockFile::unfinishedRecordExpired(const struct stat &st) const noexcept
{
    const int limitMs = staleLockTimeMs_ > 0 ? staleLockTimeMs_ : kUnfinishedRecordMs;
    return std::difftime(std::time(nullptr), st.st_mtime) * 1000.0 > static_cast<double>(limitMs);
}

bool LockFile::tryRemoveStaleLock()
{
    const int fd = ::open(path_.c_str(), O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return errno == ENOENT;
    }
    struct stat st{};
    bool removed = false;
    if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == ::geteuid() && st.st_nlink == 1) {
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0 && sameFileNode(path_, st)) {
            char record[1024]{};
            const ssize_t n = ::read(fd, record, sizeof(record) - 1);
            bool stale = false;
            if (n > 0) {
                const ParsedLockRecord parsed = parseLockRecord(
                    std::string_view(record, static_cast<size_t>(n)));
                if (parsed.complete) {
                    const std::string localHost = currentHostName();
                    const std::string localMachineId = currentMachineId();
                    const std::string localBootId = currentBootId();
                    const bool sameMachine = (!localMachineId.empty() && !parsed.machineId.empty())
                        ? (localMachineId == parsed.machineId)
                        : (!localHost.empty() && localHost == parsed.host);
                    if (sameMachine) {
                        if (!localBootId.empty() && !parsed.bootId.empty() && localBootId != parsed.bootId) {
                            stale = true;
                        } else if (!isProcessAliveWithName(static_cast<pid_t>(parsed.pid), parsed.app)) {
                            stale = true;
                        }
                    } else if (staleLockTimeMs_ > 0) {
                        const double ageSec = std::difftime(std::time(nullptr), st.st_mtime);
                        if (ageSec * 1000.0 > static_cast<double>(staleLockTimeMs_)) {
                            stale = true;
                        }
                    }
                } else {
                    stale = unfinishedRecordExpired(st);
                }
            } else if (n == 0) {
                stale = unfinishedRecordExpired(st);
            }
            if (stale && sameFileNode(path_, st) && ::unlink(path_.c_str()) == 0) {
                removed = true;
            }
        }
    }
    ::close(fd);
    return removed;
}

bool LockFile::tryLock(std::string_view role)
{
    if (fd_ >= 0 || path_.empty()) {
        return fd_ >= 0;
    }
    if (kernelOwnership_) {
        return tryKernelLock(role);
    }
    for (int attempt = 0; attempt < 3; ++attempt) {
        const int fd = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0) {
            if (errno == EEXIST && attempt < 2 && tryRemoveStaleLock()) {
                continue;
            }
            return false;
        }
        struct stat st{};
        if (::fstat(fd, &st) != 0) {
            (void)::unlink(path_.c_str());
            ::close(fd);
            return false;
        }
        // One starter that only inspects the new file lets go at once. One that
        // keeps it owns the lock and the file, which then stays.
        if (!flockUnowned(fd)) {
            ::close(fd);
            return false;
        }
        if (!sameFileNode(path_, st)) {
            ::close(fd);
            continue;
        }
        const std::string payload = lockRecord(role);
        if (!writeAllFd(fd, std::span<const uint8_t>(
                reinterpret_cast<const uint8_t *>(payload.data()), payload.size()))) {
            if (sameFileNode(path_, st)) {
                (void)::unlink(path_.c_str());
            }
            ::close(fd);
            return false;
        }
        fd_ = fd;
        dev_ = st.st_dev;
        ino_ = st.st_ino;
        return true;
    }
    return false;
}

bool LockFile::tryKernelLock(std::string_view role)
{
    for (int attempt = 0; attempt < 3; ++attempt) {
        const int fd = ::open(path_.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
        if (fd < 0) {
            return false;
        }
        struct stat st{};
        if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::geteuid() || st.st_nlink > 1
            || !flockUnowned(fd)) {
            ::close(fd);
            return false;
        }
        // The previous owner unlinks the file on release. A lock on an inode
        // the path no longer names protects nothing.
        if (!sameFileNode(path_, st)) {
            ::close(fd);
            continue;
        }
        const std::string payload = lockRecord(role);
        if (::ftruncate(fd, 0) != 0
            || !writeAllFd(fd, std::span<const uint8_t>(
                reinterpret_cast<const uint8_t *>(payload.data()), payload.size()))) {
            ::close(fd);
            return false;
        }
        fd_ = fd;
        dev_ = st.st_dev;
        ino_ = st.st_ino;
        return true;
    }
    return false;
}

void LockFile::unlock() noexcept
{
    if (fd_ < 0) {
        return;
    }
    struct stat expected{};
    expected.st_dev = dev_;
    expected.st_ino = ino_;
    if (sameFileNode(path_, expected)) {
        (void)::unlink(path_.c_str());
    }
    ::close(fd_);
    fd_ = -1;
    dev_ = 0;
    ino_ = 0;
}

// ---------------------------------------------------------------------------
// ScopedTempDir
// ---------------------------------------------------------------------------

ScopedTempDir::~ScopedTempDir()
{
    if (!path_.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
}

ScopedTempDir::ScopedTempDir(ScopedTempDir &&other) noexcept
    : path_(std::exchange(other.path_, {}))
{
}

ScopedTempDir &ScopedTempDir::operator=(ScopedTempDir &&other) noexcept
{
    if (this != &other) {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
        path_ = std::exchange(other.path_, {});
    }
    return *this;
}

std::optional<ScopedTempDir> ScopedTempDir::create(
    const std::filesystem::path &parentDir,
    std::string_view prefix)
{
    std::filesystem::path tmpl = parentDir / (std::string(prefix) + "XXXXXX");
    std::string buf = tmpl.string();
    if (::mkdtemp(buf.data()) == nullptr) {
        return std::nullopt;
    }
    return ScopedTempDir(std::filesystem::path(buf));
}

} // namespace muzaiten::native
