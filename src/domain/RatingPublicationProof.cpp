#include "domain/RatingPublicationProof.h"

#include "core/AudioExtensions.h"
#include "core/ScanReadWitness.h"
#include "native/Utf8.h"

#include <taglib/audioproperties.h>
#include <taglib/fileref.h>
#include <taglib/tfilestream.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <linux/openat2.h>
#include <mutex>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>

namespace muzaiten::domain {
namespace {

constexpr std::uint32_t nestedMountExtensionMagic = 0x4d4e5431u;
constexpr std::size_t maxNestedMounts = 32;

// Big-endian binary codec for persisted rating publication proof manifests.
class ManifestWriter {
public:
    void writeU16(std::uint16_t v)
    {
        if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
        appendRaw(&v, sizeof(v));
    }

    void writeU32(std::uint32_t v)
    {
        if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
        appendRaw(&v, sizeof(v));
    }

    void writeI32(std::int32_t v) { writeU32(std::bit_cast<std::uint32_t>(v)); }

    void writeU64(std::uint64_t v)
    {
        if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
        appendRaw(&v, sizeof(v));
    }

    void writeI64(std::int64_t v) { writeU64(std::bit_cast<std::uint64_t>(v)); }

    void writeBool(bool v)
    {
        const std::uint8_t byte = v ? 1u : 0u;
        out.push_back(static_cast<char>(byte));
    }

    void writeBytes(std::string_view ba)
    {
        writeU32(static_cast<std::uint32_t>(ba.size()));
        if (!ba.empty()) {
            out.append(ba.data(), ba.size());
        }
    }

    void writeStdStringAsBytes(const std::string &s)
    {
        writeU32(static_cast<std::uint32_t>(s.size()));
        if (!s.empty()) {
            out.append(s.data(), s.size());
        }
    }

    void writeString(std::string_view s)
    {
        std::u16string utf16;
        if (auto converted = native::utf8ToUtf16Strict(s)) {
            utf16 = std::move(*converted);
        } else {
            utf16.reserve(s.size());
            for (const unsigned char ch : s) {
                utf16.push_back(static_cast<char16_t>(ch));
            }
        }
        writeU32(static_cast<std::uint32_t>(utf16.size() * 2u));
        for (const char16_t unit : utf16) {
            writeU16(static_cast<std::uint16_t>(unit));
        }
    }

    void writeStringList(const std::vector<std::string> &list)
    {
        writeU32(static_cast<std::uint32_t>(list.size()));
        for (const std::string &item : list) {
            writeString(item);
        }
    }

    std::string out;

private:
    void appendRaw(const void *ptr, std::size_t n)
    {
        out.append(reinterpret_cast<const char *>(ptr), n);
    }
};

class ManifestReader {
public:
    explicit ManifestReader(std::string_view bytes)
        : data(reinterpret_cast<const std::uint8_t *>(bytes.data()), bytes.size())
    {
    }

    bool ok() const noexcept { return valid; }
    bool atEnd() const noexcept { return pos == data.size(); }

    std::uint16_t readU16()
    {
        std::uint16_t v = 0;
        if (!readRaw(&v, sizeof(v))) return 0;
        if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
        return v;
    }

    std::uint32_t readU32()
    {
        std::uint32_t v = 0;
        if (!readRaw(&v, sizeof(v))) return 0;
        if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
        return v;
    }

    std::int32_t readI32() { return std::bit_cast<std::int32_t>(readU32()); }

    std::uint64_t readU64()
    {
        std::uint64_t v = 0;
        if (!readRaw(&v, sizeof(v))) return 0;
        if constexpr (std::endian::native == std::endian::little) v = std::byteswap(v);
        return v;
    }

    std::int64_t readI64() { return std::bit_cast<std::int64_t>(readU64()); }

    bool readBool()
    {
        std::uint8_t byte = 0;
        if (!readRaw(&byte, 1)) return false;
        return byte != 0;
    }

    std::string readBytes()
    {
        const std::uint32_t len = readU32();
        if (!valid) return {};
        if (len == 0xFFFFFFFFu) return {};
        if (len > data.size() - pos) {
            valid = false;
            return {};
        }
        std::string out(reinterpret_cast<const char *>(data.data() + pos), len);
        pos += len;
        return out;
    }

