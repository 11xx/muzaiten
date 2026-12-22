#include "fs/MediaProbe.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>

#include <cstdint>
#include <fcntl.h>
#include <linux/btrfs.h>
#include <mutex>
#include <optional>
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
    QString sysfsRoot = QStringLiteral("/sys");
    QString mountInfoPath = QStringLiteral("/proc/self/mountinfo");
    std::function<bool(const QString &, struct stat *)> statFn;
    std::function<bool(const QString &, unsigned long *)> fsTypeFn;
    std::function<QString(const QString &)> btrfsUuidFn;
};

bool defaultStat(const QString &path, struct stat *out)
{
    return ::stat(QFile::encodeName(path).constData(), out) == 0;
}

bool defaultFsType(const QString &path, unsigned long *out)
{
    struct statfs fs {};
    if (::statfs(QFile::encodeName(path).constData(), &fs) != 0) {
        return false;
    }
    *out = static_cast<unsigned long>(fs.f_type);
    return true;
}

QString formatUuid(const std::uint8_t (&id)[16])
{
    return QStringLiteral("%1%2%3%4-%5%6-%7%8-%9%10-%11%12%13%14%15%16")
        .arg(id[0], 2, 16, QLatin1Char('0'))
        .arg(id[1], 2, 16, QLatin1Char('0'))
        .arg(id[2], 2, 16, QLatin1Char('0'))
        .arg(id[3], 2, 16, QLatin1Char('0'))
        .arg(id[4], 2, 16, QLatin1Char('0'))
        .arg(id[5], 2, 16, QLatin1Char('0'))
        .arg(id[6], 2, 16, QLatin1Char('0'))
        .arg(id[7], 2, 16, QLatin1Char('0'))
        .arg(id[8], 2, 16, QLatin1Char('0'))
        .arg(id[9], 2, 16, QLatin1Char('0'))
        .arg(id[10], 2, 16, QLatin1Char('0'))
        .arg(id[11], 2, 16, QLatin1Char('0'))
        .arg(id[12], 2, 16, QLatin1Char('0'))
        .arg(id[13], 2, 16, QLatin1Char('0'))
        .arg(id[14], 2, 16, QLatin1Char('0'))
        .arg(id[15], 2, 16, QLatin1Char('0'));
}

QString defaultBtrfsUuid(const QString &path)
{
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC);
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
            ctx.sysfsRoot = testHooks->sysfsRoot;
        }
        if (!testHooks->mountInfoPath.isEmpty()) {
            ctx.mountInfoPath = testHooks->mountInfoPath;
        }
        ctx.statFn = testHooks->statFn;
        ctx.fsTypeFn = testHooks->fsTypeFn;
        ctx.btrfsUuidFn = testHooks->btrfsUuidFn;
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

bool isNetworkFsType(unsigned long fType)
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

bool isMemoryFsType(unsigned long fType)
{
    return fType == kTmpfsMagic || fType == kRamfsMagic || fType == kHugetlbfsMagic;
}

QByteArray unescapeMountInfoField(const QByteArray &raw)
{
    QByteArray out;
    out.reserve(raw.size());
    for (qsizetype i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 3 < raw.size()
            && raw[i + 1] >= '0' && raw[i + 1] <= '7'
            && raw[i + 2] >= '0' && raw[i + 2] <= '7'
            && raw[i + 3] >= '0' && raw[i + 3] <= '7') {
            const int value = ((raw[i + 1] - '0') << 6)
                | ((raw[i + 2] - '0') << 3)
                | (raw[i + 3] - '0');
            out.append(static_cast<char>(value));
            i += 3;
        } else {
            out.append(raw[i]);
        }
    }
    return out;
}

struct MountInfoEntry {
    QString mountPoint;
    QString fsType;
    QString source;
    QString superOptions;
};

bool pathMatchesMountPoint(const QString &path, const QString &mountPoint)
{
    if (mountPoint.isEmpty()) {
        return false;
    }
    if (mountPoint == QLatin1String("/")) {
        return path.startsWith(QLatin1Char('/'));
    }
    return path == mountPoint || path.startsWith(mountPoint + QLatin1Char('/'));
}

std::optional<MountInfoEntry> findMountInfoForDevice(
    const QString &mountInfoPath, unsigned int devMajor, unsigned int devMinor, const QString &path)
{
    QFile file(mountInfoPath);
    if (!file.open(QIODevice::ReadOnly)) {
        return std::nullopt;
    }
    const QByteArray wantedDev = QByteArray::number(devMajor) + ':' + QByteArray::number(devMinor);
    const QString cleanPath = QDir::cleanPath(QFileInfo(path).absoluteFilePath());

    std::optional<MountInfoEntry> bestMatch;
    qsizetype bestPrefixLen = -1;
    std::optional<MountInfoEntry> firstMatch;

    while (!file.atEnd()) {
        const QByteArray line = file.readLine().trimmed();
        if (line.isEmpty()) {
            continue;
        }
        const qsizetype sep = line.indexOf(" - ");
        if (sep < 0) {
            continue;
        }
        const QList<QByteArray> pre = line.left(sep).split(' ');
        const QList<QByteArray> post = line.mid(sep + 3).split(' ');
        if (pre.size() < 5 || post.size() < 3) {
            continue;
        }
        if (pre[2] != wantedDev) {
            continue;
        }
        MountInfoEntry entry;
        entry.mountPoint = QFile::decodeName(unescapeMountInfoField(pre[4]));
        entry.fsType = QString::fromUtf8(post[0]);
        entry.source = QFile::decodeName(unescapeMountInfoField(post[1]));
        entry.superOptions = QFile::decodeName(unescapeMountInfoField(post[2]));
        if (!firstMatch) {
            firstMatch = entry;
        }
        const QString cleanMount = QDir::cleanPath(entry.mountPoint);
        if (pathMatchesMountPoint(cleanPath, cleanMount) && cleanMount.size() > bestPrefixLen) {
            bestPrefixLen = cleanMount.size();
            bestMatch = std::move(entry);
        }
    }
    return bestMatch ? bestMatch : firstMatch;
}

