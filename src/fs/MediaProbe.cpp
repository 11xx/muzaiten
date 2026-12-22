#include "fs/MediaProbe.h"

#include "native/Fs.h"
#include "native/Utf8.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <fcntl.h>
#include <linux/btrfs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <unistd.h>

namespace MediaProbe {
namespace {

constexpr unsigned long kTmpfsMagic = 0x01021994UL;
constexpr unsigned long kRamfsMagic = 0x858458F6UL;
constexpr unsigned long kHugetlbfsMagic = 0x958458F6UL;
constexpr unsigned long kBtrfsMagic = 0x9123683EUL;

std::mutex testHooksMutex;
std::optional<ProbeHooksForTesting> testHooks;

struct ProbeContext {
    std::string sysfsRoot = "/sys";
    std::string mountInfoPath = "/proc/self/mountinfo";
    std::function<bool(const std::string &, struct stat *)> statFn;
    std::function<bool(const std::string &, unsigned long *)> fsTypeFn;
    std::function<std::string(const std::string &)> btrfsUuidFn;
};

std::string cleanPosixPath(std::string_view raw)
{
    if (raw.empty()) {
        return {};
    }
    std::filesystem::path p(raw);
    std::string normalized = p.lexically_normal().string();
    while (normalized.size() > 1 && normalized.back() == '/') {
        normalized.pop_back();
    }
    return normalized;
}

std::string absoluteCleanPath(std::string_view raw)
{
    if (raw.empty()) {
        return {};
    }
    std::error_code ec;
    std::filesystem::path abs = std::filesystem::absolute(std::filesystem::path(raw), ec);
    if (ec) {
        return cleanPosixPath(raw);
    }
    return cleanPosixPath(abs.string());
}

bool defaultStat(const std::string &path, struct stat *out)
{
    return ::stat(path.c_str(), out) == 0;
}

bool defaultFsType(const std::string &path, unsigned long *out)
{
    struct statfs fs {};
    if (::statfs(path.c_str(), &fs) != 0) {
        return false;
    }
    *out = static_cast<unsigned long>(fs.f_type);
    return true;
}

std::string formatUuid(const std::uint8_t (&id)[16])
{
    char buf[37]{};
    std::snprintf(buf, sizeof(buf),
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        id[0], id[1], id[2], id[3],
        id[4], id[5],
        id[6], id[7],
        id[8], id[9],
        id[10], id[11], id[12], id[13], id[14], id[15]);
    return std::string(buf);
}

std::string defaultBtrfsUuid(const std::string &path)
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return {};
    }
    struct btrfs_ioctl_fs_info_args info {};
    const int rc = ::ioctl(fd, BTRFS_IOC_FS_INFO, &info);
    ::close(fd);
    if (rc != 0) {
        return {};
    }
    std::uint8_t fsid[16]{};
    for (int i = 0; i < 16; ++i) {
        fsid[i] = static_cast<std::uint8_t>(info.fsid[i]);
    }
    return formatUuid(fsid);
}

ProbeContext currentContext()
{
    ProbeContext ctx;
    std::lock_guard lock(testHooksMutex);
    if (testHooks) {
        if (!testHooks->sysfsRoot.isEmpty()) {
            ctx.sysfsRoot = testHooks->sysfsRoot.toUtf8().toStdString();
        }
        if (!testHooks->mountInfoPath.isEmpty()) {
            ctx.mountInfoPath = testHooks->mountInfoPath.toUtf8().toStdString();
        }
        if (testHooks->statFn) {
            auto fn = testHooks->statFn;
            ctx.statFn = [fn](const std::string &p, struct stat *out) {
                return fn(QString::fromUtf8(p.data(), static_cast<qsizetype>(p.size())), out);
            };
        }
        if (testHooks->fsTypeFn) {
            auto fn = testHooks->fsTypeFn;
            ctx.fsTypeFn = [fn](const std::string &p, unsigned long *out) {
                return fn(QString::fromUtf8(p.data(), static_cast<qsizetype>(p.size())), out);
            };
        }
        if (testHooks->btrfsUuidFn) {
            auto fn = testHooks->btrfsUuidFn;
            ctx.btrfsUuidFn = [fn](const std::string &p) {
                return fn(QString::fromUtf8(p.data(), static_cast<qsizetype>(p.size()))).toUtf8().toStdString();
            };
        }
    }
    if (!ctx.statFn) {
        ctx.statFn = defaultStat;
    }
    if (!ctx.fsTypeFn) {
        ctx.fsTypeFn = defaultFsType;
    }
    if (!ctx.btrfsUuidFn) {
        ctx.btrfsUuidFn = defaultBtrfsUuid;
    }
    return ctx;
}

