#pragma once

#include <functional>
#include <optional>
#include <string>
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
bool seekSensitive(Class value);
std::string_view nameView(Class value);
std::string name(Class value);

// Test seams that production code never installs. Allows unit tests to
// exercise anonymous st_dev resolution (Btrfs, overlayfs, ZFS, mountinfo,
// and stacked block devices) without requiring kernel mounts.
struct ProbeHooksForTesting {
    std::string sysfsRoot;
    std::string mountInfoPath;
    std::function<bool(const std::string &, struct stat *)> statFn;
    std::function<bool(const std::string &, unsigned long *)> fsTypeFn;
    std::function<std::string(const std::string &)> btrfsUuidFn;
};

void setProbeHooksForTesting(std::optional<ProbeHooksForTesting> hooks);

} // namespace MediaProbe