std::optional<bool> probeSysfsBlockDir(const QString &path, QSet<QString> &visited, int depth)
{
    if (depth > 8 || path.isEmpty()) {
        return std::nullopt;
    }
    QString devDir = QFileInfo(path).canonicalFilePath();
    if (devDir.isEmpty()) {
        return std::nullopt;
    }
    if (visited.contains(devDir)) {
        return std::nullopt;
    }
    visited.insert(devDir);

    for (int level = 0; level < 2 && !devDir.isEmpty(); ++level) {
        bool sawNonRotationalSlave = false;
        const QDir slavesDir(devDir + QStringLiteral("/slaves"));
        if (slavesDir.exists()) {
            const QFileInfoList slaves = slavesDir.entryInfoList(
                QDir::NoDotAndDotDot | QDir::AllEntries | QDir::System);
            for (const QFileInfo &slave : slaves) {
                const auto slaveRotational = probeSysfsBlockDir(slave.filePath(), visited, depth + 1);
                if (slaveRotational.has_value()) {
                    if (*slaveRotational) {
                        return true;
                    }
                    sawNonRotationalSlave = true;
                }
            }
        }

        QFile flag(devDir + QStringLiteral("/queue/rotational"));
        if (flag.exists() && flag.open(QIODevice::ReadOnly)) {
            const QByteArray text = flag.readAll().trimmed();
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
        devDir = QFileInfo(devDir).path(); // partition -> parent disk
    }
    return std::nullopt;
}

std::optional<bool> probeBlockDev(unsigned int devMajor, unsigned int devMinor,
                                  const ProbeContext &ctx, QSet<QString> &visited)
{
    const QString devLink = QStringLiteral("%1/dev/block/%2:%3")
                                .arg(ctx.sysfsRoot)
                                .arg(devMajor)
                                .arg(devMinor);
    return probeSysfsBlockDir(devLink, visited, 0);
}

QStringList overlayBackingDirs(const QString &superOptions)
{
    QStringList dirs;
    const QStringList options = superOptions.split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (const QString &opt : options) {
        if (opt.startsWith(QLatin1String("upperdir="))) {
            const QString dir = opt.mid(9);
            if (!dir.isEmpty()) {
                dirs.push_back(dir);
            }
        } else if (opt.startsWith(QLatin1String("lowerdir="))) {
            const QString raw = opt.mid(9);
            QString current;
            for (qsizetype i = 0; i < raw.size(); ++i) {
                if (raw[i] == QLatin1Char('\\') && i + 1 < raw.size() && raw[i + 1] == QLatin1Char(':')) {
                    current.append(QLatin1Char(':'));
                    ++i;
                } else if (raw[i] == QLatin1Char(':')) {
                    if (!current.isEmpty()) {
                        dirs.push_back(current);
                        current.clear();
                    }
                } else {
                    current.append(raw[i]);
                }
            }
            if (!current.isEmpty()) {
                dirs.push_back(current);
            }
        }
    }
    return dirs;
}

Class classifyWithContext(const QString &path, const ProbeContext &ctx, int depth)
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
    QSet<QString> visited;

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
        const QString uuid = ctx.btrfsUuidFn(path);
        if (!uuid.isEmpty()) {
            const QDir devicesDir(QStringLiteral("%1/fs/btrfs/%2/devices").arg(ctx.sysfsRoot, uuid));
            if (devicesDir.exists()) {
                bool sawNonRotational = false;
                const QFileInfoList devs = devicesDir.entryInfoList(
                    QDir::NoDotAndDotDot | QDir::AllEntries | QDir::System);
                for (const QFileInfo &dev : devs) {
                    const auto rotational = probeSysfsBlockDir(dev.filePath(), visited, 0);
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
        if (mount->fsType == QLatin1String("overlay") && depth < 4) {
            bool sawFast = false;
            for (const QString &backing : overlayBackingDirs(mount->superOptions)) {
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
        } else if (mount->source.startsWith(QLatin1String("/dev/"))) {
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

Class classify(const QString &path)
{
    return classifyWithContext(path, currentContext(), 0);
}

bool seekSensitive(Class value)
{
    return value == Class::Rotational || value == Class::Network;
}

QString name(Class value)
{
    switch (value) {
    case Class::Fast:
        return QStringLiteral("fast");
    case Class::Rotational:
        return QStringLiteral("rotational");
    case Class::Network:
        return QStringLiteral("network");
    }
    return QStringLiteral("fast");
}

void setProbeHooksForTesting(std::optional<ProbeHooksForTesting> hooks)
{
    std::lock_guard lock(testHooksMutex);
    testHooks = std::move(hooks);
}

} // namespace MediaProbe