bool isNetworkFsType(unsigned long fType) noexcept
{
    // f_type magics from statfs(2). FUSE counts as network: the dominant
    // FUSE mounts for music libraries (sshfs, rclone, davfs) are remote,
    // and misclassifying a local FUSE overlay only costs a conservative
    // starting parallelism that the adaptive gate raises again.
    switch (static_cast<unsigned int>(fType)) {
    case 0x6969U:      // NFS_SUPER_MAGIC
    case 0x517BU:      // SMB_SUPER_MAGIC
    case 0xFE534D42U:  // SMB2_MAGIC_NUMBER
    case 0xFF534D42U:  // CIFS_SUPER_MAGIC
    case 0x01021997U:  // V9FS_MAGIC
    case 0x65735546U:  // FUSE_SUPER_MAGIC
    case 0x73757245U:  // CODA_SUPER_MAGIC
    case 0x47504653U:  // GPFS
    case 0x013111A8U:  // IBRIX
    case 0x0BD00BD0U:  // LUSTRE
    case 0xFF534D53U:  // SMB3
        return true;
    default:
        return false;
    }
}

bool isMemoryFsType(unsigned long fType) noexcept
{
    return fType == kTmpfsMagic || fType == kRamfsMagic || fType == kHugetlbfsMagic;
}

