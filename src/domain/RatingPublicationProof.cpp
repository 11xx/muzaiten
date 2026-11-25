#include "domain/RatingPublicationProof.h"

#include "core/AudioExtensions.h"
#include "core/ScanReadWitness.h"

#include <QDataStream>
#include <QIODevice>

#include <taglib/audioproperties.h>
#include <taglib/fileref.h>
#include <taglib/tfilestream.h>

#include <algorithm>
#include <cerrno>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>

namespace muzaiten::domain {
namespace {

constexpr quint32 nestedMountExtensionMagic = 0x4d4e5431u;
constexpr std::size_t maxNestedMounts = 32;

class ScopedFd {
public:
    explicit ScopedFd(int descriptor = -1) : fd(descriptor) {}
    ~ScopedFd() { if (fd >= 0) close(fd); }
    ScopedFd(ScopedFd &&other) noexcept : fd(std::exchange(other.fd, -1)) {}
    ScopedFd &operator=(ScopedFd &&other) noexcept
    {
        if (this != &other) {
            if (fd >= 0) close(fd);
            fd = std::exchange(other.fd, -1);
        }
        return *this;
    }
    ScopedFd(const ScopedFd &) = delete;
    ScopedFd &operator=(const ScopedFd &) = delete;
    explicit operator bool() const { return fd >= 0; }
    operator int() const { return fd; }

private:
    int fd;
};

bool validRelativeMountPath(const QByteArray &rel)
{
    if (rel.isEmpty() || rel.startsWith('/') || rel.endsWith('/') || rel.contains('\0'))
        return false;
    std::string_view view(rel.constData(), static_cast<std::size_t>(rel.size()));
    while (!view.empty()) {
        const auto slash = view.find('/');
        const auto part = view.substr(0, slash);
        if (part.empty() || part == "." || part == "..")
            return false;
        if (slash == std::string_view::npos)
            break;
        view.remove_prefix(slash + 1);
    }
    return true;
}

int openAnchoredFolder(const std::string &path)
{
    const open_how how{.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC,
        .mode = 0, .resolve = RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS};
    return static_cast<int>(syscall(SYS_openat2, AT_FDCWD, path.c_str(), &how, sizeof(how)));
}

std::pair<std::string, std::string> splitLocator(const std::string &path)
{
    const auto slash = path.rfind('/');
    if (slash == std::string::npos) return {};
    return {path.substr(0, std::max<std::size_t>(1, slash)), path.substr(slash + 1)};
}

void writeWitness(QDataStream &stream, const ScanReadWitness &value)
{
    stream << qint64(value.signature.size) << qint64(value.signature.mtimeSeconds)
        << qint32(value.signature.mtimeNanoseconds.value_or(-1)) << quint64(value.device) << quint64(value.inode)
        << qint64(value.ctimeSeconds) << qint32(value.ctimeNanoseconds);
}

ScanReadWitness readWitness(QDataStream &stream)
{
    qint64 size = 0, modified = 0, changed = 0;
    qint32 mtimeNS = -1, ctimeNS = -1;
    quint64 device = 0, inode = 0;
    stream >> size >> modified >> mtimeNS >> device >> inode >> changed >> ctimeNS;
    return {{size, modified, mtimeNS}, device, inode, changed, ctimeNS};
}

void writeFields(QDataStream &stream, const FileRatingFields &fields)
{
    for (const auto *field : {&fields.rating, &fields.fmps}) {
        stream << field->has_value();
        if (*field) stream << **field;
    }
}

FileRatingFields readFields(QDataStream &stream)
{
    FileRatingFields fields;
    for (auto *field : {&fields.rating, &fields.fmps}) {
        bool present = false;
        stream >> present;
        if (present) stream >> field->emplace();
    }
    return fields;
}

}

bool RatingPublicationProof::validName(std::string_view name)
{
    return name.starts_with(".muzaiten-rating-edit_") && name.size() == 48
        && std::ranges::all_of(name.substr(22), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z'); });
}

QByteArray RatingPublicationProof::manifest() const
{
    QByteArray encoded;
    QDataStream stream(&encoded, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_6_0);
    stream << quint32(retired ? 2 : 1) << QByteArray::fromStdString(sourcePath) << QByteArray::fromStdString(sideName)
        << quint64(parentDevice) << quint64(parentInode) << quint64(sideInode);
    writeWitness(stream, before);
    writeWitness(stream, output);
    stream << beforeHash << outputHash << attributes << preservedHeader << preservedTail;
    writeFields(stream, previousFields);
    writeFields(stream, intendedFields);
    if (!nestedMounts.empty()) {
        stream << nestedMountExtensionMagic << quint32(nestedMounts.size());
        for (const auto &mount : nestedMounts) {
            stream << QByteArray::fromStdString(mount.relativePath)
                << quint64(mount.device) << quint64(mount.inode);
        }
    }
    return encoded;
}

std::expected<RatingPublicationProof, QString> RatingPublicationProof::restore(const QByteArray &manifest)
{
    if (manifest.size() > 8192) return std::unexpected(QStringLiteral("Invalid rating journal"));
    RatingPublicationProof pending;
    QDataStream stream(manifest);
    stream.setVersion(QDataStream::Qt_6_0);
    quint32 version = 0;
    quint64 device = 0, parent = 0, side = 0;
    QByteArray path, name;
    stream >> version >> path >> name >> device >> parent >> side;
    pending.before = readWitness(stream);
    pending.output = readWitness(stream);
    stream >> pending.beforeHash >> pending.outputHash >> pending.attributes >> pending.preservedHeader >> pending.preservedTail;
    pending.previousFields = readFields(stream);
    pending.intendedFields = readFields(stream);
    if ((version != 1 && version != 2) || stream.status() != QDataStream::Ok
        || !path.startsWith('/') || path.contains('\0') || path.endsWith('/')
        || (!name.isEmpty() && !validName(name.toStdString())) || pending.beforeHash.size() != 32
        || pending.outputHash.size() != 32 || pending.attributes.size() != 32
        || pending.preservedHeader.size() != 32 || pending.preservedTail.size() != 32)
        return std::unexpected(QStringLiteral("Invalid rating journal"));
    if (!stream.atEnd()) {
        quint32 magic = 0, count = 0;
        stream >> magic >> count;
        if (stream.status() != QDataStream::Ok || magic != nestedMountExtensionMagic
            || count == 0 || count > maxNestedMounts)
            return std::unexpected(QStringLiteral("Invalid rating journal"));
        pending.nestedMounts.reserve(count);
        for (quint32 i = 0; i < count; ++i) {
            QByteArray rel;
            quint64 mntDevice = 0, mntInode = 0;
            stream >> rel >> mntDevice >> mntInode;
            if (stream.status() != QDataStream::Ok || !validRelativeMountPath(rel)
                || mntDevice == 0 || mntInode == 0)
                return std::unexpected(QStringLiteral("Invalid rating journal"));
            std::string relStr = rel.toStdString();
            if (!pending.nestedMounts.empty()) {
                const auto &prev = pending.nestedMounts.back().relativePath;
                if (relStr.size() <= prev.size() + 1
                    || !relStr.starts_with(prev)
                    || relStr[prev.size()] != '/')
                    return std::unexpected(QStringLiteral("Invalid rating journal"));
            }
            pending.nestedMounts.push_back({std::move(relStr), mntDevice, mntInode});
        }
        if (stream.status() != QDataStream::Ok || !stream.atEnd())
            return std::unexpected(QStringLiteral("Invalid rating journal"));
    }
    pending.retired = version == 2;
    pending.sourcePath = path.toStdString();
    pending.sideName = name.toStdString();
    pending.parentDevice = device;
    pending.parentInode = parent;
    pending.sideInode = side;
    return pending;
}

std::string RatingPublicationProof::originalBackupPath() const
{
    if (sideName.empty()) return {};
    const auto [folder, name] = splitLocator(sourcePath);
    if (folder.empty()) return {};
    return (folder == "/" ? "/" : folder + "/") + sideName + "/original";
}

std::string RatingPublicationProof::preservedOriginalPath() const
{
    if (sideName.empty()) return {};
    const auto [folder, name] = splitLocator(sourcePath);
    if (folder.empty()) return {};
    const ScopedFd parent(openAnchoredFolder(folder));
    struct stat parentInfo {}, sideInfo {}, originalInfo {};
    if (!parent || fstat(parent, &parentInfo) != 0
        || parentInfo.st_dev != parentDevice || parentInfo.st_ino != parentInode)
        return {};
    const ScopedFd side(openat(parent, sideName.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (!side || fstat(side, &sideInfo) != 0 || !S_ISDIR(sideInfo.st_mode)
        || sideInfo.st_dev != parentDevice || sideInfo.st_ino != sideInode
        || sideInfo.st_uid != geteuid() || (sideInfo.st_mode & 0777) != 0700)
        return {};
    if (fstatat(side, "original", &originalInfo, AT_SYMLINK_NOFOLLOW) != 0
        || !S_ISREG(originalInfo.st_mode) || originalInfo.st_dev != parentDevice)
        return {};
    return originalBackupPath();
}

bool RatingPublicationProof::verifyAnchoredWitness(const ScanReadWitness &expected) const
{
    const auto [folder, name] = splitLocator(sourcePath);
    if (folder.empty() || name.empty()) return false;
    const ScopedFd parent(openAnchoredFolder(folder));
    struct stat beforeParent {}, afterParent {}, fileInfo {};
    if (!parent || fstat(parent, &beforeParent) != 0
        || beforeParent.st_dev != parentDevice || beforeParent.st_ino != parentInode)
        return false;
    if (fstatat(parent, name.c_str(), &fileInfo, AT_SYMLINK_NOFOLLOW) != 0
        || scanReadWitness(fileInfo) != expected)
        return false;
    const ScopedFd fresh(openAnchoredFolder(folder));
    return fresh && fstat(fresh, &afterParent) == 0
        && afterParent.st_dev == parentDevice && afterParent.st_ino == parentInode;
}

namespace {

int openRelative(int rootFd, const std::string &relPath, std::uint64_t flags)
{
    const open_how how{.flags = flags,
        .mode = 0, .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_MAGICLINKS};
    return static_cast<int>(syscall(SYS_openat2, rootFd, relPath.c_str(), &how, sizeof(how)));
}

std::string relativePathUnderRoot(std::string_view rootPath, std::string_view filePath)
{
    while (rootPath.size() > 1 && rootPath.back() == '/')
        rootPath.remove_suffix(1);
    if (rootPath == "/") {
        if (filePath.size() > 1 && filePath.front() == '/')
            return std::string(filePath.substr(1));
        return {};
    }
    if (filePath.size() > rootPath.size() + 1
        && filePath.starts_with(rootPath)
        && filePath[rootPath.size()] == '/') {
        return std::string(filePath.substr(rootPath.size() + 1));
    }
    return {};
}

bool hasAnchoredTargetOrParent(int rootFd, std::string_view rootPath, std::string_view sourcePath,
    std::uint64_t expectedParentDevice, std::uint64_t expectedParentInode)
{
    const std::string relPath = relativePathUnderRoot(rootPath, sourcePath);
    if (relPath.empty()) return false;

    {
        const ScopedFd targetFd(openRelative(rootFd, relPath, O_PATH | O_CLOEXEC));
        struct stat targetStat {};
        if (targetFd && fstat(targetFd, &targetStat) == 0 && S_ISREG(targetStat.st_mode))
            return true;
    }

    const auto slash = relPath.rfind('/');
    if (slash != std::string::npos && slash > 0
        && expectedParentDevice != 0 && expectedParentInode != 0) {
        const std::string relParent = relPath.substr(0, slash);
        const ScopedFd parentFd(openRelative(rootFd, relParent, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        struct stat parentStat {};
        if (parentFd && fstat(parentFd, &parentStat) == 0 && S_ISDIR(parentStat.st_mode)
            && parentStat.st_dev == expectedParentDevice
            && parentStat.st_ino == expectedParentInode)
            return true;
    }
    return false;
}

struct DirMountInfo {
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
    std::uint64_t mountId = 0;
    std::uint32_t mountIdMask = 0;
};

std::optional<DirMountInfo> statDirMount(int dirFd)
{
    struct stat st {};
    if (fstat(dirFd, &st) != 0 || !S_ISDIR(st.st_mode))
        return {};
    DirMountInfo info;
    info.device = static_cast<std::uint64_t>(st.st_dev);
    info.inode = static_cast<std::uint64_t>(st.st_ino);

    struct statx stx {};
    unsigned int mask = STATX_BASIC_STATS;
#ifdef STATX_MNT_ID_UNIQUE
    mask |= STATX_MNT_ID_UNIQUE;
#endif
#ifdef STATX_MNT_ID
    mask |= STATX_MNT_ID;
#endif
    int rc = statx(dirFd, "", AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW, mask, &stx);
#ifdef STATX_MNT_ID_UNIQUE
    if (rc != 0 && errno == EINVAL) {
        unsigned int fallback = STATX_BASIC_STATS;
#ifdef STATX_MNT_ID
        fallback |= STATX_MNT_ID;
#endif
        rc = statx(dirFd, "", AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW, fallback, &stx);
    }
#endif
    if (rc == 0) {
#ifdef STATX_MNT_ID_UNIQUE
        if (stx.stx_mask & STATX_MNT_ID_UNIQUE) {
            info.mountId = static_cast<std::uint64_t>(stx.stx_mnt_id);
            info.mountIdMask = STATX_MNT_ID_UNIQUE;
        } else
#endif
#ifdef STATX_MNT_ID
        if (stx.stx_mask & STATX_MNT_ID) {
            info.mountId = static_cast<std::uint64_t>(stx.stx_mnt_id);
            info.mountIdMask = STATX_MNT_ID;
        }
#endif
    }
    return info;
}

bool isReadableAudioFile(int dirFd, const char *name)
{
    const ScopedFd fd(openat(dirFd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (!fd) return false;
    struct stat st {};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0)
        return false;

    class NamedStream final : public TagLib::FileStream {
    public:
        NamedStream(const QByteArray &descriptorPath, const QByteArray &fileName)
            : TagLib::FileStream(descriptorPath.constData(), true), nativeName(fileName) {}
        TagLib::FileName name() const override { return nativeName.constData(); }

    private:
        const QByteArray &nativeName;
    };

    const QByteArray descriptorPath = QByteArrayLiteral("/proc/self/fd/") + QByteArray::number(int(fd));
    const QByteArray nativeName(name);
    NamedStream stream(descriptorPath, nativeName);
    if (!stream.isOpen()) return false;
    TagLib::FileRef file(&stream, /*readAudioProperties=*/true);
    if (file.isNull()) return false;
    const TagLib::AudioProperties *audio = file.audioProperties();
    return audio != nullptr && audio->sampleRate() > 0 && audio->channels() > 0;
}

bool rootContainsAudioFile(int rootFd)
{
    constexpr std::size_t maxDirs = 1024;
    constexpr std::size_t maxEntries = 16384;
    constexpr std::size_t maxDepth = 16;
    constexpr std::size_t maxAudioProbes = 64;

    struct PendingDir {
        std::string relPath;
        std::size_t depth;
    };
    std::deque<PendingDir> queue;
    queue.push_back({{}, 0});
    std::size_t visitedDirs = 0;
    std::size_t visitedEntries = 0;
    std::size_t probedAudio = 0;

    while (!queue.empty() && visitedDirs < maxDirs && visitedEntries < maxEntries) {
        const auto current = std::move(queue.front());
        queue.pop_front();
        ++visitedDirs;

        const int rawFd = current.relPath.empty()
            ? dup(rootFd)
            : openRelative(rootFd, current.relPath, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (rawFd < 0) continue;
        DIR *dir = fdopendir(rawFd);
        if (!dir) {
            close(rawFd);
            continue;
        }
        rewinddir(dir);
        const int dirFd = dirfd(dir);
        while (visitedEntries < maxEntries) {
            errno = 0;
            const dirent *entry = readdir(dir);
            if (!entry) break;
            const std::string_view name(entry->d_name);
            if (name == "." || name == "..") continue;
            ++visitedEntries;

            unsigned char type = entry->d_type;
            struct stat st {};
            bool hasStat = false;
            if (type == DT_UNKNOWN) {
                if (fstatat(dirFd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
                    continue;
                hasStat = true;
                if (S_ISLNK(st.st_mode)) continue;
                type = S_ISDIR(st.st_mode) ? DT_DIR : (S_ISREG(st.st_mode) ? DT_REG : DT_LNK);
            }

            if (type == DT_REG) {
                if (!isSupportedAudioFilename(name)) continue;
                if (!hasStat && fstatat(dirFd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0)
                    continue;
                if (!S_ISREG(st.st_mode) || st.st_size <= 0)
                    continue;
                if (probedAudio >= maxAudioProbes)
                    continue;
                ++probedAudio;
                if (isReadableAudioFile(dirFd, entry->d_name)) {
                    closedir(dir);
                    return true;
                }
            } else if (type == DT_DIR && current.depth < maxDepth
                       && visitedDirs + queue.size() < maxDirs) {
                std::string childRel = current.relPath.empty()
                    ? std::string(name)
                    : current.relPath + "/" + std::string(name);
                queue.push_back({std::move(childRel), current.depth + 1});
            }
        }
        closedir(dir);
    }
    return false;
}

bool nestedParentVolumeReachable(int rootFd, std::uint64_t rootDevice,
    std::string_view relParent, std::uint64_t expectedParentDevice,
    std::span<const RatingPublicationProof::NestedMount> nestedMounts)
{
    for (const auto &boundary : nestedMounts) {
        if (boundary.relativePath.empty() || boundary.device == 0 || boundary.inode == 0)
            return false;
        if (relParent != boundary.relativePath
            && !(relParent.size() > boundary.relativePath.size()
                 && relParent.starts_with(boundary.relativePath)
                 && relParent[boundary.relativePath.size()] == '/'))
            return false;
        const ScopedFd mountFd(openRelative(rootFd, boundary.relativePath,
            O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        struct stat mountStat {};
        if (!mountFd || fstat(mountFd, &mountStat) != 0 || !S_ISDIR(mountStat.st_mode)
            || static_cast<std::uint64_t>(mountStat.st_dev) != boundary.device
            || static_cast<std::uint64_t>(mountStat.st_ino) != boundary.inode)
            return false;
    }
    if (expectedParentDevice == 0)
        return true;
    std::string_view prefix = relParent;
    while (!prefix.empty()) {
        const ScopedFd dirFd(openRelative(rootFd, std::string(prefix), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (dirFd) {
            struct stat st {};
            if (fstat(dirFd, &st) == 0 && S_ISDIR(st.st_mode))
                return static_cast<std::uint64_t>(st.st_dev) == expectedParentDevice;
            return false;
        }
        if (errno != ENOENT && errno != ENOTDIR)
            return false;
        const auto slash = prefix.rfind('/');
        if (slash == std::string_view::npos)
            break;
        prefix = prefix.substr(0, slash);
    }
    return rootDevice == expectedParentDevice;
}

}

std::optional<std::vector<RatingPublicationProof::NestedMount>> RatingPublicationProof::observeNestedMounts(
    std::string_view rootPath, std::string_view sourcePath,
    std::uint64_t expectedParentDevice, std::uint64_t expectedParentInode)
{
    if (rootPath.empty() || rootPath.front() != '/')
        return {};
    const std::string relPath = relativePathUnderRoot(rootPath, sourcePath);
    if (relPath.empty())
        return {};
    const auto slash = relPath.rfind('/');
    if (slash == std::string::npos || slash == 0)
        return std::vector<NestedMount>{};
    const std::string_view relParent(relPath.data(), slash);

    ScopedFd currentFd(openAnchoredFolder(std::string(rootPath)));
    if (!currentFd) return {};
    const auto rootInfo = statDirMount(currentFd);
    if (!rootInfo) return {};

    auto prev = *rootInfo;
    std::vector<NestedMount> boundaries;
    std::string relPrefix;
    std::string_view remaining = relParent;
    while (!remaining.empty()) {
        const auto nextSlash = remaining.find('/');
        const auto part = remaining.substr(0, nextSlash);
        if (part.empty() || part == "." || part == "..")
            return {};
        const std::string component(part);
        ScopedFd childFd(openat(currentFd, component.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        if (!childFd) return {};
        const auto child = statDirMount(childFd);
        if (!child) return {};

        if (!relPrefix.empty()) relPrefix.push_back('/');
        relPrefix.append(part);

        const bool deviceChanged = child->device != prev.device;
        const bool mountIdChanged = prev.mountIdMask != 0 && prev.mountIdMask == child->mountIdMask
            && child->mountId != prev.mountId;
        if (deviceChanged || mountIdChanged) {
            if (boundaries.size() >= maxNestedMounts) return {};
            boundaries.push_back({relPrefix, child->device, child->inode});
        }
        prev = *child;
        currentFd = std::move(childFd);
        if (nextSlash == std::string_view::npos) break;
        remaining.remove_prefix(nextSlash + 1);
    }

    if (expectedParentDevice != 0 && expectedParentInode != 0
        && (prev.device != expectedParentDevice || prev.inode != expectedParentInode))
        return {};

    const ScopedFd confirmRoot(openAnchoredFolder(std::string(rootPath)));
    struct stat confirmStat {};
    if (!confirmRoot || fstat(confirmRoot, &confirmStat) != 0 || !S_ISDIR(confirmStat.st_mode)
        || static_cast<std::uint64_t>(confirmStat.st_dev) != rootInfo->device
        || static_cast<std::uint64_t>(confirmStat.st_ino) != rootInfo->inode)
        return {};

    return boundaries;
}

bool RatingPublicationProof::scanRootReachable(std::string_view rootPath,
    std::string_view expectedRootDevice, std::string_view expectedRootInode,
    std::span<const std::pair<std::string, std::string>> confirmedRoots) const
{
    if (rootPath.empty()) return true;
    if (rootPath.front() != '/') return false;
    const ScopedFd rootFd(openAnchoredFolder(std::string(rootPath)));
    struct stat rootStat {};
    if (!rootFd || fstat(rootFd, &rootStat) != 0 || !S_ISDIR(rootStat.st_mode))
        return false;
    const std::string currentDevice = std::to_string(rootStat.st_dev);
    const std::string currentInode = std::to_string(rootStat.st_ino);

    const std::string relPath = relativePathUnderRoot(rootPath, sourcePath);
    const auto slash = relPath.rfind('/');
    const std::string_view relParent = (slash != std::string::npos && slash > 0)
        ? std::string_view(relPath).substr(0, slash)
        : std::string_view{};

    const bool hasExpectedRoot = !expectedRootDevice.empty() && !expectedRootInode.empty();
    bool rootIdentityMatched = false;
    if (hasExpectedRoot) {
        rootIdentityMatched = currentDevice == expectedRootDevice
            && currentInode == expectedRootInode;
    } else if (relParent.empty() && !relPath.empty() && parentDevice != 0 && parentInode != 0) {
        rootIdentityMatched = rootStat.st_dev == parentDevice && rootStat.st_ino == parentInode;
    }

    const bool hasNestedBoundary = !relParent.empty()
        && (!nestedMounts.empty() || (parentDevice != 0 && rootStat.st_dev != parentDevice));

    if (rootIdentityMatched) {
        if (!relParent.empty() && (parentDevice != 0 || !nestedMounts.empty()))
            return nestedParentVolumeReachable(rootFd, rootStat.st_dev, relParent, parentDevice, nestedMounts);
        return true;
    }

    for (const auto &[dev, ino] : confirmedRoots) {
        if (!dev.empty() && !ino.empty() && dev == currentDevice && ino == currentInode) {
            if (!hasExpectedRoot && hasNestedBoundary)
                return nestedParentVolumeReachable(rootFd, rootStat.st_dev, relParent, parentDevice, nestedMounts);
            return true;
        }
    }
    if (hasAnchoredTargetOrParent(rootFd, rootPath, sourcePath, parentDevice, parentInode))
        return true;
    if (!hasExpectedRoot && hasNestedBoundary)
        return nestedParentVolumeReachable(rootFd, rootStat.st_dev, relParent, parentDevice, nestedMounts);
    return rootContainsAudioFile(rootFd);
}

}
