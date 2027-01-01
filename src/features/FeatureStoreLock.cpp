#include "features/FeatureStoreLock.h"

#include "native/Fs.h"
#include "native/SqliteDb.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <limits.h>
#include <signal.h>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace FeatureStoreLock {

namespace {

// Linux follows at most 40 symlinks in one path lookup (MAXSYMLINKS).
constexpr int kMaximumSymlinkExpansions = 40;
constexpr double kPartialStaleSeconds = 30.0;

std::string parentOf(std::string_view resolved)
{
    const std::size_t slash = resolved.rfind('/');
    return slash != std::string_view::npos && slash > 0
        ? std::string(resolved.substr(0, slash))
        : std::string("/");
}

void pushSplitComponents(std::string_view text, std::vector<std::string> &out)
{
    std::size_t start = 0;
    while (start < text.size()) {
        while (start < text.size() && text[start] == '/') {
            ++start;
        }
        if (start >= text.size()) {
            break;
        }
        std::size_t end = text.find('/', start);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        out.emplace_back(text.substr(start, end - start));
        start = end;
    }
}

std::string readRawSymlink(const std::string &path)
{
    std::vector<char> buf(256);
    for (;;) {
        const ssize_t n = ::readlink(path.c_str(), buf.data(), buf.size());
        if (n < 0) {
            return {};
        }
        if (static_cast<std::size_t>(n) < buf.size()) {
            return std::string(buf.data(), static_cast<std::size_t>(n));
        }
        if (buf.size() >= 65536) {
            return {};
        }
        buf.resize(buf.size() * 2);
    }
}

std::string localHostname()
{
    char buf[256]{};
    if (::gethostname(buf, sizeof(buf) - 1) == 0) {
        buf[sizeof(buf) - 1] = '\0';
        return std::string(buf);
    }
    return {};
}

std::string selfExeName()
{
    const std::string exe = readRawSymlink("/proc/self/exe");
    if (exe.empty()) {
        return "muzaiten";
    }
    const std::size_t slash = exe.rfind('/');
    return slash != std::string::npos ? exe.substr(slash + 1) : exe;
}

std::string readProcComm(pid_t pid)
{
    const std::string path = "/proc/" + std::to_string(static_cast<long>(pid)) + "/comm";
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return {};
    }
    char buf[128]{};
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) {
        return {};
    }
    std::string comm(buf, static_cast<std::size_t>(n));
    while (!comm.empty() && (comm.back() == '\n' || comm.back() == '\r')) {
        comm.pop_back();
    }
    return comm;
}

bool isProcessAliveWithName(pid_t pid, std::string_view expectedName)
{
    if (pid <= 0) {
        return false;
    }
    if (::kill(pid, 0) != 0 && errno == ESRCH) {
        return false;
    }
    if (expectedName.empty()) {
        return true;
    }
    const std::string exePath = readRawSymlink("/proc/" + std::to_string(static_cast<long>(pid)) + "/exe");
    if (!exePath.empty()) {
        std::string_view exeView(exePath);
        constexpr std::string_view kDeletedSuffix = " (deleted)";
        if (exeView.ends_with(kDeletedSuffix)) {
            exeView.remove_suffix(kDeletedSuffix.size());
        }
        const std::size_t slash = exeView.rfind('/');
        const std::string_view base = slash != std::string_view::npos ? exeView.substr(slash + 1) : exeView;
        if (base == expectedName) {
            return true;
        }
    }
    const std::string comm = readProcComm(pid);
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
    // Process exists (kill succeeded or EPERM) and /proc details are unreadable;
    // assume it is alive rather than stealing an active holder's lock.
    return exePath.empty();
}

bool sameFile(const char *path, std::uint64_t dev, std::uint64_t ino) noexcept
{
    struct stat current{};
    return ::lstat(path, &current) == 0
        && static_cast<std::uint64_t>(current.st_dev) == dev
        && static_cast<std::uint64_t>(current.st_ino) == ino;
}