std::string unescapeMountInfoField(std::string_view raw)
{
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 3 < raw.size()
            && raw[i + 1] >= '0' && raw[i + 1] <= '7'
            && raw[i + 2] >= '0' && raw[i + 2] <= '7'
            && raw[i + 3] >= '0' && raw[i + 3] <= '7') {
            const int value = ((raw[i + 1] - '0') << 6)
                | ((raw[i + 2] - '0') << 3)
                | (raw[i + 3] - '0');
            out.push_back(static_cast<char>(value));
            i += 3;
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

struct MountInfoEntry {
    std::string mountPoint;
    std::string fsType;
    std::string source;
    std::string superOptions;
};

bool pathMatchesMountPoint(std::string_view path, std::string_view mountPoint) noexcept
{
    if (mountPoint.empty()) {
        return false;
    }
    if (mountPoint == "/") {
        return !path.empty() && path.front() == '/';
    }
    return path == mountPoint
        || (path.size() > mountPoint.size() && path.starts_with(mountPoint) && path[mountPoint.size()] == '/');
}

std::optional<MountInfoEntry> findMountInfoForDevice(
    const std::string &mountInfoPath, unsigned int devMajor, unsigned int devMinor, const std::string &path)
{
    const auto content = muzaiten::native::readFileText(mountInfoPath, 8 * 1024 * 1024);
    if (!content) {
        return std::nullopt;
    }
    const std::string wantedDev = std::to_string(devMajor) + ":" + std::to_string(devMinor);
    const std::string cleanPath = absoluteCleanPath(path);

    std::optional<MountInfoEntry> bestMatch;
    std::size_t bestPrefixLen = 0;
    bool haveBest = false;
    std::optional<MountInfoEntry> firstMatch;

    for (const std::string_view rawLine : muzaiten::native::split(*content, '\n', false)) {
        const std::string_view line = muzaiten::native::trim(rawLine);
        if (line.empty()) {
            continue;
        }
        const std::size_t sep = line.find(" - ");
        if (sep == std::string_view::npos) {
            continue;
        }
        const auto pre = muzaiten::native::split(line.substr(0, sep), ' ', true);
        const auto post = muzaiten::native::split(line.substr(sep + 3), ' ', true);
        if (pre.size() < 5 || post.size() < 3) {
            continue;
        }
        if (pre[2] != wantedDev) {
            continue;
        }
        MountInfoEntry entry;
        entry.mountPoint = unescapeMountInfoField(pre[4]);
        entry.fsType = std::string(post[0]);
        entry.source = unescapeMountInfoField(post[1]);
        entry.superOptions = unescapeMountInfoField(post[2]);
        if (!firstMatch) {
            firstMatch = entry;
        }
        const std::string cleanMount = cleanPosixPath(entry.mountPoint);
        if (pathMatchesMountPoint(cleanPath, cleanMount) && (!haveBest || cleanMount.size() > bestPrefixLen)) {
            bestPrefixLen = cleanMount.size();
            haveBest = true;
            bestMatch = std::move(entry);
        }
    }
    return bestMatch ? bestMatch : firstMatch;
}

std::optional<bool> probeSysfsBlockDir(const std::string &path, std::unordered_set<std::string> &visited, int depth)
{
    if (depth > 8 || path.empty()) {
        return std::nullopt;
    }
    std::error_code ec;
    const std::filesystem::path canonical = std::filesystem::canonical(std::filesystem::path(path), ec);
    if (ec || canonical.empty()) {
        return std::nullopt;
    }
    std::string devDir = canonical.string();
    if (!visited.insert(devDir).second) {
        return std::nullopt;
    }

    for (int level = 0; level < 2 && !devDir.empty(); ++level) {
        bool sawNonRotationalSlave = false;
        const std::filesystem::path slavesDir = std::filesystem::path(devDir) / "slaves";
        if (std::filesystem::is_directory(slavesDir, ec)) {
            for (const auto &slave : std::filesystem::directory_iterator(slavesDir, ec)) {
                const auto slaveRotational = probeSysfsBlockDir(slave.path().string(), visited, depth + 1);
                if (slaveRotational.has_value()) {
                    if (*slaveRotational) {
                        return true;
                    }
                    sawNonRotationalSlave = true;
                }
            }
        }

        const std::filesystem::path flagPath = std::filesystem::path(devDir) / "queue" / "rotational";
        if (const auto rawFlag = muzaiten::native::readFileText(flagPath, 64)) {
            const std::string_view text = muzaiten::native::trim(*rawFlag);
            if (text == "1") {
                return true;
            }
            if (text == "0") {
                return false;
            }
        }
        if (sawNonRotationalSlave) {
            return false;
        }
        const std::filesystem::path parent = std::filesystem::path(devDir).parent_path();
        if (parent.string() == devDir) {
            break;
        }
        devDir = parent.string(); // partition -> parent disk
    }
    return std::nullopt;
}

std::optional<bool> probeBlockDev(unsigned int devMajor, unsigned int devMinor,
                                  const ProbeContext &ctx, std::unordered_set<std::string> &visited)
{
    const std::string devLink = ctx.sysfsRoot + "/dev/block/"
        + std::to_string(devMajor) + ":" + std::to_string(devMinor);
    return probeSysfsBlockDir(devLink, visited, 0);
}

std::vector<std::string> overlayBackingDirs(std::string_view superOptions)
{
    std::vector<std::string> dirs;
    for (const std::string_view opt : muzaiten::native::split(superOptions, ',', false)) {
        if (opt.starts_with("upperdir=")) {
            const std::string_view dir = opt.substr(9);
            if (!dir.empty()) {
                dirs.emplace_back(dir);
            }
        } else if (opt.starts_with("lowerdir=")) {
            const std::string_view raw = opt.substr(9);
            std::string current;
            for (std::size_t i = 0; i < raw.size(); ++i) {
                if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == ':') {
                    current.push_back(':');
                    ++i;
                } else if (raw[i] == ':') {
                    if (!current.empty()) {
                        dirs.push_back(std::move(current));
                        current.clear();
                    }
                } else {
                    current.push_back(raw[i]);
                }
            }
            if (!current.empty()) {
                dirs.push_back(std::move(current));
            }
        }
    }
    return dirs;
}

