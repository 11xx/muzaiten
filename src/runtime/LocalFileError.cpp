#include "runtime/LocalFileError.h"

#include "core/MediaRef.h"
#include "core/TrackJson.h"
#include "native/Utf8.h"

#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <linux/openat2.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace LocalFileError {
namespace {

std::string_view trimTrailingSlashes(std::string_view path)
{
    while (path.size() > 1 && path.back() == '/') {
        path.remove_suffix(1);
    }
    return path;
}

bool pathUnderRoot(std::string_view path, std::string_view root)
{
    if (root.empty() || path.empty()) return false;
    if (root == "/") return path.front() == '/';
    if (path == root) return true;
    return path.size() > root.size()
        && path.starts_with(root)
        && path[root.size()] == '/';
}

std::optional<std::string_view> matchingRoot(std::string_view nativePath,
                                             const std::optional<std::vector<std::string>> &enabledRoots)
{
    if (!enabledRoots || enabledRoots->empty()) return std::nullopt;
    const std::string_view normalizedPath = trimTrailingSlashes(nativePath);
    std::optional<std::string_view> best;
    for (const std::string &rawRoot : *enabledRoots) {
        const std::string_view root = trimTrailingSlashes(rawRoot);
        if (!pathUnderRoot(normalizedPath, root)) continue;
        if (!best || root.size() > best->size()) {
            best = root;
        }
    }
    return best;
}

} // namespace

bool isLocalRootAvailable(std::string_view rootPath)
{
    if (rootPath.empty()) return false;
    const std::string owned(rootPath);
    DIR *dir = ::opendir(owned.c_str());
    if (dir == nullptr) return false;

    bool hasEntry = false;
    while (const struct dirent *entry = ::readdir(dir)) {
        if (std::strcmp(entry->d_name, ".") == 0 || std::strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        hasEntry = true;
        break;
    }
    ::closedir(dir);
    return hasEntry;
}

std::string classifyOpenError(int err, std::string_view nativePath,
                              const std::optional<std::vector<std::string>> &enabledRoots,
                              const RootAvailabilityFn &isRootAvailable)
{
    switch (err) {
    case ENOENT:
    case ENOTDIR: {
        if (const auto root = matchingRoot(nativePath, enabledRoots)) {
            const bool available = isRootAvailable
                ? isRootAvailable(*root)
                : isLocalRootAvailable(*root);
            if (!available) {
                return "library folder isn't available (check if the drive or network share is mounted).";
            }
        }
        return "file not found on disk (moved or deleted).";
    }
    case EACCES:
    case EPERM:
        return "permission denied.";
    case ELOOP:
        return "symbolic links aren't supported.";
    case ESTALE:
    case EHOSTUNREACH:
    case ENETUNREACH:
    case ETIMEDOUT:
    case EIO:
        return "storage or network share isn't responding.";
    default:
        return "file couldn't be opened.";
    }
}

std::string unreadableRegularFileReason()
{
    return "path isn't a readable audio file.";
}

std::string formatPlaybackError(std::size_t requestedCount, const std::string &reason)
{
    const bool multiple = requestedCount > 1;
    const std::string trimmed = muzaiten::native::trimUnicode(reason);
    if (trimmed.empty()) {
        return multiple
            ? "Can't play tracks: none of the selected files are available."
            : "Can't play track: file isn't available.";
    }
    return multiple
        ? ("Can't play tracks: " + trimmed)
        : ("Can't play track: " + trimmed);
}

std::string probePathReason(const std::string &path,
                            const std::optional<std::vector<std::string>> &enabledRoots,
                            const RootAvailabilityFn &isRootAvailable)
{
    if (path.empty() || TrackJson::publicPath(path) != path || isExtensionMedia(path)) {
        return {};
    }
    std::error_code ec;
    std::string native = std::filesystem::absolute(std::filesystem::path(path), ec).lexically_normal().string();
    while (native.size() > 1 && native.back() == '/') native.pop_back();
    if (native.empty() || native.front() != '/' || native.starts_with("//")
        || native.find('\0') != std::string::npos) {
        return "invalid local file path.";
    }
    if (native.size() > 4096) {
        return "file path isn't supported.";
    }
    const open_how how{O_PATH | O_CLOEXEC, 0, RESOLVE_NO_SYMLINKS};
    const int fd = static_cast<int>(syscall(SYS_openat2, AT_FDCWD, native.c_str(), &how, sizeof how));
    if (fd < 0) {
        const int err = errno;
        return classifyOpenError(err, native, enabledRoots, isRootAvailable);
    }
    struct stat info{};
    const bool ok = (::fstat(fd, &info) == 0) && S_ISREG(info.st_mode) && info.st_size > 0;
    ::close(fd);
    return ok ? std::string{} : unreadableRegularFileReason();
}

} // namespace LocalFileError
