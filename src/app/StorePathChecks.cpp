#include "app/StorePathChecks.h"

#include <QDir>
#include <QFile>

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <map>
#include <unistd.h>
#include <vector>
#ifdef __linux__
#include <linux/fs.h>
#include <sys/ioctl.h>
#endif

namespace StorePaths {
namespace fs = std::filesystem;

fs::path absolute(const QString &path)
{
    const fs::path native = QFile::encodeName(path).constData();
    if (native.is_absolute()) return native;
    return fs::path(QFile::encodeName(QDir::currentPath()).constData()) / native;
}

// Canonicalize every existing prefix. A missing suffix can be checked against
// the nearest existing ancestor, but even a dangling link must resolve, and
// parent traversal after a missing component is refused so lexical folding
// cannot bypass uncanonicalized symlinks.
fs::path resolvedPath(const QString &path)
{
    const auto input = absolute(path);
    auto resolved = input.root_path();
    bool missing = false;
    for (const auto &part : input.relative_path()) {
        if (missing) {
            if (part == "..") {
                throw Refusal(path, QStringLiteral("Cannot verify an isolated store path"));
            }
            resolved /= part;
            continue;
        }
        resolved /= part;
        std::error_code error;
        const auto status = fs::symlink_status(resolved, error);
        if (error == std::errc::no_such_file_or_directory) {
            missing = true;
            continue;
        }
        if (!error && (fs::is_symlink(status) || part == "..")) {
            resolved = fs::canonical(resolved, error);
        }
        if (error) {
            throw Refusal(path, QStringLiteral("Cannot verify an isolated store path"));
        }
    }
    resolved = resolved.lexically_normal();
    if (!resolved.has_filename() && resolved.has_relative_path()) resolved = resolved.parent_path();
    return resolved;
}

bool within(const fs::path &path, const fs::path &root)
{
    return std::ranges::starts_with(path, root);
}

Refusal::Refusal(QString location, QString message)
    : std::runtime_error(message.toStdString()), path(std::move(location))
{
}

fs::path ordinaryDataRoot(const AppPaths::Profile &profile)
{
    const auto ordinary = AppPaths::ordinaryProfile();
    if (!profile.root.isEmpty() || profile.data != ordinary.data || profile.state != ordinary.state ||
        profile.cache != ordinary.cache || profile.config != ordinary.config)
        throw Refusal(profile.data, QStringLiteral("Library adoption requires the configured installation paths"));

    std::vector<fs::path> roots;
    for (const auto &name : {profile.data, profile.state, profile.cache, profile.config}) {
        const auto path = resolvedPath(name);
        if (!path.has_filename() || absolute(name) != path ||
            std::ranges::any_of(roots, [&](const auto &other) { return within(path, other) || within(other, path); }))
            throw Refusal(name, QStringLiteral("Library adoption requires distinct, direct installation directories"));
        struct stat info{};
        if (::lstat(path.c_str(), &info) == 0) {
            if (!S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() || (info.st_mode & (S_IWGRP | S_IWOTH)))
                throw Refusal(name, QStringLiteral("The installation directory must be owned by the current user"));
        } else if (errno != ENOENT) {
            throw Refusal(name, QStringLiteral("Cannot inspect the installation directory"));
        }
        roots.push_back(path);
    }
    return roots.front();
}

fs::path isolatedRoot(const AppPaths::Profile &profile)
{
    if (profile.root.isEmpty()) {
        throw Refusal({}, QStringLiteral("A non-legacy store generation requires an explicit isolated state root"));
    }
    const auto root = resolvedPath(profile.root);
    const auto xdg = AppPaths::xdgProfile();
    const auto ordinary = AppPaths::ordinaryProfile();
    for (const auto &path : {xdg.data, xdg.state, xdg.cache, xdg.config,
                             ordinary.data, ordinary.state, ordinary.cache}) {
        const auto target = resolvedPath(path);
        if (within(root, target) || within(target, root)) {
            throw Refusal(profile.root, QStringLiteral("The isolated state root overlaps the ordinary profile"));
        }
    }
    return root;
}

fs::path contained(const QString &path, const fs::path &root)
{
    const auto target = resolvedPath(path);
    if (!within(target, root))
        throw Refusal(path, QStringLiteral("Store path escapes the isolated state root"));
    return target;
}

namespace {

fs::path checkDatabaseFile(const QString &path, const fs::path &root, bool noAliases)
{
    const auto target = contained(path, root);
    if (noAliases && absolute(path) != target)
        throw Refusal(path, QStringLiteral("Store path uses an alias"));
    std::error_code error;
    const auto status = fs::status(target, error);
    if (error == std::errc::no_such_file_or_directory) return target;
    if (!error && fs::is_regular_file(status)) {
        const auto links = fs::hard_link_count(target, error);
        if (!error && links == 1) return target;
        if (noAliases && error == std::errc::no_such_file_or_directory) return target;
    }
    throw Refusal(path, QStringLiteral("Cannot verify an isolated store file"));
}

}

std::optional<struct stat> privateFile(const fs::path &path)
{
    struct stat info {};
    const auto name = QFile::decodeName(path.c_str());
    if (::lstat(path.c_str(), &info) != 0) {
        if (errno == ENOENT) return std::nullopt;
        throw Refusal(name, QStringLiteral("Cannot verify domain store file"));
    }
    if (!S_ISREG(info.st_mode) || info.st_uid != geteuid()
        || (info.st_mode & (S_IWGRP | S_IWOTH)) || info.st_nlink != 1)
        throw Refusal(name, QStringLiteral("Unsafe domain store file"));
    return info;
}

bool statUnchanged(const struct stat &before, const struct stat &after)
{
    return before.st_dev == after.st_dev && before.st_ino == after.st_ino
        && before.st_size == after.st_size && before.st_mode == after.st_mode
        && before.st_uid == after.st_uid && before.st_gid == after.st_gid
        && before.st_mtim.tv_sec == after.st_mtim.tv_sec
        && before.st_mtim.tv_nsec == after.st_mtim.tv_nsec;
}

bool copyStoreFileToScratch(const fs::path &source, const struct stat &expectedStat, const fs::path &destination)
{
    const int src = ::open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (src < 0) return false;
    struct FdGuard {
        int fd;
        ~FdGuard() { if (fd >= 0) ::close(fd); }
    } srcGuard{src};

    struct stat openedStat{};
    if (::fstat(src, &openedStat) != 0 || !statUnchanged(expectedStat, openedStat))
        return false;

    const int dst = ::open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (dst < 0) return false;
    FdGuard dstGuard{dst};

    const auto expectedBytes = static_cast<std::uint64_t>(expectedStat.st_size);
#ifdef FICLONE
    if (expectedBytes > 0 && ::ioctl(dst, FICLONE, src) == 0) {
        struct stat afterSrc{};
        struct stat afterDst{};
        if (::fstat(src, &afterSrc) == 0 && statUnchanged(expectedStat, afterSrc)
            && ::fstat(dst, &afterDst) == 0 && static_cast<std::uint64_t>(afterDst.st_size) == expectedBytes)
            return true;
        if (::ftruncate(dst, 0) != 0) return false;
    }
#endif

    std::array<char, 65536> buffer{};
    std::uint64_t copied = 0;
    while (copied < expectedBytes) {
        const auto chunk = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), expectedBytes - copied));
        const auto count = ::pread(src, buffer.data(), chunk, static_cast<off_t>(copied));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        for (ssize_t written = 0; written < count;) {
            const auto out = ::write(dst, buffer.data() + written, static_cast<std::size_t>(count - written));
            if (out < 0 && errno == EINTR) continue;
            if (out <= 0) return false;
            written += out;
        }
        copied += static_cast<std::uint64_t>(count);
    }
    char extra = 0;
    return ::pread(src, &extra, 1, static_cast<off_t>(copied)) == 0;
}