Class classifyWithContext(const std::string &path, const ProbeContext &ctx, int depth)
{
    unsigned long fType = 0;
    const bool haveFsType = ctx.fsTypeFn(path, &fType);
    if (haveFsType && isNetworkFsType(fType)) {
        return Class::Network;
    }

    struct stat st {};
    if (!ctx.statFn(path, &st)) {
        return Class::Fast;
    }

    const unsigned int devMajor = major(st.st_dev);
    const unsigned int devMinor = minor(st.st_dev);
    std::unordered_set<std::string> visited;

    if (devMajor != 0) {
        const auto rotational = probeBlockDev(devMajor, devMinor, ctx, visited);
        return (rotational && *rotational) ? Class::Rotational : Class::Fast;
    }

    // Anonymous kernel device (major == 0): tmpfs/ramfs are fast in-memory
    // mounts; Btrfs, overlayfs, and ZFS need backing-device resolution so
    // spinning HDDs are not misclassified as Fast.
    if (haveFsType && isMemoryFsType(fType)) {
        return Class::Fast;
    }

    if (haveFsType && fType == kBtrfsMagic) {
        const std::string uuid = ctx.btrfsUuidFn(path);
        if (!uuid.empty()) {
            const std::filesystem::path devicesDir = std::filesystem::path(ctx.sysfsRoot)
                / "fs" / "btrfs" / uuid / "devices";
            std::error_code ec;
            if (std::filesystem::is_directory(devicesDir, ec)) {
                bool sawNonRotational = false;
                for (const auto &dev : std::filesystem::directory_iterator(devicesDir, ec)) {
                    const auto rotational = probeSysfsBlockDir(dev.path().string(), visited, 0);
                    if (rotational.has_value()) {
                        if (*rotational) {
                            return Class::Rotational;
                        }
                        sawNonRotational = true;
                    }
                }
                if (sawNonRotational) {
                    return Class::Fast;
                }
            }
        }
    }

    if (const auto mount = findMountInfoForDevice(ctx.mountInfoPath, devMajor, devMinor, path)) {
        if (mount->fsType == "overlay" && depth < 4) {
            bool sawFast = false;
            for (const std::string &backing : overlayBackingDirs(mount->superOptions)) {
                const Class sub = classifyWithContext(backing, ctx, depth + 1);
                if (sub == Class::Network) {
                    return Class::Network;
                }
                if (sub == Class::Rotational) {
                    return Class::Rotational;
                }
                sawFast = true;
            }
            if (sawFast) {
                return Class::Fast;
            }
        } else if (mount->source.starts_with("/dev/")) {
            struct stat devSt {};
            if (ctx.statFn(mount->source, &devSt) && S_ISBLK(devSt.st_mode)) {
                const auto rotational = probeBlockDev(major(devSt.st_rdev), minor(devSt.st_rdev), ctx, visited);
                if (rotational.has_value()) {
                    return *rotational ? Class::Rotational : Class::Fast;
                }
            }
        }
    }

    // Conservative fallback for unresolved anonymous non-memory filesystems
    // (such as ZFS pools or restricted mounts): start seek-sensitive and let
    // the adaptive gate raise parallelism if IO proves fast.
    return Class::Rotational;
}

} // namespace

Class classify(std::string_view path)
{
    return classifyWithContext(std::string(path), currentContext(), 0);
}

Class classify(const QString &path)
{
    return classifyWithContext(path.toUtf8().toStdString(), currentContext(), 0);
}

bool seekSensitive(Class value)
{
    return value == Class::Rotational || value == Class::Network;
}

std::string_view nameView(Class value)
{
    switch (value) {
    case Class::Fast:
        return "fast";
    case Class::Rotational:
        return "rotational";
    case Class::Network:
        return "network";
    }
    return "fast";
}

QString name(Class value)
{
    const std::string_view view = nameView(value);
    return QString::fromLatin1(view.data(), static_cast<qsizetype>(view.size()));
}

void setProbeHooksForTesting(std::optional<ProbeHooksForTesting> hooks)
{
    std::lock_guard lock(testHooksMutex);
    testHooks = std::move(hooks);
}

} // namespace MediaProbe