bool writeAll(int fd, std::string_view data) noexcept
{
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n = ::write(fd, data.data() + offset, data.size() - offset);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
}

} // namespace

std::string identity(const std::string &storePath)
{
    if (storePath.empty()) {
        return {};
    }

    std::string input = storePath;
    if (input.front() != '/') {
        std::error_code ec;
        const std::filesystem::path cwd = std::filesystem::current_path(ec);
        if (ec) {
            return {};
        }
        input = cwd.string() + '/' + input;
    }

    // Components are resolved left to right, the way realpath(3) resolves them
    // with missing names allowed. The resolved prefix never contains a symlink,
    // so `..` can drop its last component and still match the kernel. A dangling
    // link is expanded like a live one, which lets a missing directory reached
    // through a symlink be created at its real location.
    std::vector<std::string> initial;
    pushSplitComponents(input, initial);
    std::deque<std::string> pending(
        std::make_move_iterator(initial.begin()),
        std::make_move_iterator(initial.end()));

    std::string resolved = "/";
    int expansions = 0;
    while (!pending.empty()) {
        std::string name = std::move(pending.front());
        pending.pop_front();
        if (name == ".") {
            continue;
        }
        if (name == "..") {
            resolved = parentOf(resolved);
            continue;
        }
        std::string candidate = (resolved == "/" ? std::string("/") : resolved + '/') + name;
        struct stat st{};
        if (::lstat(candidate.c_str(), &st) != 0 || !S_ISLNK(st.st_mode)) {
            resolved = std::move(candidate);
            continue;
        }
        if (++expansions > kMaximumSymlinkExpansions) {
            return {};
        }
        const std::string target = readRawSymlink(candidate);
        if (target.empty()) {
            return {};
        }
        if (target.front() == '/') {
            resolved = "/";
        }
        std::vector<std::string> parts;
        pushSplitComponents(target, parts);
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
            pending.push_front(std::move(*it));
        }
    }
    return resolved;
}

std::string lockPath(const std::string &storePath)
{
    const std::string store = identity(storePath);
    return store.empty() ? std::string{} : store + ".lock";
}

bool prepareDirectory(const std::string &storePath)
{
    const std::string store = identity(storePath);
    if (store.empty()) {
        return false;
    }
    const std::string directory = parentOf(store);
    return muzaiten::native::ensureDir(std::filesystem::path(directory)).has_value();
}

FileLock::FileLock(const std::string &path)
    : m_path(path)
{
}

FileLock::~FileLock()
{
    unlock();
}

bool FileLock::tryCreateExclusive()
{
    if (m_path.empty()) {
        m_error = Error::UnknownError;
        return false;
    }

    const int fd = ::open(m_path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) {
        const int err = errno;
        if (err == EEXIST) {
            m_error = Error::LockFailed;
        } else if (err == EACCES || err == EPERM || err == EROFS) {
            m_error = Error::PermissionError;
        } else {
            m_error = Error::UnknownError;
        }
        return false;
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        ::close(fd);
        m_error = Error::UnknownError;
        return false;
    }

    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (sameFile(m_path.c_str(), static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino))) {
            ::unlink(m_path.c_str());
        }
        ::close(fd);
        m_error = Error::LockFailed;
        return false;
    }

    const std::string record = std::to_string(static_cast<long>(::getpid())) + "\n"
        + selfExeName() + "\n"
        + localHostname() + "\n";
    if (!writeAll(fd, record)) {
        if (sameFile(m_path.c_str(), static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino))) {
            ::unlink(m_path.c_str());
        }
        ::close(fd);
        m_error = Error::UnknownError;
        return false;
    }

    m_fd = fd;
    m_dev = static_cast<std::uint64_t>(st.st_dev);
    m_ino = static_cast<std::uint64_t>(st.st_ino);
    m_error = Error::None;
    return true;
}

