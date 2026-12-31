#include "fs/FilePublish.h"

#include "native/Crypto.h"
#include "native/Fs.h"

#include <cerrno>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace FilePublish {

namespace {

std::function<void()> beforePublishHook;
int (*linkFunction)(const char *, const char *) = ::link;
std::function<int(int)> fallbackSync;

bool occupied(const std::string &path) noexcept
{
    struct stat st{};
    return ::lstat(path.c_str(), &st) == 0;
}

// The errors link(2) reports on filesystems without hard links: vfat and
// exFAT, and many FUSE and SMB mounts. A FUSE filesystem that does not
// implement link reports ENOSYS on kernels that pass its answer through.
bool lacksHardLinks(int code) noexcept
{
    switch (code) {
    case EPERM:
    case EOPNOTSUPP:
    case EXDEV:
    case ENOSYS:
        return true;
    default:
        return code == ENOTSUP;
    }
}

bool writeAll(int fd, std::span<const std::uint8_t> bytes) noexcept
{
    std::size_t offset = 0;
    while (offset < bytes.size()) {
        const ssize_t n = ::write(fd, bytes.data() + offset, bytes.size() - offset);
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

bool fsyncFile(int fd) noexcept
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

// The sibling name stays in the destination's directory, so the link never
// crosses a filesystem boundary. The random suffix keeps concurrent exports apart.
// The short form leaves the destination's own name out, for names so long that
// nothing can be added to them.
std::string temporaryName(std::string_view path, bool shortForm)
{
    static constexpr char kAlphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    constexpr std::size_t kAlphabetLen = sizeof(kAlphabet) - 1;
    const auto rnd = muzaiten::native::randomBytes(8);
    std::string suffix;
    suffix.reserve(8);
    for (const std::uint8_t b : rnd) {
        suffix.push_back(kAlphabet[b % kAlphabetLen]);
    }
    std::string out(shortForm ? path.substr(0, path.rfind('/') + 1) : path);
    out.push_back('.');
    out.append(suffix);
    out.append(".tmp");
    return out;
}

// Writes a complete, synced sibling of path. Only a colliding name is retried,
// so a failure never touches the destination.
bool writeTemporary(std::string_view path, std::span<const std::uint8_t> bytes,
    std::optional<mode_t> explicitMode, std::string *temporary)
{
    bool shortForm = false;
    for (int attempt = 0; attempt < 16; ++attempt) {
        const std::string candidate = temporaryName(path, shortForm);
        const int fd = ::open(candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
        if (fd < 0) {
            if (errno == ENAMETOOLONG && !shortForm) {
                shortForm = true;
                continue;
            }
            if (errno == EEXIST || occupied(candidate)) {
                continue;
            }
            return false;
        }
        bool ok = true;
        if (explicitMode.has_value()) {
            ok = (::fchmod(fd, *explicitMode) == 0);
        }
        if (ok) {
            ok = writeAll(fd, bytes) && fsyncFile(fd);
        }
        if (::close(fd) != 0) {
            ok = false;
        }
        if (!ok) {
            (void)::unlink(candidate.c_str());
            return false;
        }
        *temporary = candidate;
        return true;
    }
    return false;
}

// The destination's sync goes through a seam so tests can fail it at the
// publication boundary. Production always calls fsync(2).
int syncDestination(int fd)
{
    return fallbackSync ? fallbackSync(fd) : ::fsync(fd);
}

bool syncParentDirectory(std::string_view path)
{
    std::error_code ec;
    std::filesystem::path absPath = std::filesystem::absolute(std::filesystem::path(path), ec);
    const std::filesystem::path parent = ec ? std::filesystem::path(path).parent_path() : absPath.parent_path();
    return muzaiten::native::fsyncDir(parent).has_value();
}

// Fallback for filesystems without hard links. O_EXCL creation never replaces
// an existing entry, but the destination is visible while it is written. A
// failure after creation leaves the entry in place: by then another process may
// own the name, and unlinking it could remove that process's file.
Outcome createExclusive(const std::string &path, std::span<const std::uint8_t> bytes)
{
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd < 0) {
        return (errno == EEXIST || occupied(path)) ? Outcome::Exists : Outcome::Failed;
    }
    const bool synced = writeAll(fd, bytes) && syncDestination(fd) == 0;
    const bool closed = ::close(fd) == 0;
    if (!synced || !closed) {
        return Outcome::Failed;
    }
    return syncParentDirectory(path) ? Outcome::Published : Outcome::Failed;
}

Outcome publishExclusively(const std::string &path, std::span<const std::uint8_t> bytes)
{
    std::string temporary;
    if (!writeTemporary(path, bytes, std::nullopt, &temporary)) {
        return Outcome::Failed;
    }
    if (beforePublishHook) {
        beforePublishHook();
    }
    Outcome outcome = Outcome::Failed;
    if (linkFunction(temporary.c_str(), path.c_str()) == 0) {
        outcome = syncParentDirectory(path) ? Outcome::Published : Outcome::Failed;
    } else if (errno == EEXIST) {
        outcome = Outcome::Exists;
    } else if (lacksHardLinks(errno)) {
        outcome = createExclusive(path, bytes);
    }
    (void)::unlink(temporary.c_str());
    return outcome;
}

Outcome replaceAtomically(const std::string &path, std::span<const std::uint8_t> bytes)
{
    std::optional<mode_t> preservedMode;
    struct stat existing{};
    if (::stat(path.c_str(), &existing) == 0 && S_ISREG(existing.st_mode)) {
        preservedMode = existing.st_mode & 07777;
    }

    std::string temporary;
    if (!writeTemporary(path, bytes, preservedMode, &temporary)) {
        return Outcome::Failed;
    }
    if (beforePublishHook) {
        beforePublishHook();
    }
    if (::rename(temporary.c_str(), path.c_str()) != 0) {
        (void)::unlink(temporary.c_str());
        return Outcome::Failed;
    }
    return syncParentDirectory(path) ? Outcome::Published : Outcome::Failed;
}

} // namespace

Outcome publish(std::string_view path, std::span<const std::uint8_t> bytes, bool replace)
{
    if (path.empty()) {
        return Outcome::Failed;
    }
    const std::string nativePath(path);
    return replace ? replaceAtomically(nativePath, bytes) : publishExclusively(nativePath, bytes);
}

void setBeforePublishHookForTesting(std::function<void()> hook)
{
    beforePublishHook = std::move(hook);
}

void setLinkFunctionForTesting(int (*replacement)(const char *, const char *))
{
    linkFunction = replacement ? replacement : ::link;
}

void setFallbackSyncForTesting(std::function<int(int)> syncFunction)
{
    fallbackSync = std::move(syncFunction);
}

} // namespace FilePublish
