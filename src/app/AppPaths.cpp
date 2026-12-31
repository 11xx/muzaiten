#include "app/AppPaths.h"

#include "native/Fs.h"
#include "native/Utf8.h"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <optional>
#include <pwd.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace AppPaths {

namespace {

constexpr auto kAppSubdir = "muzaiten";
constexpr auto kConfigFileName = "muzaiten.conf";
std::optional<Profile> processProfile;

std::string envTrimmed(const char *name)
{
    const char *raw = std::getenv(name);
    if (raw == nullptr) return {};
    return std::string(muzaiten::native::trim(raw));
}

bool envIsSet(const char *name)
{
    return std::getenv(name) != nullptr;
}

std::string homeDirPath()
{
    if (const char *home = std::getenv("HOME"); home != nullptr && home[0] == '/') {
        return std::string(home);
    }
    if (const passwd *pw = ::getpwuid(::getuid()); pw != nullptr && pw->pw_dir != nullptr && pw->pw_dir[0] == '/') {
        return std::string(pw->pw_dir);
    }
    return {};
}

std::string cleanAbsolutePath(std::string_view dir)
{
    if (dir.empty()) return {};
    std::error_code ec;
    std::string out = std::filesystem::absolute(std::filesystem::path(dir), ec).lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

std::string joinPath(std::string_view dir, std::string_view child)
{
    if (dir.empty()) return std::string(child);
    if (child.empty()) return std::string(dir);
    if (child.front() == '/') return std::string(child);
    if (dir.back() == '/') return std::string(dir) + std::string(child);
    std::string out;
    out.reserve(dir.size() + 1 + child.size());
    out.append(dir);
    out.push_back('/');
    out.append(child);
    return out;
}

std::unordered_map<std::string, std::string> readIniFile(const std::string &path)
{
    std::unordered_map<std::string, std::string> out;
    std::ifstream in(path);
    if (!in.is_open()) return out;
    std::string section;
    bool first = true;
    for (std::string raw; std::getline(in, raw);) {
        if (first) {
            first = false;
            if (raw.size() >= 3
                && static_cast<unsigned char>(raw[0]) == 0xEF
                && static_cast<unsigned char>(raw[1]) == 0xBB
                && static_cast<unsigned char>(raw[2]) == 0xBF) {
                raw.erase(0, 3);
            }
        }
        std::string_view line = muzaiten::native::trim(raw);
        if (line.empty() || line.front() == '#' || line.front() == ';') continue;
        if (line.front() == '[') {
            const std::size_t close = line.find(']');
            if (close != std::string_view::npos && close > 0) {
                section = std::string(muzaiten::native::trim(line.substr(1, close - 1)));
                if (muzaiten::native::toLowerAscii(section) == "general") section.clear();
            }
            continue;
        }
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos || eq == 0) continue;
        const std::string key(muzaiten::native::trim(line.substr(0, eq)));
        std::string val(muzaiten::native::trim(line.substr(eq + 1)));
        if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
            std::string unescaped;
            unescaped.reserve(val.size() - 2);
            for (std::size_t i = 1; i + 1 < val.size(); ++i) {
                if (val[i] == '\\' && i + 2 < val.size()) {
                    ++i;
                    const char esc = val[i];
                    if (esc == 'n') unescaped.push_back('\n');
                    else if (esc == 't') unescaped.push_back('\t');
                    else if (esc == 'r') unescaped.push_back('\r');
                    else unescaped.push_back(esc);
                } else {
                    unescaped.push_back(val[i]);
                }
            }
            val = std::move(unescaped);
        }
        const std::string fullKey = section.empty() ? key : (section + '/' + key);
        out[fullKey] = std::move(val);
    }
    return out;
}

class Fd {
public:
    explicit Fd(int fd = -1) : m_fd(fd) {}
    ~Fd() { reset(-1); }
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    void reset(int fd)
    {
        if (m_fd >= 0) {
            ::close(m_fd);
        }
        m_fd = fd;
    }
    int get() const { return m_fd; }
    explicit operator bool() const { return m_fd >= 0; }

private:
    int m_fd;
};

