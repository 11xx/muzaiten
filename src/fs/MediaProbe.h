#pragma once

#include <QString>

#include <functional>
#include <optional>
#include <string_view>
#include <sys/stat.h>

// Storage-class probe shared by the library scanner and the analysis
// pipeline. Network filesystems never expose a meaningful sysfs rotational
// flag, so they get their own class: both rotational disks and network
// mounts pay heavily for concurrent seeks, and callers use seekSensitive()
// to start IO-parallel work conservatively there.
namespace MediaProbe {

enum class Class {
    Fast,        // local non-rotational (SSD/NVMe/tmpfs)
    Rotational,  // local spinning disk
    Network,     // NFS/SMB/CIFS/FUSE-backed remote
};

Class classify(std::string_view path);
Class classify(const QString &path);
bool seekSensitive(Class value);
std::string_view nameView(Class value);
QString name(Class value);

// Test seams that production code never installs. Allows unit tests to
// exercise anonymous st_dev resolution (Btrfs, overlayfs, ZFS, mountinfo,
// and stacked block devices) without requiring kernel mounts.
struct ProbeHooksForTesting {
    QString sysfsRoot;
    QString mountInfoPath;
    std::function<bool(const QString &, struct stat *)> statFn;
    std::function<bool(const QString &, unsigned long *)> fsTypeFn;
    std::function<QString(const QString &)> btrfsUuidFn;
};

void setProbeHooksForTesting(std::optional<ProbeHooksForTesting> hooks);

} // namespace MediaProbe
