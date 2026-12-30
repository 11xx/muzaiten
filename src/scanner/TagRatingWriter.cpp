#include "scanner/TagRatingWriter.h"

#include "core/MediaRef.h"
#include "scanner/TagRating.h"
#include "scanner/TagReader.h"

#include <taglib/fileref.h>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace {

bool copyDescriptor(int srcFd, int dstFd)
{
    std::array<char, 65536> buf{};
    for (;;) {
        const ssize_t n = ::read(srcFd, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return true;
        std::size_t off = 0;
        while (off < static_cast<std::size_t>(n)) {
            const ssize_t w = ::write(dstFd, buf.data() + off, static_cast<std::size_t>(n) - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (w == 0) return false;
            off += static_cast<std::size_t>(w);
        }
    }
}

std::optional<std::string> attributeNames(int fd)
{
    const ssize_t size = ::flistxattr(fd, nullptr, 0);
    if (size < 0) return errno == ENOTSUP ? std::optional<std::string>(std::in_place) : std::nullopt;
    std::string names(static_cast<std::size_t>(size), '\0');
    if (::flistxattr(fd, names.data(), names.size()) != size) return {};
    return names;
}

std::optional<std::string> attribute(int fd, const char *name)
{
    const ssize_t size = ::fgetxattr(fd, name, nullptr, 0);
    if (size < 0) return {};
    std::string value(static_cast<std::size_t>(size), '\0');
    if (::fgetxattr(fd, name, value.data(), value.size()) != size) return {};
    return value;
}

// Gives the staged copy the owner, permissions, access list and extended
// attributes of the song, so that replacing the song loses none of them.
bool copyAttributes(int srcFd, int dstFd, const struct stat &source)
{
    struct stat staged {};
    if (::fstat(dstFd, &staged) != 0) return false;
    if ((staged.st_uid != source.st_uid || staged.st_gid != source.st_gid)
        && ::fchown(dstFd, source.st_uid, source.st_gid) != 0) return false;
    if (::fchmod(dstFd, source.st_mode & 0777) != 0) return false;
    const auto names = attributeNames(srcFd);
    if (!names) return false;
    for (std::size_t start = 0; start < names->size();) {
        const char *name = names->c_str() + start;
        start += std::string_view(name).size() + 1;
        const auto value = attribute(srcFd, name);
        if (!value) return false;
        // A security label is often inherited and then cannot be set again.
        if (attribute(dstFd, name) == value) continue;
        if (::fsetxattr(dstFd, name, value->data(), value->size(), 0) != 0) return false;
    }
    return true;
}

bool fsyncFile(const std::string &path)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    int rc = 0;
    do {
        rc = ::fsync(fd);
    } while (rc != 0 && errno == EINTR);
    ::close(fd);
    return rc == 0;
}

bool fsyncParentDir(const std::string &dirPath)
{
    const int fd = ::open(dirPath.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    int rc = 0;
    do {
        rc = ::fsync(fd);
    } while (rc != 0 && errno == EINTR);
    const int saved = errno;
    ::close(fd);
    return rc == 0 || saved == EINVAL || saved == EROFS;
}

} // namespace

TagRatingWriteResult TagRatingWriter::writeRating(const std::string &path, int rating0To100) const
{
    TagRatingWriteResult result;
    if (isExtensionMedia(path)) {
        result.error = "Extension media has no writable local tags";
        return result;
    }
    const int normalized = Rating::normalized0To100(rating0To100);
    if (!Rating::isValidStoredValue(normalized) || normalized < 0) {
        result.error = "Invalid rating";
        return result;
    }

    const int srcFd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (srcFd < 0) {
        result.error = "Could not open file for rating write";
        return result;
    }
    struct stat srcStat {};
    if (::fstat(srcFd, &srcStat) != 0 || !S_ISREG(srcStat.st_mode) || srcStat.st_nlink != 1) {
        ::close(srcFd);
        result.error = "Rating write requires a regular non-hardlinked file";
        return result;
    }

    const std::filesystem::path rawFsPath(path);
    std::error_code absEc;
    const std::filesystem::path absFsPath = std::filesystem::absolute(rawFsPath, absEc);
    const std::string dirPath = (absEc ? rawFsPath : absFsPath).parent_path().string();
    const std::string fileName = rawFsPath.filename().string();
    const std::size_t dot = fileName.rfind('.');
    const std::string extStr = (dot != std::string::npos) ? fileName.substr(dot) : std::string{};
    std::string tmpPattern = dirPath + "/.muzaiten-tag-XXXXXX" + extStr;

    const int tmpFd = ::mkostemps(tmpPattern.data(), static_cast<int>(extStr.size()), O_CLOEXEC);
    if (tmpFd < 0) {
        ::close(srcFd);
        result.error = "Could not stage temporary file for rating write";
        return result;
    }

    const bool copied = copyDescriptor(srcFd, tmpFd);
    const bool preserved = copied && copyAttributes(srcFd, tmpFd, srcStat);
    ::close(srcFd);
    const bool closedTmp = (::close(tmpFd) == 0);
    if (copied && !preserved) {
        ::unlink(tmpPattern.c_str());
        result.error = "The file's owner or attributes cannot be preserved";
        return result;
    }
    if (!copied || !closedTmp) {
        ::unlink(tmpPattern.c_str());
        result.error = "Could not stage audio file copy";
        return result;
    }

    bool saved = false;
    {
        TagLib::FileRef file(tmpPattern.c_str(), false);
        if (file.isNull() || file.file() == nullptr) {
            ::unlink(tmpPattern.c_str());
            result.error = "TagLib could not open file";
            return result;
        }
        TagLib::PropertyMap properties = file.file()->properties();
        setMusicBeeRating(properties, normalized);
        file.file()->setProperties(properties);
        saved = file.file()->save();
    }
    if (!saved || !fsyncFile(tmpPattern)) {
        ::unlink(tmpPattern.c_str());
        result.error = "TagLib could not save file";
        return result;
    }

    struct stat currentStat {};
    if (::lstat(path.c_str(), &currentStat) != 0
        || currentStat.st_dev != srcStat.st_dev
        || currentStat.st_ino != srcStat.st_ino
        || currentStat.st_size != srcStat.st_size
        || currentStat.st_mtim.tv_sec != srcStat.st_mtim.tv_sec
        || currentStat.st_mtim.tv_nsec != srcStat.st_mtim.tv_nsec) {
        ::unlink(tmpPattern.c_str());
        result.error = "File changed during rating write";
        return result;
    }

    if (::rename(tmpPattern.c_str(), path.c_str()) != 0) {
        ::unlink(tmpPattern.c_str());
        result.error = "Could not atomically replace audio file";
        return result;
    }
    fsyncParentDir(dirPath);

    const Track reread = TagReader().read(path);
    if (reread.rating0To100 != normalized) {
        result.error = "Written rating was not present after re-read";
        return result;
    }

    result.ok = true;
    return result;
}