struct DirId {
    dev_t dev = 0;
    ino_t ino = 0;
    bool operator==(const DirId &) const = default;
};

struct TargetPath {
    std::string cleanPath;
    DirId anchor{};
    std::vector<std::string> missingSuffix;
    bool valid = false;
};

struct ProfileTargets {
    std::vector<TargetPath> targets;
    bool hasUnresolved = false;
};

struct WalkAnchor {
    DirId dir{};
    std::size_t depth = 0;
};

std::vector<std::string> splitRawPath(std::string_view rawPath)
{
    std::vector<std::string> parts;
    std::size_t start = 0;
    const std::size_t size = rawPath.size();
    while (start < size) {
        while (start < size && rawPath[start] == '/') {
            ++start;
        }
        if (start >= size) {
            break;
        }
        std::size_t end = start;
        while (end < size && rawPath[end] != '/') {
            ++end;
        }
        parts.emplace_back(rawPath.substr(start, end - start));
        start = end;
    }
    return parts;
}

bool isValidComponent(std::string_view part)
{
    return !part.empty() && part != "." && part != ".." && part.find('\0') == std::string_view::npos;
}

std::optional<std::string> readSymlinkTarget(int dirFd, const char *name)
{
    std::string buf(4097, '\0');
    const ssize_t len = ::readlinkat(dirFd, name, buf.data(), buf.size());
    if (len <= 0 || static_cast<std::size_t>(len) >= buf.size()) {
        return std::nullopt;
    }
    buf.resize(static_cast<std::size_t>(len));
    return buf;
}

