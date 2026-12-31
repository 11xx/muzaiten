#include "scanner/TagRatingWriter.h"

#include "core/MediaRef.h"
#include "native/ScopeGuard.h"
#include "native/Utf8.h"
#include "scanner/FileRatingContainer.h"
#include "scanner/FileRatingMirror.h"
#include "scanner/TagRating.h"
#include "scanner/TagReader.h"

#include <taglib/aifffile.h>
#include <taglib/fileref.h>
#include <taglib/id3v2header.h>
#include <taglib/id3v2tag.h>
#include <taglib/mpegfile.h>
#include <taglib/wavfile.h>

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

bool writeAll(int fd, std::string_view bytes)
{
    while (!bytes.empty()) {
        const ssize_t written = ::write(fd, bytes.data(), bytes.size());
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        bytes.remove_prefix(static_cast<std::size_t>(written));
    }
    return true;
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

// Whether the staged copy has exactly the owner, permissions, access list and
// extended attributes of the song.
bool sameAttributes(int srcFd, int dstFd, const struct stat &source)
{
    struct stat staged {};
    if (::fstat(dstFd, &staged) != 0 || staged.st_uid != source.st_uid || staged.st_gid != source.st_gid
        || staged.st_mode != source.st_mode) return false;
    const auto wanted = attributeNames(srcFd);
    const auto found = attributeNames(dstFd);
    if (!wanted || !found) return false;
    const auto contained = [](const std::string &names, int fd, int otherFd) {
        for (std::size_t start = 0; start < names.size();) {
            const char *name = names.c_str() + start;
            start += std::string_view(name).size() + 1;
            const auto value = attribute(fd, name);
            if (!value || attribute(otherFd, name) != value) return false;
        }
        return true;
    };
    return contained(*wanted, srcFd, dstFd) && contained(*found, dstFd, srcFd);
}

// Gives the staged copy the owner, permissions, access list and extended
// attributes of the song, so that replacing the song loses none of them.
bool copyAttributes(int srcFd, int dstFd, const struct stat &source)
{
    struct stat staged {};
    if (::fstat(dstFd, &staged) != 0) return false;
    const auto names = attributeNames(srcFd);
    const auto inherited = attributeNames(dstFd);
    if (!names || !inherited) return false;
    // A folder can give new files an access list that the song does not have.
    // It goes before the permissions, which would put it into effect.
    for (std::size_t start = 0; start < inherited->size();) {
        const char *name = inherited->c_str() + start;
        start += std::string_view(name).size() + 1;
        if (!attribute(srcFd, name) && ::fremovexattr(dstFd, name) != 0 && errno != ENODATA) return false;
    }
    if ((staged.st_uid != source.st_uid || staged.st_gid != source.st_gid)
        && ::fchown(dstFd, source.st_uid, source.st_gid) != 0) return false;
    if (::fchmod(dstFd, source.st_mode & 07777) != 0) return false;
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

enum class DirectWrite { Unavailable, Unchanged, Written };

// FLAC, MP3 and Opus files are copied with only their rating fields replaced.
// TagLib renders every tag again, so it is left for the other layouts.
DirectWrite writeRatingFields(int srcFd, int dstFd, std::string_view extension, int rating)
{
    using namespace muzaiten::scanner;
    detail::RawFdReader reader(srcFd);
    const auto current = detail::readRatingContainer(reader, extension, true);
    if (!current) return DirectWrite::Unavailable;
    const auto intended = projectFileRating(current->fields, SetFileRating{rating});
    if (!intended) return DirectWrite::Unavailable;
    if (*intended == current->fields) return DirectWrite::Unchanged;
    if (!reader.seek(0)) return DirectWrite::Unavailable;
    const auto edited = detail::readRatingContainer(reader, extension, true, &*intended);
    detail::Sha256Stream whole, tail;
    if (edited && writeAll(dstFd, edited->replacement)
        && detail::streamRatingTail(reader, *edited, whole, tail, dstFd))
        return DirectWrite::Written;
    return DirectWrite::Unavailable;
}

TagLib::ID3v2::Version renderedVersion(const TagLib::ID3v2::Tag *tag, bool onDisk)
{
    return onDisk && tag && tag->header()->majorVersion() < 4 ? TagLib::ID3v2::v3 : TagLib::ID3v2::v4;
}

// The plain save() renders ID3v2.4 and copies MPEG tags into a new ID3v1 tag.
bool saveTags(TagLib::File &file)
{
    if (auto *mpeg = dynamic_cast<TagLib::MPEG::File *>(&file))
        return mpeg->save(TagLib::MPEG::File::ID3v2, TagLib::File::StripNone,
            renderedVersion(mpeg->ID3v2Tag(), mpeg->hasID3v2Tag()), TagLib::File::DoNotDuplicate);
    if (auto *wav = dynamic_cast<TagLib::RIFF::WAV::File *>(&file))
        return wav->save(TagLib::RIFF::WAV::File::AllTags, TagLib::File::StripOthers,
            renderedVersion(wav->ID3v2Tag(), wav->hasID3v2Tag()));
    if (auto *aiff = dynamic_cast<TagLib::RIFF::AIFF::File *>(&file))
        return aiff->save(renderedVersion(aiff->tag(), aiff->hasID3v2Tag()));
    return file.save();
}

bool fsyncFile(int fd)
{
    int rc = 0;
    do {
        rc = ::fsync(fd);
    } while (rc != 0 && errno == EINTR);
    return rc == 0;
}

// Whether the name still leads to the song as it was opened. An editor can keep
// the length and the modification time, but every edit moves the change time.
bool sameFile(const std::string &path, const struct stat &source)
{
    struct stat current {};
    return ::lstat(path.c_str(), &current) == 0
        && current.st_dev == source.st_dev
        && current.st_ino == source.st_ino
        && current.st_size == source.st_size
        && current.st_mtim.tv_sec == source.st_mtim.tv_sec
        && current.st_mtim.tv_nsec == source.st_mtim.tv_nsec
        && current.st_ctim.tv_sec == source.st_ctim.tv_sec
        && current.st_ctim.tv_nsec == source.st_ctim.tv_nsec
        && current.st_uid == source.st_uid
        && current.st_gid == source.st_gid
        && current.st_mode == source.st_mode;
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
    const auto closeSource = muzaiten::native::makeScopeGuard([srcFd] { ::close(srcFd); });
    struct stat srcStat {};
    if (::fstat(srcFd, &srcStat) != 0 || !S_ISREG(srcStat.st_mode) || srcStat.st_nlink != 1) {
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
    std::string tmpPattern = dirPath + "/" + std::string(kTagRatingCopyPrefix) + "XXXXXX" + extStr;

    const int tmpFd = ::mkostemps(tmpPattern.data(), static_cast<int>(extStr.size()), O_CLOEXEC);
    if (tmpFd < 0) {
        result.error = "Could not stage temporary file for rating write";
        return result;
    }

    const std::string suffix = muzaiten::native::toLowerAscii(
        extStr.empty() ? std::string_view{} : std::string_view(extStr).substr(1));
    const DirectWrite direct = writeRatingFields(srcFd, tmpFd, suffix, normalized);
    const bool copied = direct != DirectWrite::Unavailable
        || (::ftruncate(tmpFd, 0) == 0 && ::lseek(tmpFd, 0, SEEK_SET) == 0 && copyDescriptor(srcFd, tmpFd));
    const bool preserved = direct == DirectWrite::Unchanged || (copied && copyAttributes(srcFd, tmpFd, srcStat));
    const bool closedTmp = (::close(tmpFd) == 0);
    if (direct == DirectWrite::Unchanged) {
        ::unlink(tmpPattern.c_str());
        // The name can lead to another file since the rating was read.
        if (!sameFile(path, srcStat)) result.error = "File changed during rating write";
        else if (TagReader().read(path).rating0To100 != normalized) result.error = "Written rating was not present after re-read";
        else result.ok = true;
        return result;
    }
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

    bool saved = direct == DirectWrite::Written;
    if (!saved) {
        TagLib::FileRef file(tmpPattern.c_str(), false);
        if (file.isNull() || file.file() == nullptr) {
            ::unlink(tmpPattern.c_str());
            result.error = "TagLib could not open file";
            return result;
        }
        TagLib::PropertyMap properties = file.file()->properties();
        setMusicBeeRating(properties, normalized);
        if (file.file()->setProperties(properties).contains("RATING")) {
            ::unlink(tmpPattern.c_str());
            result.error = "This file type cannot hold a rating";
            return result;
        }
        saved = saveTags(*file.file());
    }
    const int stagedFd = saved ? ::open(tmpPattern.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW) : -1;
    saved = stagedFd >= 0 && fsyncFile(stagedFd);
    const bool matches = saved && sameAttributes(srcFd, stagedFd, srcStat);
    if (stagedFd >= 0) ::close(stagedFd);
    if (!matches) {
        ::unlink(tmpPattern.c_str());
        result.error = saved ? "The file's owner or attributes cannot be preserved" : "TagLib could not save file";
        return result;
    }

    if (!sameFile(path, srcStat)) {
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
