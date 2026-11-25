#include "domain/RatingPublicationProof.h"

#include "core/ScanReadWitness.h"

#include <QDataStream>
#include <QIODevice>

#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace muzaiten::domain {
namespace {

class ScopedFd {
public:
    explicit ScopedFd(int descriptor = -1) : fd(descriptor) {}
    ~ScopedFd() { if (fd >= 0) close(fd); }
    ScopedFd(const ScopedFd &) = delete;
    explicit operator bool() const { return fd >= 0; }
    operator int() const { return fd; }

private:
    int fd;
};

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
    if ((version != 1 && version != 2) || stream.status() != QDataStream::Ok || !stream.atEnd()
        || !path.startsWith('/') || path.contains('\0') || path.endsWith('/')
        || (!name.isEmpty() && !validName(name.toStdString())) || pending.beforeHash.size() != 32
        || pending.outputHash.size() != 32 || pending.attributes.size() != 32
        || pending.preservedHeader.size() != 32 || pending.preservedTail.size() != 32)
        return std::unexpected(QStringLiteral("Invalid rating journal"));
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

enum class DirectoryProbe { Empty, NonEmpty, Unreadable };

DirectoryProbe probeDirectoryContents(int dirFd)
{
    const int dupFd = dup(dirFd);
    if (dupFd < 0) return DirectoryProbe::Unreadable;
    DIR *dir = fdopendir(dupFd);
    if (!dir) {
        close(dupFd);
        return DirectoryProbe::Unreadable;
    }
    rewinddir(dir);
    DirectoryProbe state = DirectoryProbe::Empty;
    errno = 0;
    while (const dirent *entry = readdir(dir)) {
        if (std::string_view(entry->d_name) == "." || std::string_view(entry->d_name) == "..")
            continue;
        state = DirectoryProbe::NonEmpty;
        break;
    }
    if (errno != 0) state = DirectoryProbe::Unreadable;
    closedir(dir);
    return state;
}

}

bool RatingPublicationProof::scanRootReachable(std::string_view rootPath,
    std::string_view expectedRootDevice, std::string_view expectedRootInode) const
{
    if (rootPath.empty()) return true;
    if (rootPath.front() != '/') return false;
    const ScopedFd rootFd(openAnchoredFolder(std::string(rootPath)));
    struct stat rootStat {};
    if (!rootFd || fstat(rootFd, &rootStat) != 0 || !S_ISDIR(rootStat.st_mode))
        return false;
    bool identityChanged = false;
    if (!expectedRootDevice.empty() && !expectedRootInode.empty()) {
        identityChanged = std::to_string(rootStat.st_dev) != expectedRootDevice
            || std::to_string(rootStat.st_ino) != expectedRootInode;
    } else if (parentDevice != 0) {
        const auto [folder, name] = splitLocator(sourcePath);
        if (rootStat.st_dev != parentDevice)
            identityChanged = true;
        else if (folder == rootPath && parentInode != 0 && rootStat.st_ino != parentInode)
            identityChanged = true;
    }
    if (identityChanged) {
        const auto contents = probeDirectoryContents(rootFd);
        if (contents != DirectoryProbe::NonEmpty)
            return false;
    }
    return true;
}

}
