#include "domain/GenerationLease.h"

#include "domain/CoreSql.h"

#include <cerrno>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace muzaiten::domain::detail {
namespace {

struct LocalUse {
    std::size_t readers = 0;
    bool owner = false;
    bool primed = false;
};

std::mutex usesMutex;
std::map<std::filesystem::path, LocalUse> uses;

void eraseIdle(const std::filesystem::path &directory, const LocalUse &use)
{
    if (!use.owner && !use.readers) uses.erase(directory);
}

}

std::shared_ptr<GenerationLease> GenerationLease::acquire(const CorePath &path, bool initialize)
{
    checkedResult(path.recheck());
    auto lease = std::shared_ptr<GenerationLease>(new GenerationLease(path.file.parent_path()));
    {
        const std::scoped_lock lock(usesMutex);
        auto &use = uses[lease->directory];
        if (use.owner || use.readers)
            fail(CoreErrorCode::Busy, "Generation already has a local owner or pinned snapshot");
        use.owner = true;
        lease->registered = true;
    }

    const auto parent = lease->directory.parent_path();
    if (initialize) {
        createPrivateDirectories(parent);
    } else {
        struct stat generation {};
        if (::lstat(lease->directory.c_str(), &generation) != 0)
            fail(errno == ENOENT ? CoreErrorCode::Unopened : CoreErrorCode::UnsafePath,
                "Cannot find the selected domain generation");
    }
    checkedResult(path.recheck());
    const auto lockFile = parent / (path.generation.text() + ".lock");
    lease->fd = ::open(lockFile.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
    if (lease->fd < 0)
        fail(errno == ELOOP ? CoreErrorCode::UnsafePath : CoreErrorCode::Storage,
            "Cannot open generation lease file");

    struct stat info {};
    if (::fstat(lease->fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid()
        || (info.st_mode & 0077) || info.st_nlink != 1)
        fail(CoreErrorCode::UnsafePath, "Unsafe generation lease file");
    int status;
    do {
        status = ::flock(lease->fd, LOCK_EX | LOCK_NB);
    } while (status != 0 && errno == EINTR);
    if (status != 0)
        fail(errno == EWOULDBLOCK ? CoreErrorCode::Busy : CoreErrorCode::Storage,
            "Cannot acquire exclusive generation lease");

    struct stat named {};
    if (::lstat(lockFile.c_str(), &named) != 0 || named.st_dev != info.st_dev || named.st_ino != info.st_ino)
        fail(CoreErrorCode::UnsafePath, "Generation lease file was replaced");
    return lease;
}

bool GenerationLease::isLocked(const CorePath &path)
{
    const auto directory = path.file.parent_path();
    {
        const std::scoped_lock lock(usesMutex);
        if (const auto it = uses.find(directory); it != uses.end() && it->second.owner)
            return true;
    }
    const auto lockFile = directory.parent_path() / (path.generation.text() + ".lock");
    const int fd = ::open(lockFile.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    int status;
    do {
        status = ::flock(fd, LOCK_SH | LOCK_NB);
    } while (status != 0 && errno == EINTR);
    const bool locked = (status != 0 && errno == EWOULDBLOCK);
    if (status == 0) ::flock(fd, LOCK_UN);
    ::close(fd);
    return locked;
}

GenerationLease::~GenerationLease()
{
    if (fd >= 0) ::close(fd);
    if (!registered) return;
    const std::scoped_lock lock(usesMutex);
    auto &use = uses.at(directory);
    use.owner = false;
    use.primed = false;
    eraseIdle(directory, use);
}

bool GenerationLease::covers(const CorePath &path) const
{
    return directory == path.file.parent_path();
}

void GenerationLease::publishReaders()
{
    const std::scoped_lock lock(usesMutex);
    uses.at(directory).primed = true;
}

LocalSnapshot::LocalSnapshot(const CorePath &path) : directory(path.file.parent_path())
{
    const std::scoped_lock lock(usesMutex);
    auto &use = uses[directory];
    if (use.owner && !use.primed)
        fail(CoreErrorCode::Busy, "Generation writers are still starting");
    ++use.readers;
}

LocalSnapshot::~LocalSnapshot()
{
    const std::scoped_lock lock(usesMutex);
    auto &use = uses.at(directory);
    --use.readers;
    eraseIdle(directory, use);
}

}