bool FileLock::tryRemoveStale()
{
    const int fd = ::open(m_path.c_str(), O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return errno == ENOENT;
    }

    bool removed = false;
    struct stat st{};
    if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == ::geteuid() && st.st_nlink == 1) {
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
            char record[1024]{};
            const ssize_t n = ::read(fd, record, sizeof(record) - 1);
            const std::string host = localHostname();
            bool stale = false;
            if (n > 0) {
                char ownerApp[256]{};
                char ownerHost[256]{};
                long pid = 0;
                if (std::sscanf(record, "%ld\n%255[^\n]\n%255[^\n]", &pid, ownerApp, ownerHost) == 3 && pid > 0) {
                    // Only treat a same-host complete record as stale when the
                    // recorded PID no longer belongs to that process. Live
                    // holders without an advisory flock (external lock writers
                    // using the same three-line record format) remain excluded.
                    stale = (host == ownerHost) && !isProcessAliveWithName(static_cast<pid_t>(pid), ownerApp);
                } else {
                    stale = std::difftime(std::time(nullptr), st.st_mtime) > kPartialStaleSeconds;
                }
            } else if (n == 0) {
                stale = std::difftime(std::time(nullptr), st.st_mtime) > kPartialStaleSeconds;
            }
            if (stale
                && sameFile(m_path.c_str(), static_cast<std::uint64_t>(st.st_dev), static_cast<std::uint64_t>(st.st_ino))
                && ::unlink(m_path.c_str()) == 0) {
                removed = true;
            }
        }
    }
    ::close(fd);
    return removed;
}

bool FileLock::tryLock(int timeoutMs)
{
    if (isLocked()) {
        return true;
    }
    const auto deadline = std::chrono::steady_clock::now()
        + std::chrono::milliseconds(std::max(0, timeoutMs));
    for (int staleAttempts = 0;; ) {
        if (tryCreateExclusive()) {
            return true;
        }
        if (m_error != Error::LockFailed) {
            return false;
        }
        if (staleAttempts < 2 && tryRemoveStale()) {
            ++staleAttempts;
            continue;
        }
        if (timeoutMs <= 0 || std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

void FileLock::unlock() noexcept
{
    if (m_fd < 0) {
        return;
    }
    if (sameFile(m_path.c_str(), m_dev, m_ino)) {
        ::unlink(m_path.c_str());
    }
    ::close(m_fd);
    m_fd = -1;
    m_dev = 0;
    m_ino = 0;
}

std::string FileLock::errorString() const
{
    switch (m_error) {
    case Error::None:
        return "none";
    case Error::LockFailed:
        return "lock held by another process";
    case Error::PermissionError:
        return "permission denied";
    case Error::UnknownError:
        return "unknown lock error";
    }
    return "unknown lock error";
}

bool shrinkLog(const std::string &storePath, std::int64_t keepBytes)
{
    const std::string store = identity(storePath);
    if (store.empty()) return false;
    const auto logBytes = [&]() -> std::int64_t {
        std::error_code ec;
        const auto size = std::filesystem::file_size(store + "-wal", ec);
        return ec ? 0 : static_cast<std::int64_t>(size);
    };
    if (logBytes() <= keepBytes) return true;
    FileLock lock(lockPath(store));
    if (!lock.tryLock(0)) return false;
    muzaiten::native::SqliteOpenOptions options;
    options.createIfMissing = false;
    options.walMode = false;
    options.foreignKeys = false;
    options.synchronousNormal = false;
    options.busyTimeoutMs = 0;
    auto db = muzaiten::native::SqliteDb::open(std::filesystem::path(store), options);
    if (!db) return false;
    auto checkpoint = db->prepare("PRAGMA wal_checkpoint(TRUNCATE);");
    if (!checkpoint) return false;
    const auto row = checkpoint->step();
    return row && *row && checkpoint->columnInt(0) == 0;
}

} // namespace FeatureStoreLock
