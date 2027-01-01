#include "app/StorePathChecks.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <map>
#include <unistd.h>
#include <utility>
#include <vector>
#ifdef __linux__
#include <linux/fs.h>
#include <sys/ioctl.h>
#endif

namespace StorePaths {
namespace fs = std::filesystem;

fs::path absolute(std::string_view path)
{
    const fs::path native(path);
    if (native.is_absolute()) return native;
    std::error_code ec;
    return fs::current_path(ec) / native;
}

// Canonicalize every existing prefix. A missing suffix can be checked against
// the nearest existing ancestor, but even a dangling link must resolve, and
// parent traversal after a missing component is refused so lexical folding
// cannot bypass uncanonicalized symlinks.
fs::path resolvedPath(std::string_view path)
{
    const auto input = absolute(path);
    auto resolved = input.root_path();
    bool missing = false;
    for (const auto &part : input.relative_path()) {
        if (missing) {
            if (part == "..") {
                throw Refusal(std::string(path), "Cannot verify an isolated store path");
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
            throw Refusal(std::string(path), "Cannot verify an isolated store path");
        }
    }
    resolved = resolved.lexically_normal();
    if (!resolved.has_filename() && resolved.has_relative_path()) resolved = resolved.parent_path();
    return resolved;
}

bool within(const fs::path &path, const fs::path &root)
{
    return std::ranges::mismatch(root, path).in1 == root.end();
}

Refusal::Refusal(std::string location, std::string message)
    : std::runtime_error(std::move(message)), path(std::move(location))
{
}

fs::path upgradeArea(std::string_view dataDirectory)
{
    return resolvedPath(dataDirectory) / "legacy-upgrade";
}

fs::path ordinaryDataRoot(const AppPaths::Profile &profile)
{
    const auto ordinary = AppPaths::ordinaryProfile();
    if (!profile.root.empty() || profile.data != ordinary.data || profile.state != ordinary.state ||
        profile.cache != ordinary.cache || profile.config != ordinary.config)
        throw Refusal(profile.data, "Library adoption requires the configured installation paths");

    std::vector<fs::path> roots;
    for (const auto &name : {profile.data, profile.state, profile.cache, profile.config}) {
        const auto path = resolvedPath(name);
        if (!path.has_filename() || absolute(name) != path ||
            std::ranges::any_of(roots, [&](const auto &other) { return within(path, other) || within(other, path); }))
            throw Refusal(name, "Library adoption requires distinct, direct installation directories");
        struct stat info{};
        if (::lstat(path.c_str(), &info) == 0) {
            if (!S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() || (info.st_mode & (S_IWGRP | S_IWOTH)))
                throw Refusal(name, "The installation directory must be owned by the current user");
        } else if (errno != ENOENT) {
            throw Refusal(name, "Cannot inspect the installation directory");
        }
        roots.push_back(path);
    }
    return roots.front();
}

namespace {
thread_local const UpgradeStaging *upgradeStaging = nullptr;
}

UpgradeStaging::UpgradeStaging(const fs::path &directory, std::string name)
    : workspace(resolvedPath(directory.string())), preparation(std::move(name)), outer(std::exchange(upgradeStaging, this))
{
}

UpgradeStaging::~UpgradeStaging() { upgradeStaging = outer; }

bool UpgradeStaging::admits(const fs::path &root)
{
    const auto name = root.filename().string();
    return upgradeStaging && root.parent_path() == upgradeStaging->workspace
        && (name == upgradeStaging->preparation || name.starts_with(".muzaiten-restore-"));
}

fs::path isolatedRoot(const AppPaths::Profile &profile)
{
    if (profile.root.empty()) {
        throw Refusal({}, "A non-legacy store generation requires an explicit isolated state root");
    }
    const auto root = resolvedPath(profile.root);
    const auto xdg = AppPaths::xdgProfile();
    const auto ordinary = AppPaths::ordinaryProfile();
    for (const auto &path : {xdg.data, xdg.state, xdg.cache, xdg.config,
                             ordinary.data, ordinary.state, ordinary.cache}) {
        if ((path == xdg.data || path == ordinary.data) && within(root, upgradeArea(path))
            && UpgradeStaging::admits(root)) continue;
        const auto target = resolvedPath(path);
        if (within(root, target) || within(target, root)) {
            throw Refusal(profile.root, "The isolated state root overlaps the ordinary profile");
        }
    }
    return root;
}

fs::path contained(std::string_view path, const fs::path &root)
{
    const auto target = resolvedPath(path);
    if (!within(target, root))
        throw Refusal(std::string(path), "Store path escapes the isolated state root");
    return target;
}

namespace {

fs::path checkDatabaseFile(std::string_view path, const fs::path &root, bool noAliases)
{
    const auto target = contained(path, root);
    if (noAliases && absolute(path) != target)
        throw Refusal(std::string(path), "Store path uses an alias");
    // One look at the file, because another program can remove it between two.
    // A file that is just being removed has no name left.
    struct stat info {};
    if (::stat(target.c_str(), &info) != 0) {
        if (errno == ENOENT) return target;
    } else if (S_ISREG(info.st_mode) && info.st_nlink <= 1) {
        return target;
    }
    throw Refusal(std::string(path), "Cannot verify an isolated store file");
}

}

std::optional<struct stat> privateFile(const fs::path &path)
{
    struct stat info {};
    const std::string name = path.string();
    if (::lstat(path.c_str(), &info) != 0) {
        if (errno == ENOENT) return std::nullopt;
        throw Refusal(name, "Cannot verify domain store file");
    }
    if (info.st_nlink == 0) return std::nullopt;
    if (!S_ISREG(info.st_mode) || info.st_uid != geteuid()
        || (info.st_mode & (S_IWGRP | S_IWOTH)) || info.st_nlink != 1)
        throw Refusal(name, "Unsafe domain store file");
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

void checkDatabase(std::string_view db, const fs::path &root, bool noAliases)
{
    const auto target = checkDatabaseFile(db, root, noAliases);
    const std::string canonical = target.string();
    const bool aliased = absolute(db) != target;
    const std::string dbStr(db);
    for (const auto *suffix : {"-wal", "-shm", "-journal", ".lock"}) {
        checkDatabaseFile(dbStr + suffix, root, noAliases);
        if (aliased) checkDatabaseFile(canonical + suffix, root, noAliases);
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