// Resolve a directory path to the physical (st_dev, st_ino) identity of its deepest
// existing directory ancestor plus any remaining missing raw path components.
TargetPath resolveTargetPath(const std::string &dir)
{
    TargetPath result;
    if (dir.empty()) {
        return result;
    }
    const std::string path = cleanAbsolutePath(dir);
    if (path.empty() || path.front() != '/') {
        return result;
    }
    result.cleanPath = path;
    std::vector<std::string> pending = splitRawPath(path);
    for (const std::string &part : pending) {
        if (!isValidComponent(part)) {
            return {};
        }
    }

    Fd curFd(::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (!curFd) {
        return result;
    }
    struct stat info{};
    if (::fstat(curFd.get(), &info) != 0) {
        return result;
    }
    result.anchor = {info.st_dev, info.st_ino};

    constexpr int kMaxSymlinks = 40;
    int symlinksFollowed = 0;
    std::vector<std::string> suffix;
    std::size_t index = 0;
    while (index < pending.size()) {
        const std::string part = pending[index];
        if (part.empty() || part == ".") {
            ++index;
            continue;
        }
        if (part.find('\0') != std::string::npos) {
            return result;
        }
        if (part == "..") {
            if (!suffix.empty()) {
                suffix.pop_back();
                ++index;
                continue;
            }
            const int parent = ::openat(curFd.get(), "..", O_PATH | O_DIRECTORY | O_CLOEXEC);
            if (parent < 0 || ::fstat(parent, &info) != 0) {
                if (parent >= 0) {
                    ::close(parent);
                }
                return result;
            }
            curFd.reset(parent);
            result.anchor = {info.st_dev, info.st_ino};
            ++index;
            continue;
        }
        if (!suffix.empty()) {
            suffix.push_back(part);
            ++index;
            continue;
        }
        const int next = ::openat(curFd.get(), part.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (next >= 0) {
            if (::fstat(next, &info) != 0) {
                ::close(next);
                return result;
            }
            curFd.reset(next);
            result.anchor = {info.st_dev, info.st_ino};
            ++index;
            continue;
        }
        if (errno == ENOENT) {
            struct stat entry{};
            if (::fstatat(curFd.get(), part.c_str(), &entry, AT_SYMLINK_NOFOLLOW) == 0) {
                if (!S_ISLNK(entry.st_mode) || ++symlinksFollowed > kMaxSymlinks) {
                    return result;
                }
                // Expand dangling symlinks as raw POSIX bytes so aliases pointing into
                // missing directories resolve to the exact physical anchor and suffix.
                const auto linkTarget = readSymlinkTarget(curFd.get(), part.c_str());
                if (!linkTarget) {
                    return result;
                }
                if (!linkTarget->empty() && linkTarget->front() == '/') {
                    const int rootFd = ::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
                    if (rootFd < 0 || ::fstat(rootFd, &info) != 0) {
                        if (rootFd >= 0) {
                            ::close(rootFd);
                        }
                        return result;
                    }
                    curFd.reset(rootFd);
                    result.anchor = {info.st_dev, info.st_ino};
                }
                std::vector<std::string> nextPending = splitRawPath(*linkTarget);
                for (std::size_t rest = index + 1; rest < pending.size(); ++rest) {
                    nextPending.push_back(pending[rest]);
                }
                pending = std::move(nextPending);
                index = 0;
                continue;
            }
            if (errno != ENOENT) {
                return result;
            }
            suffix.push_back(part);
            ++index;
            continue;
        }
        return result;
    }

    result.missingSuffix = std::move(suffix);
    result.valid = true;
    return result;
}

ProfileTargets profileDirectoryTargets(const Profile &profile)
{
    ProfileTargets result;
    result.targets.reserve(5);
    for (const std::string *candidate : {&profile.root, &profile.data, &profile.state, &profile.cache, &profile.config}) {
        if (candidate->empty()) {
            continue;
        }
        TargetPath target = resolveTargetPath(*candidate);
        if (!target.valid) {
            result.hasUnresolved = true;
            continue;
        }
        if (target.cleanPath == "/") {
            continue;
        }
        const bool duplicate = std::ranges::any_of(result.targets, [&target](const TargetPath &existing) {
            return existing.anchor == target.anchor && existing.missingSuffix == target.missingSuffix;
        });
        if (!duplicate) {
            result.targets.push_back(std::move(target));
        }
    }
    return result;
}

std::vector<TargetPath> explicitDirectoryTargets(const Profile &profile)
{
    struct CategoryEntry {
        const std::string *path;
        bool isExplicit;
    };
    std::vector<TargetPath> targets;
    targets.reserve(4 + profile.protectedExplicitPaths.size());
    const auto addTarget = [&targets](const std::string &path) {
        if (path.empty()) {
            return;
        }
        TargetPath target = resolveTargetPath(path);
        if (!target.cleanPath.empty()) {
            targets.push_back(std::move(target));
        }
    };
    const CategoryEntry entries[] = {
        {&profile.data, profile.dataExplicit},
        {&profile.state, profile.stateExplicit},
        {&profile.cache, profile.cacheExplicit},
        {&profile.config, profile.configExplicit},
    };
    for (const auto &entry : entries) {
        if (entry.isExplicit) {
            addTarget(*entry.path);
        }
    }
    for (const std::string &protectedPath : profile.protectedExplicitPaths) {
        addTarget(protectedPath);
    }
    return targets;
}

bool matchesProfileTarget(const std::vector<TargetPath> &targets,
                          const std::vector<WalkAnchor> &anchors,
                          const std::vector<std::string> &relPath,
                          const std::string &nextPart)
{
    for (const WalkAnchor &walk : anchors) {
        if (relPath.size() < walk.depth) {
            continue;
        }
        const std::size_t suffixLen = relPath.size() - walk.depth + 1;
        for (const TargetPath &target : targets) {
            if (!target.valid || target.anchor != walk.dir || target.missingSuffix.size() != suffixLen) {
                continue;
            }
            bool same = true;
            for (std::size_t k = 0; k + 1 < suffixLen; ++k) {
                if (target.missingSuffix[k] != relPath[walk.depth + k]) {
                    same = false;
                    break;
                }
            }
            if (same && target.missingSuffix.back() == nextPart) {
                return true;
            }
        }
    }
    return false;
}

bool isExplicitDirId(const std::vector<TargetPath> &explicitTargets, const DirId &id)
{
    return std::ranges::any_of(explicitTargets, [&id](const TargetPath &target) {
        return target.valid && target.missingSuffix.empty() && target.anchor == id;
    });
}

bool isManagedDirectory(const Profile &profile, const std::string &cleanPath, const char *category,
                        bool explicitOverride, const std::vector<TargetPath> &explicitTargets)
{
    if (explicitOverride || cleanPath.empty()) {
        return false;
    }
    const bool sharesExplicitPath = std::ranges::any_of(explicitTargets, [&cleanPath](const TargetPath &target) {
        return target.cleanPath == cleanPath;
    });
    if (sharesExplicitPath) {
        return false;
    }
    if (!profile.root.empty()) {
        const std::string cleanRoot = cleanAbsolutePath(profile.root);
        const std::string expected = cleanAbsolutePath(joinPath(cleanRoot, category));
        if (cleanPath == expected) {
            return true;
        }
    }
    const auto leaf = std::filesystem::path(cleanPath).filename().string();
    return leaf == kAppSubdir;
}

bool chmodPinnedPathFd(int fd, mode_t mode)
{
#if defined(SYS_fchmodat2) && defined(AT_EMPTY_PATH)
    if (::syscall(SYS_fchmodat2, fd, "", mode, AT_EMPTY_PATH) == 0) {
        return true;
    }
    if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) {
        return false;
    }
#endif
    char procPath[64];
    std::snprintf(procPath, sizeof(procPath), "/proc/self/fd/%d", fd);
    return ::chmod(procPath, mode) == 0;
}

bool tightenPinnedDir(int parentFd, const char *name, const std::vector<TargetPath> &explicitTargets,
                      std::string *error)
{
    constexpr mode_t unwanted = 0077 | S_ISUID | S_ISGID | S_ISVTX;
    const auto fail = [error](int err) {
        if (error && error->empty()) {
            *error = std::string("Could not tighten storage directory permissions: ") + std::strerror(err);
        }
        return false;
    };

    Fd fd(::openat(parentFd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (fd) {
        struct stat info{};
        if (::fstat(fd.get(), &info) != 0) {
            return fail(errno);
        }
        if (!S_ISDIR(info.st_mode) || info.st_uid != ::geteuid()
            || isExplicitDirId(explicitTargets, {info.st_dev, info.st_ino})
            || (info.st_mode & unwanted) == 0) {
            return true;
        }
        if (::fchmod(fd.get(), static_cast<mode_t>(info.st_mode & 0700)) != 0) {
            return fail(errno);
        }
        return true;
    }
    if (errno != EACCES) {
        return true;
    }
    // Unreadable owner-owned directories (for example mode 0330) reject O_RDONLY;
    // pin the directory inode with O_PATH and strip non-owner bits through the
    // descriptor without granting owner read permission or re-resolving pathnames.
    fd.reset(::openat(parentFd, name, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!fd) {
        return fail(errno);
    }
    struct stat info{};
    if (::fstat(fd.get(), &info) != 0) {
        return fail(errno);
    }
    if (!S_ISDIR(info.st_mode) || info.st_uid != ::geteuid()
        || isExplicitDirId(explicitTargets, {info.st_dev, info.st_ino})
        || (info.st_mode & unwanted) == 0) {
        return true;
    }
    if (!chmodPinnedPathFd(fd.get(), static_cast<mode_t>(info.st_mode & 0700))) {
        return fail(errno);
    }
    return true;
}

// Create missing profile directories privately through a pinned parent descriptor.
// Repair permissions on pre-existing directories only when they are Muzaiten-managed,
// not explicitly selected by any profile category, and reached without traversing symlinks.
std::string ensure(const Profile &profile, const std::string &dir, const char *category,
                   bool explicitOverride, bool create, std::string *error = nullptr)
{
    if (!create || dir.empty()) {
        return dir;
    }
    const std::string path = cleanAbsolutePath(dir);
    if (path.empty() || path.front() != '/' || path == "/") {
        return dir;
    }
    const std::vector<std::string> parts = splitRawPath(path);
    if (parts.empty()) {
        return dir;
    }
    for (const std::string &part : parts) {
        if (!isValidComponent(part)) {
            return dir;
        }
    }

    const std::vector<TargetPath> explicitTargets = explicitDirectoryTargets(profile);
    const bool managed = isManagedDirectory(profile, path, category, explicitOverride, explicitTargets);

    Fd parentFd(::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (!parentFd) {
        return dir;
    }
    struct stat rootInfo{};
    if (::fstat(parentFd.get(), &rootInfo) != 0) {
        return dir;
    }

    std::vector<std::string> pending = parts;
    std::vector<std::string> relPath;
    relPath.reserve(pending.size());
    bool sawSymlink = false;
    constexpr int kMaxSymlinks = 40;
    int symlinksFollowed = 0;
    std::vector<WalkAnchor> walkAnchors;
    walkAnchors.reserve(pending.size() + 1);
    walkAnchors.push_back({{rootInfo.st_dev, rootInfo.st_ino}, 0});

    std::size_t index = 0;
    const auto expandSymlink = [&](const std::string &name, std::size_t currentIndex) -> bool {
        if (++symlinksFollowed > kMaxSymlinks) {
            return false;
        }
        const auto linkTarget = readSymlinkTarget(parentFd.get(), name.c_str());
        if (!linkTarget) {
            return false;
        }
        sawSymlink = true;
        if (!linkTarget->empty() && linkTarget->front() == '/') {
            const int rootFd = ::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC);
            struct stat info{};
            if (rootFd < 0 || ::fstat(rootFd, &info) != 0) {
                if (rootFd >= 0) {
                    ::close(rootFd);
                }
                return false;
            }
            parentFd.reset(rootFd);
            relPath.clear();
            walkAnchors.clear();
            walkAnchors.push_back({{info.st_dev, info.st_ino}, 0});
        } else {
            struct stat info{};
            if (::fstat(parentFd.get(), &info) != 0) {
                return false;
            }
            relPath.clear();
            walkAnchors.clear();
            walkAnchors.push_back({{info.st_dev, info.st_ino}, 0});
        }
        std::vector<std::string> nextPending;
        for (const std::string &comp : splitRawPath(*linkTarget)) {
            if (comp.empty() || comp == ".") {
                continue;
            }
            if (comp.find('\0') != std::string::npos) {
                return false;
            }
            nextPending.push_back(comp);
        }
        for (std::size_t rest = currentIndex + 1; rest < pending.size(); ++rest) {
            nextPending.push_back(pending[rest]);
        }
        pending = std::move(nextPending);
        index = 0;
        return true;
    };

    while (index < pending.size()) {
        const std::string part = pending[index];
        if (part.empty() || part == ".") {
            ++index;
            continue;
        }
        if (part.find('\0') != std::string::npos) {
            return dir;
        }
        const bool isLast = (index + 1 == pending.size());
        if (part == "..") {
            const int parent = ::openat(parentFd.get(), "..", O_PATH | O_DIRECTORY | O_CLOEXEC);
            if (parent < 0) {
                return dir;
            }
            struct stat info{};
            if (::fstat(parent, &info) != 0) {
                ::close(parent);
                return dir;
            }
            parentFd.reset(parent);
            const DirId upId{info.st_dev, info.st_ino};
            if (!relPath.empty()) {
                relPath.pop_back();
                while (!walkAnchors.empty() && walkAnchors.back().depth > relPath.size()) {
                    walkAnchors.pop_back();
                }
                if (walkAnchors.empty() || walkAnchors.back().depth < relPath.size()) {
                    walkAnchors.push_back({upId, relPath.size()});
                } else if (walkAnchors.back().dir != upId) {
                    relPath.clear();
                    walkAnchors.clear();
                    walkAnchors.push_back({upId, 0});
                }
            } else {
                walkAnchors.clear();
                walkAnchors.push_back({upId, 0});
            }
            ++index;
            continue;
        }

        if (isLast) {
            const bool created = ::mkdirat(parentFd.get(), part.c_str(), 0700) == 0;
            if (created) {
                return dir;
            }
            if (errno != EEXIST) {
                return dir;
            }
            struct stat entry{};
            if (::fstatat(parentFd.get(), part.c_str(), &entry, AT_SYMLINK_NOFOLLOW) == 0
                && S_ISLNK(entry.st_mode)) {
                Fd targetFd(::openat(parentFd.get(), part.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
                if (targetFd) {
                    return dir;
                }
                if (errno == ENOENT) {
                    if (!expandSymlink(part, index)) {
                        return dir;
                    }
                    continue;
                }
                return dir;
            }
            if (managed && !sawSymlink) {
                tightenPinnedDir(parentFd.get(), part.c_str(), explicitTargets, error);
            }
            return dir;
        }

        int next = ::openat(parentFd.get(), part.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next >= 0) {
            struct stat info{};
            if (::fstat(next, &info) != 0) {
                ::close(next);
                return dir;
            }
            parentFd.reset(next);
            relPath.push_back(part);
            walkAnchors.push_back({{info.st_dev, info.st_ino}, relPath.size()});
            ++index;
            continue;
        }
        if (errno == ENOENT) {
            // Re-resolve profile targets against live physical directory identities so
            // newly created parents re-entered through aliases still match reliably.
            const ProfileTargets profileTargets = profileDirectoryTargets(profile);
            const bool isProfileDir = profileTargets.hasUnresolved
                || matchesProfileTarget(profileTargets.targets, walkAnchors, relPath, part);
            const bool made = ::mkdirat(parentFd.get(), part.c_str(), isProfileDir ? 0700 : 0777) == 0;
            if (!made && errno != EEXIST) {
                return dir;
            }
            next = ::openat(parentFd.get(), part.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (next < 0) {
                return dir;
            }
            struct stat info{};
            if (::fstat(next, &info) != 0) {
                ::close(next);
                return dir;
            }
            relPath.push_back(part);
            walkAnchors.push_back({{info.st_dev, info.st_ino}, relPath.size()});
            parentFd.reset(next);
            ++index;
            continue;
        }
        if (errno == ELOOP || errno == ENOTDIR) {
            struct stat entry{};
            if (::fstatat(parentFd.get(), part.c_str(), &entry, AT_SYMLINK_NOFOLLOW) != 0
                || !S_ISLNK(entry.st_mode)) {
                return dir;
            }
            // Allow existing or dangling directory aliases when creating missing
            // directories, but never repair pre-existing directories through symlinks.
            sawSymlink = true;
            next = ::openat(parentFd.get(), part.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
            if (next >= 0) {
                struct stat info{};
                if (::fstat(next, &info) != 0) {
                    ::close(next);
                    return dir;
                }
                parentFd.reset(next);
                relPath.clear();
                walkAnchors.clear();
                walkAnchors.push_back({{info.st_dev, info.st_ino}, 0});
                ++index;
                continue;
            }
            if (errno == ENOENT) {
                if (!expandSymlink(part, index)) {
                    return dir;
                }
                continue;
            }
            return dir;
        }
        return dir;
    }
    return dir;
}

std::string expandUser(std::string_view path)
{
    if (path == "~") {
        return homeDirPath();
    }
    if (path.starts_with("~/")) {
        return homeDirPath() + std::string(path.substr(1));
    }
    return std::string(path);
}

// MUZAITEN_STATE_ROOT env / MUZAITEN_DEV_STATE shortcut -> a single
// root under which every category lives as <root>/<category>. Empty if unset.
std::string combinedRoot()
{
    const std::string envRoot = envTrimmed("MUZAITEN_STATE_ROOT");
    if (!envRoot.empty()) {
        return cleanAbsolutePath(expandUser(envRoot));
    }
    if (envIsSet("MUZAITEN_DEV_STATE")) {
        // CWD-relative on purpose: the dev store is the same ./dev-state regardless
        // of which build directory the binary lives in.
        return cleanAbsolutePath("dev-state");
    }
    return {};
}

struct ResolvedOverride {
    std::string path;
    bool isExplicit = false;
};

ResolvedOverride overrideDir(const char *envVar, const std::string &root, const char *subdir)
{
    const std::string fromEnv = envTrimmed(envVar);
    if (!fromEnv.empty()) {
        return {cleanAbsolutePath(expandUser(fromEnv)), true};
    }
    return {root.empty() ? std::string() : joinPath(root, subdir), false};
}

std::string xdgDir(const char *xdgVar, const char *xdgFallback)
{
    const std::string xdg = envTrimmed(xdgVar);
    const std::string base = !xdg.empty() ? xdg : (homeDirPath() + xdgFallback);
    return joinPath(base, kAppSubdir);
}

ResolvedOverride configuredDataOverride(const std::string &root)
{
    return overrideDir("MUZAITEN_DATA_DIR", root, "data");
}

ResolvedOverride configDirectory(const std::string &root, const std::string &fallback)
{
    auto resolved = overrideDir("MUZAITEN_CONFIG_DIR", root, "config");
    if (resolved.path.empty()) {
        resolved.path = fallback;
    }
    return resolved;
}

std::string settingPath(const std::unordered_map<std::string, std::string> *settings,
                        const std::string &key, const std::string &fallback)
{
    if (settings == nullptr) return fallback;
    const auto it = settings->find(key);
    if (it == settings->end()) return fallback;
    const std::string_view value = muzaiten::native::trim(it->second);
    return value.empty() ? fallback : cleanAbsolutePath(expandUser(value));
}

Profile withConfigDefaults(Profile profile, const Profile &defaults)
{
    const std::string file = joinPath(profile.config, kConfigFileName);
    std::optional<std::unordered_map<std::string, std::string>> settings;
    std::error_code ec;
    if ((profile.data.empty() || profile.state.empty() || profile.cache.empty())
        && std::filesystem::exists(std::filesystem::path(file), ec)) {
        settings = readIniFile(file);
    }
    const auto fill = [&settings](std::string &dir, bool &usesConfig, bool &isExplicit,
                                  const std::string &fallback, const std::string &key) {
        if (!dir.empty()) return;
        usesConfig = true;
        std::string configured;
        if (settings) {
            if (const auto it = settings->find(key); it != settings->end()) {
                configured = std::string(muzaiten::native::trim(it->second));
            }
        }
        if (!configured.empty()) {
            isExplicit = true;
            dir = cleanAbsolutePath(expandUser(configured));
        } else {
            isExplicit = false;
            dir = fallback;
        }
    };
    fill(profile.data, profile.dataUsesConfig, profile.dataExplicit, defaults.data, "paths/data");
    fill(profile.state, profile.stateUsesConfig, profile.stateExplicit, defaults.state, "paths/state");
    fill(profile.cache, profile.cacheUsesConfig, profile.cacheExplicit, defaults.cache, "paths/cache");
    return profile;
}

std::string profileDir(const Profile &profile, const std::string &dir, const char *category, bool usesConfig,
                       bool explicitOverride, bool create, std::string *error)
{
    if (usesConfig) ensure(profile, profile.config, "config", profile.configExplicit, create, nullptr);
    return ensure(profile, dir, category, explicitOverride, create, error);
}

} // namespace

Profile xdgProfile()
{
    return {{}, xdgDir("XDG_DATA_HOME", "/.local/share"), xdgDir("XDG_STATE_HOME", "/.local/state"),
        xdgDir("XDG_CACHE_HOME", "/.cache"), xdgDir("XDG_CONFIG_HOME", "/.config")};
}

std::string unpairedDir(const Profile &profile)
{
    if (!profile.root.empty()) {
        if (profile.data != joinPath(profile.root, "data")) return profile.data;
        return profile.state == joinPath(profile.root, "state") ? std::string() : profile.state;
    }
    const passwd *account = ::getpwuid(::getuid());
    bool usualData = false;
    for (const auto &home : {homeDirPath(), std::string(account && account->pw_dir ? account->pw_dir : "")}) {
        std::error_code ec;
        const bool data = std::filesystem::equivalent(profile.data, joinPath(home + "/.local/share", kAppSubdir), ec);
        if (data && std::filesystem::equivalent(profile.state, joinPath(home + "/.local/state", kAppSubdir), ec)) return {};
        usualData = usualData || data;
    }
    return usualData ? profile.data : profile.state;
}

Profile ordinaryProfile()
{
    const auto defaults = xdgProfile();
    return withConfigDefaults(Profile{.root = {}, .data = {}, .state = {}, .cache = {}, .config = defaults.config}, defaults);
}

Profile resolveProfile()
{
    const auto defaults = xdgProfile();
    const std::string root = combinedRoot();
    const auto data = configuredDataOverride(root);
    const auto state = overrideDir("MUZAITEN_STATE_DIR", root, "state");
    const auto cache = overrideDir("MUZAITEN_CACHE_DIR", root, "cache");
    const auto config = configDirectory(root, defaults.config);
    return withConfigDefaults(Profile{
        .root = root,
        .data = data.path,
        .state = state.path,
        .cache = cache.path,
        .config = config.path,
        .dataExplicit = data.isExplicit,
        .stateExplicit = state.isExplicit,
        .cacheExplicit = cache.isExplicit,
        .configExplicit = config.isExplicit,
    }, defaults);
}

void useProcessProfile(const Profile &profile)
{
    assert(!processProfile.has_value());
    processProfile = profile;
}

std::string requestedDataDir()
{
    const std::string root = combinedRoot();
    const auto override = configuredDataOverride(root);
    if (!override.path.empty()) return override.path;
    const auto defaults = xdgProfile();
    const std::string file = joinPath(configDirectory(root, defaults.config).path, kConfigFileName);
    const auto settings = readIniFile(file);
    return settingPath(&settings, "paths/data", defaults.data);
}

std::string dataDir(const Profile &profile, bool create, std::string *error)
{
    return profileDir(profile, profile.data, "data", profile.dataUsesConfig, profile.dataExplicit, create, error);
}

std::string stateDir(const Profile &profile, bool create, std::string *error)
{
    return profileDir(profile, profile.state, "state", profile.stateUsesConfig, profile.stateExplicit, create, error);
}

std::string cacheDir(const Profile &profile, bool create, std::string *error)
{
    return profileDir(profile, profile.cache, "cache", profile.cacheUsesConfig, profile.cacheExplicit, create, error);
}

std::string configDir(const Profile &profile, bool create, std::string *error)
{
    return ensure(profile, profile.config, "config", profile.configExplicit, create, error);
}

std::string stateDir()
{
    return stateDir(processProfile ? *processProfile : resolveProfile(), true);
}

std::string cacheDir()
{
    return cacheDir(processProfile ? *processProfile : resolveProfile(), true);
}

std::string configDir()
{
    return configDir(processProfile ? *processProfile : resolveProfile(), true);
}

void writeDefaultConfigIfMissing(const Profile &profile)
{
    const std::string path = joinPath(configDir(profile, true), kConfigFileName);
    std::error_code ec;
    const std::filesystem::path fsPath(path);
    if (std::filesystem::exists(fsPath, ec)) {
        return;
    }
    std::ofstream file(fsPath);
    if (!file.is_open()) {
        return;
    }
    // A fully-commented template: it has no effect until a user uncomments a key.
    // CLI flags and environment variables always override these values.
    file <<
        "# muzaiten configuration (INI). Values here are used only when the matching\n"
        "# CLI flag or environment variable is not set; flags and env vars win.\n"
        "\n"
        "[paths]\n"
        "# Library database (default: $XDG_DATA_HOME/muzaiten or ~/.local/share/muzaiten).\n"
        "#data = ~/Music/muzaiten\n"
        "# UI preferences + session state (default: $XDG_STATE_HOME/muzaiten or ~/.local/state/muzaiten).\n"
        "#state = ~/.local/state/muzaiten\n"
        "# Artwork cache (default: $XDG_CACHE_HOME/muzaiten or ~/.cache/muzaiten).\n"
        "#cache = ~/.cache/muzaiten\n";
}

} // namespace AppPaths