    std::string readString()
    {
        const std::uint32_t byteLen = readU32();
        if (!valid) return {};
        if (byteLen == 0xFFFFFFFFu) return {};
        if ((byteLen & 1u) != 0 || byteLen > data.size() - pos) {
            valid = false;
            return {};
        }
        const std::size_t units = byteLen / 2u;
        std::u16string buf(units, u'\0');
        for (std::size_t i = 0; i < units; ++i) {
            buf[i] = static_cast<char16_t>(readU16());
        }
        std::string out;
        out.reserve(units);
        auto appendCp = [&out](std::uint32_t cp) {
            if (cp <= 0x7Fu) {
                out.push_back(static_cast<char>(cp));
            } else if (cp <= 0x7FFu) {
                out.push_back(static_cast<char>(0xC0u | ((cp >> 6) & 0x1Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            } else if (cp <= 0xFFFFu) {
                out.push_back(static_cast<char>(0xE0u | ((cp >> 12) & 0x0Fu)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            } else {
                out.push_back(static_cast<char>(0xF0u | ((cp >> 18) & 0x07u)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
        };
        for (std::size_t i = 0; i < units; ++i) {
            const std::uint32_t u = buf[i];
            if (u >= 0xD800u && u <= 0xDBFFu && i + 1 < units) {
                const std::uint32_t lo = buf[i + 1];
                if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                    const std::uint32_t cp = 0x10000u + (((u - 0xD800u) << 10) | (lo - 0xDC00u));
                    appendCp(cp);
                    ++i;
                    continue;
                }
            }
            if (u >= 0xD800u && u <= 0xDFFFu) {
                appendCp(0xFFFDu);
            } else {
                appendCp(u);
            }
        }
        return out;
    }

    std::vector<std::string> readStringList()
    {
        const std::uint32_t count = readU32();
        if (!valid) return {};
        if (count > 4096u || static_cast<std::size_t>(count) * 4u > data.size() - pos) {
            valid = false;
            return {};
        }
        std::vector<std::string> list;
        list.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            list.push_back(readString());
            if (!valid) return {};
        }
        return list;
    }

private:
    bool readRaw(void *dst, std::size_t n)
    {
        if (!valid || n > data.size() - pos) {
            valid = false;
            return false;
        }
        std::memcpy(dst, data.data() + pos, n);
        pos += n;
        return true;
    }

    std::span<const std::uint8_t> data;
    std::size_t pos = 0;
    bool valid = true;
};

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

bool validRelativeMountPath(std::string_view rel)
{
    if (rel.empty() || rel.front() == '/' || rel.back() == '/' || rel.find('\0') != std::string_view::npos)
        return false;
    std::string_view view = rel;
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

void writeWitness(ManifestWriter &stream, const ScanReadWitness &value)
{
    stream.writeI64(value.signature.size);
    stream.writeI64(value.signature.mtimeSeconds);
    stream.writeI32(value.signature.mtimeNanoseconds.value_or(-1));
    stream.writeU64(value.device);
    stream.writeU64(value.inode);
    stream.writeI64(value.ctimeSeconds);
    stream.writeI32(value.ctimeNanoseconds);
}

ScanReadWitness readWitness(ManifestReader &stream, bool &valid)
{
    const std::int64_t size = stream.readI64();
    const std::int64_t modified = stream.readI64();
    const std::int32_t mtimeNS = stream.readI32();
    const std::uint64_t device = stream.readU64();
    const std::uint64_t inode = stream.readU64();
    const std::int64_t changed = stream.readI64();
    const std::int32_t ctimeNS = stream.readI32();
    constexpr std::int32_t kMaxNsec = 999'999'999;
    if ((mtimeNS < -1 || mtimeNS > kMaxNsec) || (ctimeNS < 0 || ctimeNS > kMaxNsec)) {
        valid = false;
    }
    const std::optional<int> mtimeOpt = mtimeNS < 0 ? std::nullopt : std::optional<int>(mtimeNS);
    return {{size, modified, mtimeOpt}, device, inode, changed, ctimeNS};
}

void writeFields(ManifestWriter &stream, const FileRatingFields &fields)
{
    for (const auto *field : {&fields.rating, &fields.fmps}) {
        stream.writeBool(field->has_value());
        if (*field) stream.writeStringList(**field);
    }
}

FileRatingFields readFields(ManifestReader &stream)
{
    FileRatingFields fields;
    for (auto *field : {&fields.rating, &fields.fmps}) {
        const bool present = stream.readBool();
        if (present) field->emplace(stream.readStringList());
    }
    return fields;
}

}

bool RatingPublicationProof::validName(std::string_view name)
{
    return name.starts_with(".muzaiten-rating-edit_") && name.size() == 48
        && std::ranges::all_of(name.substr(22), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z'); });
}

std::string RatingPublicationProof::manifest() const
{
    ManifestWriter stream;
    stream.writeU32(retired ? 2u : 1u);
    stream.writeStdStringAsBytes(sourcePath);
    stream.writeStdStringAsBytes(sideName);
    stream.writeU64(parentDevice);
    stream.writeU64(parentInode);
    stream.writeU64(sideInode);
    writeWitness(stream, before);
    writeWitness(stream, output);
    stream.writeBytes(beforeHash);
    stream.writeBytes(outputHash);
    stream.writeBytes(attributes);
    stream.writeBytes(preservedHeader);
    stream.writeBytes(preservedTail);
    writeFields(stream, previousFields);
    writeFields(stream, intendedFields);
    if (nestedMountsObserved) {
        stream.writeU32(nestedMountExtensionMagic);
        stream.writeU32(static_cast<std::uint32_t>(nestedMounts.size()));
        for (const auto &mount : nestedMounts) {
            stream.writeStdStringAsBytes(mount.relativePath);
            stream.writeU64(mount.device);
            stream.writeU64(mount.inode);
        }
    }
    return stream.out;
}

std::expected<RatingPublicationProof, std::string> RatingPublicationProof::restore(std::string_view manifest)
{
    if (manifest.size() > 8192) return std::unexpected("Invalid rating journal");
    RatingPublicationProof pending;
    ManifestReader stream(manifest);
    const std::uint32_t version = stream.readU32();
    const std::string path = stream.readBytes();
    const std::string name = stream.readBytes();
    const std::uint64_t device = stream.readU64();
    const std::uint64_t parent = stream.readU64();
    const std::uint64_t side = stream.readU64();
    bool witnessesValid = true;
    pending.before = readWitness(stream, witnessesValid);
    pending.output = readWitness(stream, witnessesValid);
    pending.beforeHash = stream.readBytes();
    pending.outputHash = stream.readBytes();
    pending.attributes = stream.readBytes();
    pending.preservedHeader = stream.readBytes();
    pending.preservedTail = stream.readBytes();
    pending.previousFields = readFields(stream);
    pending.intendedFields = readFields(stream);
    if (!witnessesValid || (version != 1u && version != 2u) || !stream.ok()
        || path.empty() || path.front() != '/' || path.find('\0') != std::string::npos || path.back() == '/'
        || (!name.empty() && !validName(name)) || pending.beforeHash.size() != 32
        || pending.outputHash.size() != 32 || pending.attributes.size() != 32
        || pending.preservedHeader.size() != 32 || pending.preservedTail.size() != 32)
        return std::unexpected("Invalid rating journal");
    if (!stream.atEnd()) {
        const std::uint32_t magic = stream.readU32();
        const std::uint32_t count = stream.readU32();
        if (!stream.ok() || magic != nestedMountExtensionMagic
            || count > maxNestedMounts)
            return std::unexpected("Invalid rating journal");
        pending.nestedMountsObserved = true;
        pending.nestedMounts.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            std::string rel = stream.readBytes();
            const std::uint64_t mntDevice = stream.readU64();
            const std::uint64_t mntInode = stream.readU64();
            if (!stream.ok() || !validRelativeMountPath(rel)
                || mntDevice == 0 || mntInode == 0)
                return std::unexpected("Invalid rating journal");
            if (!pending.nestedMounts.empty()) {
                const auto &prev = pending.nestedMounts.back().relativePath;
                if (rel.size() <= prev.size() + 1
                    || !rel.starts_with(prev)
                    || rel[prev.size()] != '/')
                    return std::unexpected("Invalid rating journal");
            }
            pending.nestedMounts.push_back({std::move(rel), mntDevice, mntInode});
        }
        if (!stream.ok() || !stream.atEnd())
            return std::unexpected("Invalid rating journal");
    }
    pending.retired = version == 2u;
    pending.sourcePath = path;
    pending.sideName = name;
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
        || !muzaiten::fs_identity::devicesMatchPersisted(parentDevice, static_cast<std::uint64_t>(parentInfo.st_dev))
        || parentInfo.st_ino != parentInode)
        return {};
    const ScopedFd side(openat(parent, sideName.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (!side || fstat(side, &sideInfo) != 0 || !S_ISDIR(sideInfo.st_mode)
        || sideInfo.st_dev != parentInfo.st_dev || sideInfo.st_ino != sideInode
        || sideInfo.st_uid != geteuid() || (sideInfo.st_mode & 0777) != 0700)
        return {};
    if (fstatat(side, "original", &originalInfo, AT_SYMLINK_NOFOLLOW) != 0
        || !S_ISREG(originalInfo.st_mode) || originalInfo.st_dev != parentInfo.st_dev)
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
        || !muzaiten::fs_identity::devicesMatchPersisted(parentDevice, static_cast<std::uint64_t>(beforeParent.st_dev))
        || beforeParent.st_ino != parentInode)
        return false;
    if (fstatat(parent, name.c_str(), &fileInfo, AT_SYMLINK_NOFOLLOW) != 0
        || !scanWitnessMatchesPersisted(expected, scanReadWitness(fileInfo)))
        return false;
    const ScopedFd fresh(openAnchoredFolder(folder));
    return fresh && fstat(fresh, &afterParent) == 0
        && afterParent.st_dev == beforeParent.st_dev && afterParent.st_ino == beforeParent.st_ino;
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

bool matchesExpectedFileWitness(const struct stat &st, const ScanReadWitness &before, const ScanReadWitness &output)
{
    if (!S_ISREG(st.st_mode))
        return false;
    const auto dev = static_cast<std::uint64_t>(st.st_dev);
    const auto ino = static_cast<std::uint64_t>(st.st_ino);
    const bool matchesBefore = before.device != 0 && before.inode != 0
        && muzaiten::fs_identity::devicesMatchPersisted(before.device, dev) && ino == before.inode;
    const bool matchesOutput = output.device != 0 && output.inode != 0
        && muzaiten::fs_identity::devicesMatchPersisted(output.device, dev) && ino == output.inode;
    return matchesBefore || matchesOutput;
}

enum class AnchoredMatch { None, Target, Parent };

AnchoredMatch findAnchoredTargetOrParent(int rootFd, std::string_view relPath, std::string_view relParent,
    std::uint64_t expectedParentDevice, std::uint64_t expectedParentInode,
    const ScanReadWitness &before, const ScanReadWitness &output, ScopedFd &matchedParentFd)
{
    if (relPath.empty()) return AnchoredMatch::None;

    {
        const ScopedFd targetFd(openRelative(rootFd, std::string(relPath), O_PATH | O_CLOEXEC));
        struct stat targetStat {};
        if (targetFd && fstat(targetFd, &targetStat) == 0
            && matchesExpectedFileWitness(targetStat, before, output))
            return AnchoredMatch::Target;
    }

    if (!relParent.empty() && expectedParentDevice != 0 && expectedParentInode != 0) {
        ScopedFd parentFd(openRelative(rootFd, std::string(relParent), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        struct stat parentStat {};
        if (parentFd && fstat(parentFd, &parentStat) == 0 && S_ISDIR(parentStat.st_mode)
            && muzaiten::fs_identity::devicesMatchPersisted(
                expectedParentDevice, static_cast<std::uint64_t>(parentStat.st_dev))
            && static_cast<std::uint64_t>(parentStat.st_ino) == expectedParentInode) {
            matchedParentFd = std::move(parentFd);
            return AnchoredMatch::Parent;
        }
    }
    return AnchoredMatch::None;
}

std::optional<RatingPublicationProof::DirectoryMountInfo> statPathMount(int fd)
{
    struct stat st {};
    if (fstat(fd, &st) != 0)
        return {};
    RatingPublicationProof::DirectoryMountInfo info;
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
    int rc = statx(fd, "", AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW, mask, &stx);
#ifdef STATX_MNT_ID_UNIQUE
    if (rc != 0 && errno == EINVAL) {
        unsigned int fallback = STATX_BASIC_STATS;
#ifdef STATX_MNT_ID
        fallback |= STATX_MNT_ID;
#endif
        rc = statx(fd, "", AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW, fallback, &stx);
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

ssize_t preadAt(int fd, std::uint8_t *buf, std::size_t want, std::int64_t offset, int &ioError)
{
    std::size_t total = 0;
    while (total < want) {
        const ssize_t got = pread(fd, buf + total, want - total,
            static_cast<off_t>(offset + static_cast<std::int64_t>(total)));
        if (got < 0) {
            if (errno == EINTR)
                continue;
            ioError = errno != 0 ? errno : EIO;
            return -1;
        }
        if (got == 0)
            break;
        total += static_cast<std::size_t>(got);
    }
    return static_cast<ssize_t>(total);
}

struct FdAudioIoState {
    int fd = -1;
    std::int64_t physicalSize = 0;
    std::array<std::uint8_t, 42> prefix = {};
    std::int64_t prefixSize = 0;
    std::int64_t bodyOffset = 0;
    std::int64_t logicalSize = 0;
    std::int64_t offset = 0;
    std::uint64_t bytesRead = 0;
    std::uint64_t maxBytesRead = 128ull * 1024 * 1024;
    int ioError = 0;
    bool budgetExhausted = false;
};

int readFdAudioPacket(void *opaque, std::uint8_t *buf, int bufSize)
{
    auto *state = static_cast<FdAudioIoState *>(opaque);
    if (!state || bufSize <= 0 || state->offset < 0)
        return AVERROR(EINVAL);
    if (state->offset >= state->logicalSize)
        return AVERROR_EOF;
    std::size_t total = 0;
    if (state->offset < state->prefixSize) {
        const auto avail = static_cast<std::size_t>(state->prefixSize - state->offset);
        const auto want = std::min<std::size_t>(static_cast<std::size_t>(bufSize), avail);
        std::memcpy(buf, state->prefix.data() + state->offset, want);
        state->offset += static_cast<std::int64_t>(want);
        total += want;
        if (total == static_cast<std::size_t>(bufSize) || state->offset >= state->logicalSize)
            return static_cast<int>(total);
    }
    if (state->bytesRead >= state->maxBytesRead) {
        state->budgetExhausted = true;
        return total > 0 ? static_cast<int>(total) : AVERROR_EOF;
    }
    const auto remainingBudget = state->maxBytesRead - state->bytesRead;
    const auto remainingLogical = static_cast<std::uint64_t>(state->logicalSize - state->offset);
    const auto desired = std::min<std::uint64_t>(static_cast<std::uint64_t>(bufSize) - total, remainingLogical);
    const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(desired, remainingBudget));
    if (want == 0) {
        if (desired > 0)
            state->budgetExhausted = true;
        return total > 0 ? static_cast<int>(total) : AVERROR_EOF;
    }
    const std::int64_t physOffset = state->bodyOffset + (state->offset - state->prefixSize);
    for (;;) {
        const ssize_t got = pread(state->fd, buf + total, want, static_cast<off_t>(physOffset));
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0) {
            state->ioError = errno != 0 ? errno : EIO;
            return total > 0 ? static_cast<int>(total) : AVERROR(state->ioError);
        }
        if (got == 0)
            return total > 0 ? static_cast<int>(total) : AVERROR_EOF;
        state->offset += got;
        state->bytesRead += static_cast<std::uint64_t>(got);
        total += static_cast<std::size_t>(got);
        if (state->bytesRead >= state->maxBytesRead && state->offset < state->logicalSize)
            state->budgetExhausted = true;
        return static_cast<int>(total);
    }
}

std::int64_t seekFdAudioPacket(void *opaque, std::int64_t offset, int whence)
{
    auto *state = static_cast<FdAudioIoState *>(opaque);
    if (!state) return AVERROR(EINVAL);
    if (whence == AVSEEK_SIZE)
        return state->logicalSize;
    const int mode = whence & ~AVSEEK_FORCE;
    std::int64_t target = 0;
    if (mode == SEEK_SET)
        target = offset;
    else if (mode == SEEK_CUR)
        target = state->offset + offset;
    else if (mode == SEEK_END)
        target = state->logicalSize + offset;
    else
        return AVERROR(EINVAL);
    if (target < 0 || target > state->logicalSize)
        return AVERROR(EINVAL);
    state->offset = target;
    return state->offset;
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
        NamedStream(const std::string &descriptorPath, const std::string &fileName)
            : TagLib::FileStream(descriptorPath.c_str(), true), nativeName(fileName) {}
        TagLib::FileName name() const override { return nativeName.c_str(); }

    private:
        const std::string &nativeName;
    };

    const std::string descriptorPath = "/proc/self/fd/" + std::to_string(int(fd));
    const std::string nativeName(name ? name : "");
    NamedStream stream(descriptorPath, nativeName);
    if (!stream.isOpen()) return false;
    TagLib::FileRef file(&stream, /*readAudioProperties=*/true);
    if (file.isNull()) return false;
    const TagLib::AudioProperties *audio = file.audioProperties();
    if (audio == nullptr || audio->sampleRate() <= 0 || audio->channels() <= 0)
        return false;
    return RatingPublicationProof::hasDecodableAudioFrame(fd, name);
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

bool unobservedTargetSafe(int parentFd, const RatingPublicationProof::DirectoryMountInfo &parentMount,
    std::string_view fileName, const ScanReadWitness &before, const ScanReadWitness &output,
    RatingPublicationProof::DirectoryMountStatFn probe)
{
    if (fileName.empty() || fileName == "." || fileName == ".." || fileName.find('/') != std::string_view::npos)
        return false;
    const std::string name(fileName);
    const ScopedFd targetFd(openat(parentFd, name.c_str(), O_PATH | O_CLOEXEC | O_NOFOLLOW));
    if (!targetFd)
        return errno == ENOENT;
    struct stat targetStat {};
    if (fstat(targetFd, &targetStat) != 0)
        return false;
    if (matchesExpectedFileWitness(targetStat, before, output))
        return true;
    // Without complete mount observation, any non-matching regular file at the
    // target locator could be an exposed underlying file-mount target, even if
    // it decodes as audio.
    if (S_ISREG(targetStat.st_mode))
        return false;
    const auto targetMount = probe(targetFd);
    if (!targetMount)
        return false;
    const bool deviceChanged = targetMount->device != parentMount.device;
    const bool haveMountIds = parentMount.mountIdMask != 0
        && targetMount->mountIdMask != 0
        && parentMount.mountIdMask == targetMount->mountIdMask;
    const bool mountIdChanged = haveMountIds && targetMount->mountId != parentMount.mountId;
    if (deviceChanged || mountIdChanged || !haveMountIds)
        return false;
    return true;
}

bool leafReachableFromAnchoredParent(int parentFd, std::string_view relPath, std::string_view fileName,
    const ScanReadWitness &before, const ScanReadWitness &output,
    bool nestedMountsObserved,
    std::span<const RatingPublicationProof::NestedMount> nestedMounts,
    RatingPublicationProof::DirectoryMountStatFn statNode)
{
    if (fileName.empty() || fileName == "." || fileName == ".." || fileName.find('/') != std::string_view::npos)
        return false;
    const auto probe = statNode ? statNode : &statPathMount;
    const auto parentMount = probe(parentFd);
    if (!parentMount)
        return false;
    if (!nestedMountsObserved)
        return unobservedTargetSafe(parentFd, *parentMount, fileName, before, output, probe);

    const RatingPublicationProof::NestedMount *recordedLeaf =
        (!nestedMounts.empty() && nestedMounts.back().relativePath == relPath)
            ? &nestedMounts.back()
            : nullptr;

    const ScopedFd targetFd(openat(parentFd, std::string(fileName).c_str(),
        O_PATH | O_CLOEXEC | O_NOFOLLOW));
    if (!targetFd) {
        if (errno != ENOENT)
            return false;
        return recordedLeaf == nullptr;
    }
    struct stat targetStat {};
    if (fstat(targetFd, &targetStat) != 0)
        return false;
    const auto target = probe(targetFd);
    if (!target)
        return false;

    const bool deviceChanged = target->device != parentMount->device;
    const bool haveMountIds = parentMount->mountIdMask != 0 && target->mountIdMask != 0
        && parentMount->mountIdMask == target->mountIdMask;
    const bool mountIdChanged = haveMountIds && target->mountId != parentMount->mountId;
    const bool transitioned = deviceChanged || mountIdChanged;

    if (recordedLeaf) {
        if (!S_ISREG(targetStat.st_mode)
            || !muzaiten::fs_identity::devicesMatchPersisted(recordedLeaf->device, target->device)
            || target->inode != recordedLeaf->inode)
            return false;
        if (haveMountIds && !transitioned)
            return false;
        return true;
    }
    if (transitioned)
        return false;
    if (!haveMountIds && !matchesExpectedFileWitness(targetStat, before, output))
        return false;
    return true;
}

bool hasUnexpectedLiveMount(int rootFd, std::string_view relPath, std::string_view relParent,
    std::uint64_t expectedParentDevice, std::uint64_t expectedParentInode,
    const ScanReadWitness &before, const ScanReadWitness &output,
    std::span<const RatingPublicationProof::NestedMount> nestedMounts,
    RatingPublicationProof::DirectoryMountStatFn statNode)
{
    const auto probe = statNode ? statNode : &statPathMount;
    const auto rootMount = probe(rootFd);
    if (!rootMount)
        return true;

    const std::string_view fileName = relParent.empty()
        ? relPath
        : relPath.substr(relParent.size() + 1);
    auto prev = *rootMount;
    std::size_t nextBoundary = 0;
    ScopedFd ownedDir;
    int currentDirFd = rootFd;
    std::string relPrefix;
    bool reachedParent = relParent.empty();
    bool unverifiedSurvivingDir = false;

    if (!relParent.empty()) {
        std::string_view remaining = relParent;
        while (!remaining.empty()) {
            const auto nextSlash = remaining.find('/');
            const auto part = remaining.substr(0, nextSlash);
            if (part.empty() || part == "." || part == "..")
                return true;
            const std::string component(part);
            ScopedFd childFd(openat(currentDirFd, component.c_str(),
                O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            if (!childFd) {
                if (errno != ENOENT && errno != ENOTDIR)
                    return true;
                break;
            }
            const auto child = probe(childFd);
            if (!child)
                return true;
            if (!relPrefix.empty()) relPrefix.push_back('/');
            relPrefix.append(part);

            const bool isRecorded = nextBoundary < nestedMounts.size()
                && nestedMounts[nextBoundary].relativePath == relPrefix;
            const bool deviceChanged = child->device != prev.device;
            const bool haveMountIds = prev.mountIdMask != 0 && child->mountIdMask != 0
                && prev.mountIdMask == child->mountIdMask;
            const bool mountIdChanged = haveMountIds && child->mountId != prev.mountId;
            if (isRecorded) {
                ++nextBoundary;
            } else {
                if (deviceChanged || mountIdChanged)
                    return true;
                if (!haveMountIds) {
                    const bool exactParent = relPrefix == relParent
                        && expectedParentDevice != 0 && expectedParentInode != 0
                        && muzaiten::fs_identity::devicesMatchPersisted(expectedParentDevice, child->device)
                        && child->inode == expectedParentInode;
                    if (!exactParent)
                        unverifiedSurvivingDir = true;
                }
            }
            prev = *child;
            ownedDir = std::move(childFd);
            currentDirFd = ownedDir;
            if (nextSlash == std::string_view::npos) {
                reachedParent = true;
                if (expectedParentDevice != 0 && expectedParentInode != 0
                    && muzaiten::fs_identity::devicesMatchPersisted(expectedParentDevice, child->device)
                    && child->inode == expectedParentInode) {
                    unverifiedSurvivingDir = false;
                }
                break;
            }
            remaining.remove_prefix(nextSlash + 1);
        }
    }
    if (unverifiedSurvivingDir)
        return true;
    if (!reachedParent)
        return false;
    if (fileName.empty() || fileName == "." || fileName == ".." || fileName.find('/') != std::string_view::npos)
        return true;
    const ScopedFd targetFd(openat(currentDirFd, std::string(fileName).c_str(),
        O_PATH | O_CLOEXEC | O_NOFOLLOW));
    if (!targetFd)
        return errno != ENOENT;
    struct stat targetStat {};
    if (fstat(targetFd, &targetStat) != 0)
        return true;
    const auto target = probe(targetFd);
    if (!target)
        return true;
    const bool isRecordedFile = nextBoundary < nestedMounts.size()
        && nestedMounts[nextBoundary].relativePath == relPath;
    if (isRecordedFile)
        return false;
    const bool deviceChanged = target->device != prev.device;
    const bool haveMountIds = prev.mountIdMask != 0 && target->mountIdMask != 0
        && prev.mountIdMask == target->mountIdMask;
    const bool mountIdChanged = haveMountIds && target->mountId != prev.mountId;
    if (deviceChanged || mountIdChanged)
        return true;
    if (!haveMountIds && !matchesExpectedFileWitness(targetStat, before, output))
        return true;
    return false;
}

bool pathVolumesReachable(int rootFd, std::uint64_t rootDevice,
    std::string_view relPath, std::string_view relParent,
    std::uint64_t expectedParentDevice, std::uint64_t expectedParentInode,
    const ScanReadWitness &before, const ScanReadWitness &output,
    bool nestedMountsObserved,
    std::span<const RatingPublicationProof::NestedMount> nestedMounts,
    RatingPublicationProof::DirectoryMountStatFn statNode = nullptr)
{
    if (relPath.empty())
        return false;
    const std::string_view fileName = relParent.empty()
        ? relPath
        : relPath.substr(relParent.size() + 1);
    if (fileName.empty() || fileName == "." || fileName == ".." || fileName.find('/') != std::string_view::npos)
        return false;
    const auto probe = statNode ? statNode : &statPathMount;

    if (!nestedMountsObserved) {
        if (relParent.empty()) {
            const auto rootMount = probe(rootFd);
            if (!rootMount)
                return false;
            if (expectedParentDevice != 0 && expectedParentInode != 0
                && (!muzaiten::fs_identity::devicesMatchPersisted(expectedParentDevice, rootMount->device)
                    || rootMount->inode != expectedParentInode))
                return false;
            return unobservedTargetSafe(rootFd, *rootMount, fileName, before, output, probe);
        }
        if (expectedParentDevice == 0 || expectedParentInode == 0)
            return false;
        const ScopedFd parentFd(openRelative(rootFd, std::string(relParent),
            O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        struct stat parentStat {};
        if (!parentFd || fstat(parentFd, &parentStat) != 0 || !S_ISDIR(parentStat.st_mode)
            || !muzaiten::fs_identity::devicesMatchPersisted(
                expectedParentDevice, static_cast<std::uint64_t>(parentStat.st_dev))
            || static_cast<std::uint64_t>(parentStat.st_ino) != expectedParentInode)
            return false;
        const auto parentMount = probe(parentFd);
        if (!parentMount)
            return false;
        return unobservedTargetSafe(parentFd, *parentMount, fileName, before, output, probe);
    }

    for (std::size_t i = 0; i < nestedMounts.size(); ++i) {
        const auto &boundary = nestedMounts[i];
        if (boundary.relativePath.empty() || boundary.device == 0 || boundary.inode == 0)
            return false;
        const bool isTargetBoundary = boundary.relativePath == relPath;
        const bool isParentPrefix = !relParent.empty()
            && (relParent == boundary.relativePath
                || (relParent.size() > boundary.relativePath.size()
                    && relParent.starts_with(boundary.relativePath)
                    && relParent[boundary.relativePath.size()] == '/'));
        if (!isTargetBoundary && !isParentPrefix)
            return false;
        if (i > 0) {
            const auto &prevPath = nestedMounts[i - 1].relativePath;
            if (boundary.relativePath.size() <= prevPath.size() + 1
                || !boundary.relativePath.starts_with(prevPath)
                || boundary.relativePath[prevPath.size()] != '/')
                return false;
        }
    }

    const auto rootMount = probe(rootFd);
    if (!rootMount)
        return false;

    auto prev = *rootMount;
    std::size_t nextBoundary = 0;
    ScopedFd ownedDir;
    int currentDirFd = rootFd;
    std::string relPrefix;
    std::uint64_t deepestDirDevice = rootDevice;
    bool reachedParent = relParent.empty();
    bool unverifiedSurvivingDir = false;

    if (!relParent.empty()) {
        std::string_view remaining = relParent;
        while (!remaining.empty()) {
            const auto nextSlash = remaining.find('/');
            const auto part = remaining.substr(0, nextSlash);
            if (part.empty() || part == "." || part == "..")
                return false;
            const std::string component(part);
            ScopedFd childFd(openat(currentDirFd, component.c_str(),
                O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            if (!childFd) {
                if (errno != ENOENT && errno != ENOTDIR)
                    return false;
                break;
            }
            const auto child = probe(childFd);
            if (!child)
                return false;
            if (!relPrefix.empty()) relPrefix.push_back('/');
            relPrefix.append(part);

            const bool isRecorded = nextBoundary < nestedMounts.size()
                && nestedMounts[nextBoundary].relativePath == relPrefix;
            const bool deviceChanged = child->device != prev.device;
            const bool haveMountIds = prev.mountIdMask != 0 && child->mountIdMask != 0
                && prev.mountIdMask == child->mountIdMask;
            const bool mountIdChanged = haveMountIds && child->mountId != prev.mountId;
            const bool transitioned = deviceChanged || mountIdChanged;

            if (isRecorded) {
                const auto &boundary = nestedMounts[nextBoundary];
                if (!muzaiten::fs_identity::devicesMatchPersisted(boundary.device, child->device)
                    || child->inode != boundary.inode)
                    return false;
                if (haveMountIds && !transitioned)
                    return false;
                ++nextBoundary;
            } else {
                if (transitioned)
                    return false;
                if (!haveMountIds) {
                    const bool exactParent = relPrefix == relParent
                        && expectedParentDevice != 0 && expectedParentInode != 0
                        && muzaiten::fs_identity::devicesMatchPersisted(expectedParentDevice, child->device)
                        && child->inode == expectedParentInode;
                    if (!exactParent)
                        unverifiedSurvivingDir = true;
                }
            }

            prev = *child;
            deepestDirDevice = child->device;
            ownedDir = std::move(childFd);
            currentDirFd = ownedDir;
            if (nextSlash == std::string_view::npos) {
                reachedParent = true;
                if (expectedParentDevice != 0 && expectedParentInode != 0
                    && muzaiten::fs_identity::devicesMatchPersisted(expectedParentDevice, child->device)
                    && child->inode == expectedParentInode) {
                    unverifiedSurvivingDir = false;
                }
                break;
            }
            remaining.remove_prefix(nextSlash + 1);
        }
    }

    if (!reachedParent) {
        if (nextBoundary != nestedMounts.size() || unverifiedSurvivingDir)
            return false;
        return expectedParentDevice == 0
            || muzaiten::fs_identity::devicesMatchPersisted(expectedParentDevice, deepestDirDevice);
    }
    if (unverifiedSurvivingDir)
        return false;

    const ScopedFd targetFd(openat(currentDirFd, std::string(fileName).c_str(),
        O_PATH | O_CLOEXEC | O_NOFOLLOW));
    if (!targetFd) {
        if (errno != ENOENT)
            return false;
        if (nextBoundary != nestedMounts.size())
            return false;
        return expectedParentDevice == 0
            || muzaiten::fs_identity::devicesMatchPersisted(expectedParentDevice, deepestDirDevice);
    }

    struct stat targetStat {};
    if (fstat(targetFd, &targetStat) != 0)
        return false;
    const auto target = probe(targetFd);
    if (!target)
        return false;

    const bool isRecordedFile = nextBoundary < nestedMounts.size()
        && nestedMounts[nextBoundary].relativePath == relPath;
    const bool deviceChanged = target->device != prev.device;
    const bool haveMountIds = prev.mountIdMask != 0 && target->mountIdMask != 0
        && prev.mountIdMask == target->mountIdMask;
    const bool mountIdChanged = haveMountIds && target->mountId != prev.mountId;
    const bool transitioned = deviceChanged || mountIdChanged;

    if (isRecordedFile) {
        const auto &boundary = nestedMounts[nextBoundary];
        if (!S_ISREG(targetStat.st_mode)
            || !muzaiten::fs_identity::devicesMatchPersisted(boundary.device, target->device)
            || target->inode != boundary.inode)
            return false;
        if (haveMountIds && !transitioned)
            return false;
        ++nextBoundary;
    } else {
        if (transitioned)
            return false;
        if (!haveMountIds && !matchesExpectedFileWitness(targetStat, before, output))
            return false;
    }

    if (nextBoundary != nestedMounts.size())
        return false;
    return expectedParentDevice == 0
        || muzaiten::fs_identity::devicesMatchPersisted(expectedParentDevice, deepestDirDevice);
}

}

RatingPublicationProof::AudioFrameProbeResult RatingPublicationProof::probeDecodableAudioFrame(
    int fd, const char *filenameHint, std::uint64_t maxBytesRead, int maxAudioPackets)
{
    if (maxAudioPackets <= 0)
        return AudioFrameProbeResult::Inconclusive;
    if (fd < 0)
        return AudioFrameProbeResult::NoDecodableAudio;
    struct stat st {};
    if (fstat(fd, &st) != 0) {
        if (errno == EIO || errno == ESTALE || errno == ENOMEM || errno == EAGAIN)
            return AudioFrameProbeResult::Inconclusive;
        return AudioFrameProbeResult::NoDecodableAudio;
    }
    if (!S_ISREG(st.st_mode) || st.st_size <= 0)
        return AudioFrameProbeResult::NoDecodableAudio;

    const auto fileSize = static_cast<std::int64_t>(st.st_size);
    FdAudioIoState ioState;
    ioState.fd = fd;
    ioState.physicalSize = fileSize;
    ioState.maxBytesRead = maxBytesRead;

    // Skip valid prepended ID3v2 tags in O(1) so large embedded APIC artwork
    // does not force sequential reading before reaching the audio stream.
    std::int64_t pos = 0;
    for (int tagCount = 0; tagCount < 8 && pos + 10 <= fileSize; ++tagCount) {
        std::uint8_t hdr[10]{};
        int ioErr = 0;
        const ssize_t got = preadAt(fd, hdr, sizeof(hdr), pos, ioErr);
        if (got < 0)
            return AudioFrameProbeResult::Inconclusive;
        if (got < 10)
            break;
        if (hdr[0] != 'I' || hdr[1] != 'D' || hdr[2] != '3')
            break;
        const std::uint8_t verMajor = hdr[3];
        const std::uint8_t verMinor = hdr[4];
        const std::uint8_t flags = hdr[5];
        if (verMajor < 2 || verMajor > 4 || verMinor == 0xffu)
            break;
        if ((hdr[6] | hdr[7] | hdr[8] | hdr[9]) >= 0x80u)
            break;
        const std::int64_t bodyLen = (static_cast<std::int64_t>(hdr[6]) << 21)
            | (static_cast<std::int64_t>(hdr[7]) << 14)
            | (static_cast<std::int64_t>(hdr[8]) << 7)
            | static_cast<std::int64_t>(hdr[9]);
        const std::int64_t footerLen = (verMajor == 4 && (flags & 0x10u) != 0) ? 10 : 0;
        const std::int64_t totalLen = 10 + bodyLen + footerLen;
        if (totalLen <= 0 || pos > fileSize - totalLen)
            break;
        pos += totalLen;
    }
    if (pos >= fileSize)
        return AudioFrameProbeResult::NoDecodableAudio;

    // For raw FLAC streams, walk only the 4-byte metadata block headers and
    // present STREAMINFO directly ahead of the raw audio frames, bypassing
    // arbitrarily large PICTURE, PADDING, or comment blocks in O(blocks) I/O.
    bool synthesizedFlacHeader = false;
    if (fileSize - pos >= 42) {
        std::uint8_t magic[4]{};
        int ioErr = 0;
        const ssize_t got = preadAt(fd, magic, sizeof(magic), pos, ioErr);
        if (got < 0)
            return AudioFrameProbeResult::Inconclusive;
        if (got == 4 && magic[0] == 'f' && magic[1] == 'L' && magic[2] == 'a' && magic[3] == 'C') {
            std::int64_t blockPos = pos + 4;
            std::array<std::uint8_t, 42> streamInfoHeader{};
            bool haveStreamInfo = false;
            bool validChain = false;
            for (int blockIdx = 0; blockIdx < 4096 && blockPos + 4 <= fileSize; ++blockIdx) {
                std::uint8_t bh[4]{};
                const ssize_t bhGot = preadAt(fd, bh, sizeof(bh), blockPos, ioErr);
                if (bhGot < 0)
                    return AudioFrameProbeResult::Inconclusive;
                if (bhGot < 4)
                    break;
                const bool isLast = (bh[0] & 0x80u) != 0;
                const std::uint8_t blockType = bh[0] & 0x7fu;
                const std::int64_t blockLen = (static_cast<std::int64_t>(bh[1]) << 16)
                    | (static_cast<std::int64_t>(bh[2]) << 8)
                    | static_cast<std::int64_t>(bh[3]);
                if (blockType == 127u || blockPos + 4 > fileSize - blockLen)
                    break;
                if (blockIdx == 0) {
                    if (blockType != 0u || blockLen != 34)
                        break;
                    streamInfoHeader[0] = 'f';
                    streamInfoHeader[1] = 'L';
                    streamInfoHeader[2] = 'a';
                    streamInfoHeader[3] = 'C';
                    streamInfoHeader[4] = 0x80u;
                    streamInfoHeader[5] = 0x00u;
                    streamInfoHeader[6] = 0x00u;
                    streamInfoHeader[7] = 0x22u;
                    const ssize_t siGot = preadAt(fd, streamInfoHeader.data() + 8, 34, blockPos + 4, ioErr);
                    if (siGot < 0)
                        return AudioFrameProbeResult::Inconclusive;
                    if (siGot != 34)
                        break;
                    haveStreamInfo = true;
                } else if (blockType == 0u) {
                    break;
                }
                blockPos += 4 + blockLen;
                if (isLast) {
                    validChain = haveStreamInfo;
                    break;
                }
            }
            if (validChain) {
                if (blockPos >= fileSize)
                    return AudioFrameProbeResult::NoDecodableAudio;
                // Bound the post-metadata audio window so single-frame FLAC streams
                // with large trailing padding reach parser EOF cleanly while still
                // accommodating maximum-size FLAC frames.
                constexpr std::int64_t maxFlacAudioProbeWindow = 8ll * 1024 * 1024;
                const std::int64_t audioWindow = std::min<std::int64_t>(fileSize - blockPos, maxFlacAudioProbeWindow);
                ioState.prefix = streamInfoHeader;
                ioState.prefixSize = 42;
                ioState.bodyOffset = blockPos;
                ioState.logicalSize = 42 + audioWindow;
                synthesizedFlacHeader = true;
            }
        }
    }
    if (!synthesizedFlacHeader) {
        ioState.prefixSize = 0;
        ioState.bodyOffset = pos;
        ioState.logicalSize = fileSize - pos;
    }

    static std::once_flag quietLogOnce;
    std::call_once(quietLogOnce, [] { av_log_set_level(AV_LOG_QUIET); });

    constexpr int avioBufferSize = 32768;
    auto *avioBuffer = static_cast<std::uint8_t *>(av_malloc(avioBufferSize));
    if (!avioBuffer)
        return AudioFrameProbeResult::Inconclusive;

    AVIOContext *avioCtx = avio_alloc_context(
        avioBuffer, avioBufferSize, /*write_flag=*/0, &ioState,
        &readFdAudioPacket, nullptr, &seekFdAudioPacket);
    if (!avioCtx) {
        av_free(avioBuffer);
        return AudioFrameProbeResult::Inconclusive;
    }
    AVFormatContext *fmtCtx = avformat_alloc_context();
    AVCodecContext *codecCtx = nullptr;
    AVPacket *packet = nullptr;
    AVFrame *frame = nullptr;
    struct AvCleanup {
        AVFrame *&frame;
        AVPacket *&packet;
        AVCodecContext *&codecCtx;
        AVFormatContext *&fmtCtx;
        AVIOContext *&avioCtx;
        ~AvCleanup()
        {
            av_frame_free(&frame);
            av_packet_free(&packet);
            avcodec_free_context(&codecCtx);
            if (fmtCtx)
                avformat_close_input(&fmtCtx);
            if (avioCtx) {
                av_freep(&avioCtx->buffer);
                avio_context_free(&avioCtx);
            }
        }
    } cleanup{frame, packet, codecCtx, fmtCtx, avioCtx};
    if (!fmtCtx)
        return AudioFrameProbeResult::Inconclusive;

    fmtCtx->pb = avioCtx;
    fmtCtx->flags |= AVFMT_FLAG_CUSTOM_IO;
    fmtCtx->probesize = 1024 * 1024;
    fmtCtx->max_analyze_duration = 2 * AV_TIME_BASE;

    const auto classifyError = [&](int rc) {
        if (ioState.ioError != 0 || ioState.budgetExhausted || rc == AVERROR(ENOMEM))
            return AudioFrameProbeResult::Inconclusive;
        return AudioFrameProbeResult::NoDecodableAudio;
    };

    const char *hint = (filenameHint && filenameHint[0] != '\0') ? filenameHint : nullptr;
    const int openRc = avformat_open_input(&fmtCtx, hint, nullptr, nullptr);
    if (openRc < 0)
        return classifyError(openRc);

    // Discard attached pictures and known non-audio streams before probing
    // stream info so embedded artwork is not decoded during header analysis.
    for (unsigned int i = 0; i < fmtCtx->nb_streams; ++i) {
        AVStream *s = fmtCtx->streams[i];
        if (!s) continue;
        const bool attachedPic = (s->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0;
        const bool nonAudio = s->codecpar
            && s->codecpar->codec_type != AVMEDIA_TYPE_AUDIO
            && s->codecpar->codec_type != AVMEDIA_TYPE_UNKNOWN;
        if (attachedPic || nonAudio)
            s->discard = AVDISCARD_ALL;
    }

    const int infoRc = avformat_find_stream_info(fmtCtx, nullptr);
    if (infoRc < 0)
        return classifyError(infoRc);

    const AVCodec *decoder = nullptr;
    const int streamIndex = av_find_best_stream(fmtCtx, AVMEDIA_TYPE_AUDIO, -1, -1, &decoder, 0);
    if (streamIndex == AVERROR_DECODER_NOT_FOUND)
        return AudioFrameProbeResult::Inconclusive;
    if (streamIndex < 0 || !decoder)
        return classifyError(streamIndex);

    for (unsigned int i = 0; i < fmtCtx->nb_streams; ++i) {
        if (i != static_cast<unsigned int>(streamIndex) && fmtCtx->streams[i])
            fmtCtx->streams[i]->discard = AVDISCARD_ALL;
    }

    const AVStream *stream = fmtCtx->streams[streamIndex];
    if (!stream || !stream->codecpar
        || stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO
        || stream->codecpar->sample_rate <= 0
        || stream->codecpar->ch_layout.nb_channels <= 0)
        return classifyError(0);

    codecCtx = avcodec_alloc_context3(decoder);
    if (!codecCtx)
        return AudioFrameProbeResult::Inconclusive;
    const int paramRc = avcodec_parameters_to_context(codecCtx, stream->codecpar);
    if (paramRc < 0)
        return classifyError(paramRc);
    codecCtx->thread_count = 1;
    const int codecRc = avcodec_open2(codecCtx, decoder, nullptr);
    if (codecRc < 0)
        return classifyError(codecRc);

    packet = av_packet_alloc();
    frame = av_frame_alloc();
    if (!packet || !frame)
        return AudioFrameProbeResult::Inconclusive;

    const auto drainAudioFrame = [&](bool &oom) -> bool {
        for (;;) {
            const int recv = avcodec_receive_frame(codecCtx, frame);
            if (recv == 0) {
                const bool valid = frame->nb_samples > 0
                    && frame->sample_rate > 0
                    && frame->ch_layout.nb_channels > 0;
                av_frame_unref(frame);
                if (valid)
                    return true;
                continue;
            }
            if (recv == AVERROR(ENOMEM))
                oom = true;
            break;
        }
        return false;
    };

    const int maxReadPackets = maxAudioPackets > (std::numeric_limits<int>::max() / 4)
        ? std::numeric_limits<int>::max()
        : std::max(4096, maxAudioPackets * 4);
    int readPackets = 0;
    int audioPackets = 0;
    int lastReadRc = 0;
    bool reachedEof = false;
    bool drainOom = false;
    while (readPackets < maxReadPackets && audioPackets < maxAudioPackets) {
        lastReadRc = av_read_frame(fmtCtx, packet);
        if (lastReadRc < 0) {
            if (lastReadRc == AVERROR_EOF)
                reachedEof = true;
            break;
        }
        ++readPackets;
        if (packet->stream_index != streamIndex) {
            av_packet_unref(packet);
            continue;
        }
        ++audioPackets;
        const int sendRc = avcodec_send_packet(codecCtx, packet);
        av_packet_unref(packet);
        if (sendRc == AVERROR(ENOMEM))
            return AudioFrameProbeResult::Inconclusive;
        if (sendRc == 0 && drainAudioFrame(drainOom))
            return AudioFrameProbeResult::Decodable;
        if (drainOom)
            return AudioFrameProbeResult::Inconclusive;
    }
    if (audioPackets > 0) {
        const int flushRc = avcodec_send_packet(codecCtx, nullptr);
        if (flushRc == AVERROR(ENOMEM))
            return AudioFrameProbeResult::Inconclusive;
        if (flushRc == 0 && drainAudioFrame(drainOom))
            return AudioFrameProbeResult::Decodable;
        if (drainOom)
            return AudioFrameProbeResult::Inconclusive;
    }
    if (ioState.ioError != 0 || ioState.budgetExhausted || lastReadRc == AVERROR(ENOMEM))
        return AudioFrameProbeResult::Inconclusive;
    if (!reachedEof && lastReadRc == 0)
        return AudioFrameProbeResult::Inconclusive;
    return AudioFrameProbeResult::NoDecodableAudio;
}

bool RatingPublicationProof::hasDecodableAudioFrame(int fd, const char *filenameHint)
{
    return probeDecodableAudioFrame(fd, filenameHint) == AudioFrameProbeResult::Decodable;
}

bool RatingPublicationProof::verifyAnchoredParent(
    std::string_view rootPath, std::string_view sourcePath,
    std::uint64_t expectedParentDevice, std::uint64_t expectedParentInode)
{
    if (rootPath.empty() || rootPath.front() != '/')
        return false;
    const std::string relPath = relativePathUnderRoot(rootPath, sourcePath);
    if (relPath.empty())
        return false;
    ScopedFd currentFd(openAnchoredFolder(std::string(rootPath)));
    struct stat rootStat {};
    if (!currentFd || fstat(currentFd, &rootStat) != 0 || !S_ISDIR(rootStat.st_mode))
        return false;

    struct stat parentStat = rootStat;
    const auto slash = relPath.rfind('/');
    if (slash != std::string::npos && slash > 0) {
        std::string_view remaining(relPath.data(), slash);
        while (!remaining.empty()) {
            const auto nextSlash = remaining.find('/');
            const auto part = remaining.substr(0, nextSlash);
            if (part.empty() || part == "." || part == "..")
                return false;
            const std::string component(part);
            ScopedFd childFd(openat(currentFd, component.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            if (!childFd || fstat(childFd, &parentStat) != 0 || !S_ISDIR(parentStat.st_mode))
                return false;
            currentFd = std::move(childFd);
            if (nextSlash == std::string_view::npos) break;
            remaining.remove_prefix(nextSlash + 1);
        }
    }
    if (expectedParentDevice != 0 && expectedParentInode != 0
        && (!muzaiten::fs_identity::devicesMatchPersisted(
                expectedParentDevice, static_cast<std::uint64_t>(parentStat.st_dev))
            || static_cast<std::uint64_t>(parentStat.st_ino) != expectedParentInode))
        return false;

    const ScopedFd confirmRoot(openAnchoredFolder(std::string(rootPath)));
    struct stat confirmStat {};
    return confirmRoot && fstat(confirmRoot, &confirmStat) == 0 && S_ISDIR(confirmStat.st_mode)
        && confirmStat.st_dev == rootStat.st_dev
        && confirmStat.st_ino == rootStat.st_ino;
}

std::optional<std::vector<RatingPublicationProof::NestedMount>> RatingPublicationProof::observeNestedMounts(
    std::string_view rootPath, std::string_view sourcePath,
    std::uint64_t expectedParentDevice, std::uint64_t expectedParentInode,
    DirectoryMountStatFn statDir)
{
    if (rootPath.empty() || rootPath.front() != '/')
        return {};
    const std::string relPath = relativePathUnderRoot(rootPath, sourcePath);
    if (relPath.empty())
        return {};
    const auto probe = statDir ? statDir : &statPathMount;
    const auto slash = relPath.rfind('/');
    if (slash == 0)
        return {};
    const std::string_view relParent = (slash != std::string::npos)
        ? std::string_view(relPath.data(), slash)
        : std::string_view{};
    const std::string_view fileName = (slash != std::string::npos)
        ? std::string_view(relPath.data() + slash + 1, relPath.size() - slash - 1)
        : std::string_view(relPath);
    if (fileName.empty() || fileName == "." || fileName == ".." || fileName.find('/') != std::string_view::npos)
        return {};

    ScopedFd currentFd(openAnchoredFolder(std::string(rootPath)));
    if (!currentFd) return {};
    const auto rootInfo = probe(currentFd);
    if (!rootInfo || rootInfo->mountIdMask == 0) return {};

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
        const auto child = probe(childFd);
        if (!child || child->mountIdMask == 0 || child->mountIdMask != prev.mountIdMask)
            return {};

        if (!relPrefix.empty()) relPrefix.push_back('/');
        relPrefix.append(part);

        const bool deviceChanged = child->device != prev.device;
        const bool mountIdChanged = child->mountId != prev.mountId;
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

    const ScopedFd targetFd(openat(currentFd, std::string(fileName).c_str(),
        O_PATH | O_CLOEXEC | O_NOFOLLOW));
    if (!targetFd) return {};
    struct stat targetStat {};
    if (fstat(targetFd, &targetStat) != 0 || !S_ISREG(targetStat.st_mode))
        return {};
    const auto targetInfo = probe(targetFd);
    if (!targetInfo || targetInfo->mountIdMask == 0 || targetInfo->mountIdMask != prev.mountIdMask)
        return {};
    if (targetInfo->device != prev.device || targetInfo->mountId != prev.mountId) {
        if (boundaries.size() >= maxNestedMounts) return {};
        boundaries.push_back({relPath, targetInfo->device, targetInfo->inode});
    }

    const ScopedFd confirmRoot(openAnchoredFolder(std::string(rootPath)));
    if (!confirmRoot) return {};
    const auto confirmInfo = probe(confirmRoot);
    if (!confirmInfo
        || confirmInfo->device != rootInfo->device
        || confirmInfo->inode != rootInfo->inode
        || confirmInfo->mountIdMask != rootInfo->mountIdMask
        || confirmInfo->mountId != rootInfo->mountId)
        return {};

    return boundaries;
}

namespace {

std::optional<RatingLiveEntryWitness> observeLiveEntry(int dirFd, const char *name)
{
    struct stat st {};
    if (fstatat(dirFd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT || errno == ENOTDIR)
            return RatingLiveEntryWitness{};
        return {};
    }
    if (S_ISREG(st.st_mode)) {
        return RatingLiveEntryWitness{
            RatingLiveEntryWitness::Kind::RegularFile,
            scanReadWitness(st),
            static_cast<std::uint64_t>(st.st_dev),
            static_cast<std::uint64_t>(st.st_ino),
        };
    }
    return RatingLiveEntryWitness{
        RatingLiveEntryWitness::Kind::NonRegular,
        std::nullopt,
        static_cast<std::uint64_t>(st.st_dev),
        static_cast<std::uint64_t>(st.st_ino),
    };
}

bool sameObjectWitness(const std::optional<ScanReadWitness> &actual, const ScanReadWitness &expected)
{
    return scanWitnessSameObjectPersisted(actual, expected);
}

}

std::optional<RatingConflictWitness> RatingPublicationProof::observeConflictWitness(std::string_view rootPath) const
{
    const auto [folder, fileName] = splitLocator(sourcePath);
    if (folder.empty() || fileName.empty())
        return {};

    RatingConflictWitness snapshot;
    snapshot.sideObserved = !sideName.empty();

    const std::string relPath = (!rootPath.empty() && rootPath.front() == '/')
        ? relativePathUnderRoot(rootPath, sourcePath)
        : std::string{};
    const bool useRoot = !relPath.empty();
    const auto slash = relPath.rfind('/');
    const std::string relParent = (slash != std::string::npos && slash > 0)
        ? relPath.substr(0, slash)
        : std::string{};

    ScopedFd rootFd;
    struct stat rootStat {};
    ScopedFd ownedParent;
    int parentFd = -1;

    if (useRoot) {
        rootFd = ScopedFd(openAnchoredFolder(std::string(rootPath)));
        if (!rootFd || fstat(rootFd, &rootStat) != 0 || !S_ISDIR(rootStat.st_mode))
            return {};
        if (relParent.empty()) {
            parentFd = rootFd;
        } else {
            ownedParent = ScopedFd(openRelative(rootFd, relParent, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
            if (!ownedParent) {
                if (errno != ENOENT && errno != ENOTDIR)
                    return {};
                const ScopedFd confirmRoot(openAnchoredFolder(std::string(rootPath)));
                struct stat confirmStat {};
                if (!confirmRoot || fstat(confirmRoot, &confirmStat) != 0
                    || confirmStat.st_dev != rootStat.st_dev || confirmStat.st_ino != rootStat.st_ino)
                    return {};
                return snapshot;
            }
            parentFd = ownedParent;
        }
    } else {
        ownedParent = ScopedFd(openAnchoredFolder(folder));
        if (!ownedParent) {
            if (errno != ENOENT && errno != ENOTDIR)
                return {};
            return snapshot;
        }
        parentFd = ownedParent;
    }

    struct stat parentStat {};
    if (fstat(parentFd, &parentStat) != 0 || !S_ISDIR(parentStat.st_mode))
        return {};
    snapshot.parentPresent = true;
    snapshot.parentDevice = static_cast<std::uint64_t>(parentStat.st_dev);
    snapshot.parentInode = static_cast<std::uint64_t>(parentStat.st_ino);

    const auto target = observeLiveEntry(parentFd, fileName.c_str());
    if (!target)
        return {};
    snapshot.target = *target;

    if (!sideName.empty()) {
        const auto sideEntry = observeLiveEntry(parentFd, sideName.c_str());
        if (!sideEntry)
            return {};
        snapshot.sideEntry = *sideEntry;
        if (sideEntry->kind != RatingLiveEntryWitness::Kind::Absent) {
            const ScopedFd sideFd(openat(parentFd, sideName.c_str(),
                O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
            if (!sideFd) {
                if (errno != ENOTDIR && errno != ELOOP)
                    return {};
            } else {
                struct stat sideStat {};
                if (fstat(sideFd, &sideStat) != 0 || !S_ISDIR(sideStat.st_mode)
                    || static_cast<std::uint64_t>(sideStat.st_dev) != sideEntry->device
                    || static_cast<std::uint64_t>(sideStat.st_ino) != sideEntry->inode)
                    return {};
                snapshot.sidePresent = true;
                snapshot.sideDevice = static_cast<std::uint64_t>(sideStat.st_dev);
                snapshot.sideInode = static_cast<std::uint64_t>(sideStat.st_ino);
                snapshot.sideMode = static_cast<std::uint32_t>(sideStat.st_mode & 0777u);
                snapshot.sideUid = static_cast<std::uint32_t>(sideStat.st_uid);
                const auto original = observeLiveEntry(sideFd, "original");
                const auto staged = observeLiveEntry(sideFd, "output");
                if (!original || !staged)
                    return {};
                snapshot.original = *original;
                snapshot.stagedOutput = *staged;
            }
        }
    }

    if (useRoot) {
        const ScopedFd confirmRoot(openAnchoredFolder(std::string(rootPath)));
        struct stat confirmStat {};
        if (!confirmRoot || fstat(confirmRoot, &confirmStat) != 0
            || confirmStat.st_dev != rootStat.st_dev || confirmStat.st_ino != rootStat.st_ino)
            return {};
        if (!relParent.empty()) {
            const ScopedFd confirmParent(openRelative(confirmRoot, relParent, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
            struct stat confirmParentStat {};
            if (!confirmParent || fstat(confirmParent, &confirmParentStat) != 0
                || confirmParentStat.st_dev != parentStat.st_dev || confirmParentStat.st_ino != parentStat.st_ino)
                return {};
        }
    } else {
        const ScopedFd confirmParent(openAnchoredFolder(folder));
        struct stat confirmStat {};
        if (!confirmParent || fstat(confirmParent, &confirmStat) != 0
            || confirmStat.st_dev != parentStat.st_dev || confirmStat.st_ino != parentStat.st_ino)
            return {};
    }
    return snapshot;
}

bool RatingPublicationProof::matchesIntactLayout(const RatingConflictWitness &live) const
{
    if (!live.parentPresent
        || !muzaiten::fs_identity::devicesMatchPersisted(parentDevice, live.parentDevice)
        || live.parentInode != parentInode)
        return false;
    if (sideName.empty()) {
        return live.target.kind == RatingLiveEntryWitness::Kind::RegularFile
            && scanWitnessMatchesPersisted(before, live.target.file);
    }
    if (!live.sidePresent || live.sideDevice != live.parentDevice || live.sideInode != sideInode
        || live.sideUid != static_cast<std::uint32_t>(geteuid()) || live.sideMode != 0700u)
        return false;
    const bool intactPublished = live.target.kind == RatingLiveEntryWitness::Kind::RegularFile
        && sameObjectWitness(live.target.file, output)
        && live.stagedOutput.kind == RatingLiveEntryWitness::Kind::Absent
        && live.original.kind == RatingLiveEntryWitness::Kind::RegularFile
        && sameObjectWitness(live.original.file, before);
    const bool intactUnchanged = live.target.kind == RatingLiveEntryWitness::Kind::RegularFile
        && sameObjectWitness(live.target.file, before)
        && live.original.kind == RatingLiveEntryWitness::Kind::Absent
        && live.stagedOutput.kind == RatingLiveEntryWitness::Kind::RegularFile
        && scanWitnessMatchesPersisted(output, live.stagedOutput.file);
    return intactPublished || intactUnchanged;
}

bool RatingPublicationProof::scanRootReachable(std::string_view rootPath,
    std::string_view expectedRootDevice, std::string_view expectedRootInode,
    std::span<const std::pair<std::string, std::string>> confirmedRoots,
    DirectoryMountStatFn statNode) const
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
        rootIdentityMatched = muzaiten::fs_identity::deviceStringsMatchPersisted(expectedRootDevice, currentDevice)
            && currentInode == expectedRootInode;
    } else if (relParent.empty() && !relPath.empty() && parentDevice != 0 && parentInode != 0) {
        rootIdentityMatched = muzaiten::fs_identity::devicesMatchPersisted(
            parentDevice, static_cast<std::uint64_t>(rootStat.st_dev))
            && static_cast<std::uint64_t>(rootStat.st_ino) == parentInode;
    }

    const bool hasNestedBoundary = !relPath.empty()
        && (!nestedMountsObserved || !nestedMounts.empty()
            || (!relParent.empty() && parentDevice != 0
                && !muzaiten::fs_identity::devicesMatchPersisted(
                    parentDevice, static_cast<std::uint64_t>(rootStat.st_dev))));

    if (rootIdentityMatched) {
        if (!relPath.empty())
            return pathVolumesReachable(rootFd, rootStat.st_dev, relPath, relParent,
                parentDevice, parentInode, before, output, nestedMountsObserved, nestedMounts, statNode);
        return true;
    }

    for (const auto &[dev, ino] : confirmedRoots) {
        if (!dev.empty() && !ino.empty()
            && muzaiten::fs_identity::deviceStringsMatchPersisted(dev, currentDevice)
            && ino == currentInode) {
            if (!relPath.empty()) {
                if (!hasExpectedRoot && hasNestedBoundary)
                    return pathVolumesReachable(rootFd, rootStat.st_dev, relPath, relParent,
                        parentDevice, parentInode, before, output, nestedMountsObserved, nestedMounts, statNode);
                if (hasUnexpectedLiveMount(rootFd, relPath, relParent, parentDevice, parentInode,
                        before, output, nestedMounts, statNode))
                    return false;
            }
            return true;
        }
    }
    ScopedFd anchoredParentFd;
    const auto anchored = findAnchoredTargetOrParent(rootFd, relPath, relParent,
        parentDevice, parentInode, before, output, anchoredParentFd);
    if (anchored == AnchoredMatch::Target) {
        if (relPath.empty() || !nestedMountsObserved || nestedMounts.empty()
            || nestedMounts.back().relativePath != relPath)
            return true;
        return pathVolumesReachable(rootFd, rootStat.st_dev, relPath, relParent,
            parentDevice, parentInode, before, output, nestedMountsObserved, nestedMounts, statNode);
    }
    if (anchored == AnchoredMatch::Parent) {
        const std::string_view fileName = std::string_view(relPath).substr(relParent.size() + 1);
        return leafReachableFromAnchoredParent(anchoredParentFd, relPath, fileName,
            before, output, nestedMountsObserved, nestedMounts, statNode);
    }
    if (!hasExpectedRoot && hasNestedBoundary)
        return pathVolumesReachable(rootFd, rootStat.st_dev, relPath, relParent,
            parentDevice, parentInode, before, output, nestedMountsObserved, nestedMounts, statNode);
    return rootContainsAudioFile(rootFd);
}

}