void checkDatabase(const QString &db, const fs::path &root, bool noAliases)
{
    const auto target = checkDatabaseFile(db, root, noAliases);
    const QString canonical = QFile::decodeName(target.c_str());
    const bool aliased = absolute(db) != target;
    for (const auto *suffix : {"-wal", "-shm", "-journal", ".lock"}) {
        const auto extension = QString::fromLatin1(suffix);
        checkDatabaseFile(db + extension, root, noAliases);
        if (aliased) checkDatabaseFile(canonical + extension, root, noAliases);
    }
}

LibraryRootsLock lockLibraryRoots(const fs::path &libraryDatabasePath)
{
    if (libraryDatabasePath.empty()) return {};
    const auto key = libraryDatabasePath.lexically_normal();
    static std::mutex registryMutex;
    static std::map<fs::path, std::weak_ptr<std::recursive_mutex>> registry;
    std::shared_ptr<std::recursive_mutex> mutex;
    {
        std::lock_guard<std::mutex> guard(registryMutex);
        auto &slot = registry[key];
        mutex = slot.lock();
        if (!mutex) {
            mutex = std::make_shared<std::recursive_mutex>();
            slot = mutex;
        }
        if (registry.size() > 64) {
            std::erase_if(registry, [](const auto &entry) { return entry.second.expired(); });
        }
    }
    std::unique_lock<std::recursive_mutex> lock(*mutex);
    return LibraryRootsLock(std::move(mutex), std::move(lock));
}

}
