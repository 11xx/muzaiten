#include "runtime/LocalFileError.h"

#include "core/MediaRef.h"
#include "core/TrackJson.h"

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

QString classifyOpenError(int err, std::string_view nativePath,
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
                return QStringLiteral("library folder isn't available (check if the drive or network share is mounted).");
            }
        }
        return QStringLiteral("file not found on disk (moved or deleted).");
    }
    case EACCES:
    case EPERM:
        return QStringLiteral("permission denied.");
    case ELOOP:
        return QStringLiteral("symbolic links aren't supported.");
    case ESTALE:
    case EHOSTUNREACH:
    case ENETUNREACH:
    case ETIMEDOUT:
    case EIO:
        return QStringLiteral("storage or network share isn't responding.");
    default:
        return QStringLiteral("file couldn't be opened.");
    }
}

QString unreadableRegularFileReason()
{
    return QStringLiteral("path isn't a readable audio file.");
}

QString formatPlaybackError(qsizetype requestedCount, const QString &reason)
{
    const bool multiple = requestedCount > 1;
    const QString trimmed = reason.trimmed();
    if (trimmed.isEmpty()) {
        return multiple
            ? QStringLiteral("Can't play tracks: none of the selected files are available.")
            : QStringLiteral("Can't play track: file isn't available.");
    }
    return multiple
        ? QStringLiteral("Can't play tracks: %1").arg(trimmed)
        : QStringLiteral("Can't play track: %1").arg(trimmed);
}

QString probePathReason(const QString &path,
                        const std::optional<std::vector<std::string>> &enabledRoots,
                        const RootAvailabilityFn &isRootAvailable)
{
    const std::string pathStd = path.toStdString();
    if (pathStd.empty() || TrackJson::publicPath(pathStd) != pathStd || isExtensionMedia(pathStd)) {
        return {};
    }
    std::error_code ec;
    std::string native = std::filesystem::absolute(std::filesystem::path(path.toStdString()), ec).lexically_normal().string();
    while (native.size() > 1 && native.back() == '/') native.pop_back();
    const QString cleaned = QString::fromStdString(native);
    if (cleaned.isEmpty() || !cleaned.startsWith(u'/') || cleaned.startsWith(QLatin1String("//"))
        || cleaned.contains(QChar::Null)) {
        return QStringLiteral("invalid local file path.");
    }
    if (native.empty() || native.size() > 4096) {
        return QStringLiteral("file path isn't supported.");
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
    return ok ? QString{} : unreadableRegularFileReason();
}

} // namespace LocalFileError
