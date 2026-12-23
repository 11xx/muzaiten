#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "fs/MediaProbe.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace {

constexpr unsigned long kTmpfsMagic = 0x01021994UL;
constexpr unsigned long kBtrfsMagic = 0x9123683EUL;
constexpr unsigned long kZfsMagic = 0x2FC12FC1UL;
constexpr unsigned long kOverlayMagic = 0x794C7630UL;
constexpr unsigned long kExt4Magic = 0xEF53UL;

void writeTextFile(const std::filesystem::path &path, std::string_view text)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    NT_VERIFY(!ec);
    NT_VERIFY(nt::writeFile(path, text));
}

void makeSymlink(const std::filesystem::path &target, const std::filesystem::path &linkPath)
{
    std::error_code ec;
    std::filesystem::create_directories(linkPath.parent_path(), ec);
    NT_VERIFY(!ec);
    NT_COMPARE(::symlink(target.c_str(), linkPath.c_str()), 0);
}

} // namespace

class MediaProbeTest final {
public:
    NT_SUITE(MediaProbeTest)
        NT_CASE(btrfsAnonymousDeviceResolvesRotationalAndFast)
        NT_CASE(anonymousDeviceResolvesViaMountInfoBlockSource)
        NT_CASE(stackedBlockDeviceChecksSlaves)
        NT_CASE(tmpfsAnonymousDeviceIsFast)
        NT_CASE(overlayOverRotationalBackingIsRotational)
        NT_CASE(unresolvedAnonymousDeviceFallsBackToRotational)
    NT_END_SUITE()

    void btrfsAnonymousDeviceResolvesRotationalAndFast()
    {
        nt::TempDir temp("media-probe-");
        NT_VERIFY(temp.isValid());
        const auto sysfs = temp.filePath("sys");
        const std::string uuid = "11111111-2222-3333-4444-555555555555";

        const auto hddDisk = sysfs / "devices/pci/block/sda";
        const auto hddPart = hddDisk / "sda1";
        writeTextFile(hddDisk / "queue/rotational", "1\n");
        std::error_code ec;
        std::filesystem::create_directories(hddPart, ec);
        NT_VERIFY(!ec);
        makeSymlink(hddPart, sysfs / "fs/btrfs" / uuid / "devices/sda1");

        const auto cleanup = nt::makeScopeGuard([] { MediaProbe::setProbeHooksForTesting(std::nullopt); });
        MediaProbe::ProbeHooksForTesting hooks;
        hooks.sysfsRoot = sysfs.string();
        hooks.mountInfoPath = temp.filePathString("empty-mountinfo");
        hooks.statFn = [](std::string_view, struct stat *out) {
            *out = {};
            out->st_mode = S_IFDIR | 0755;
            out->st_dev = makedev(0, 42);
            return true;
        };
        hooks.fsTypeFn = [](std::string_view, unsigned long *out) {
            *out = kBtrfsMagic;
            return true;
        };
        hooks.btrfsUuidFn = [uuid](std::string_view) { return uuid; };
        MediaProbe::setProbeHooksForTesting(hooks);

        NT_COMPARE(MediaProbe::classify("/music/btrfs-hdd"), MediaProbe::Class::Rotational);

        // Mixed SSD + HDD Btrfs pool must still classify as Rotational.
        const auto ssdDisk = sysfs / "devices/pci/block/nvme0n1";
        writeTextFile(ssdDisk / "queue/rotational", "0\n");
        makeSymlink(ssdDisk, sysfs / "fs/btrfs" / uuid / "devices/nvme0n1");
        NT_COMPARE(MediaProbe::classify("/music/btrfs-mixed"), MediaProbe::Class::Rotational);

        // Pure SSD Btrfs pool classifies as Fast.
        NT_VERIFY(std::filesystem::remove(sysfs / "fs/btrfs" / uuid / "devices/sda1", ec));
        NT_COMPARE(MediaProbe::classify("/music/btrfs-ssd"), MediaProbe::Class::Fast);
    }

    void anonymousDeviceResolvesViaMountInfoBlockSource()
    {
        nt::TempDir temp("media-probe-");
        NT_VERIFY(temp.isValid());
        const auto sysfs = temp.filePath("sys");
        const auto mountInfo = temp.filePath("mountinfo");

        const auto hddDisk = sysfs / "devices/pci/block/sdb";
        const auto hddPart = hddDisk / "sdb2";
        writeTextFile(hddDisk / "queue/rotational", "1\n");
        std::error_code ec;
        std::filesystem::create_directories(hddPart, ec);
        NT_VERIFY(!ec);
        makeSymlink(hddPart, sysfs / "dev/block/8:18");

        writeTextFile(mountInfo,
                      "35 28 0:55 / /music/archive rw,relatime - btrfs /dev/sdb2 rw,space_cache=v2\n");

        const auto cleanup = nt::makeScopeGuard([] { MediaProbe::setProbeHooksForTesting(std::nullopt); });
        MediaProbe::ProbeHooksForTesting hooks;
        hooks.sysfsRoot = sysfs.string();
        hooks.mountInfoPath = mountInfo.string();
        hooks.statFn = [](std::string_view path, struct stat *out) {
            *out = {};
            if (path == "/dev/sdb2") {
                out->st_mode = S_IFBLK | 0660;
                out->st_rdev = makedev(8, 18);
                return true;
            }
            out->st_mode = S_IFDIR | 0755;
            out->st_dev = makedev(0, 55);
            return true;
        };
        hooks.fsTypeFn = [](std::string_view, unsigned long *out) {
            *out = kBtrfsMagic;
            return true;
        };
        hooks.btrfsUuidFn = [](std::string_view) { return std::string{}; };
        MediaProbe::setProbeHooksForTesting(hooks);

        NT_COMPARE(MediaProbe::classify("/music/archive/album"), MediaProbe::Class::Rotational);
    }

    void stackedBlockDeviceChecksSlaves()
    {
        nt::TempDir temp("media-probe-");
        NT_VERIFY(temp.isValid());
        const auto sysfs = temp.filePath("sys");

        const auto hddDisk = sysfs / "devices/pci/block/sdc";
        writeTextFile(hddDisk / "queue/rotational", "1\n");

        // Virtual dm-0 reports queue/rotational=0, but its slave sdc is rotational=1.
        const auto dmDir = sysfs / "devices/virtual/block/dm-0";
        writeTextFile(dmDir / "queue/rotational", "0\n");
        makeSymlink(hddDisk, dmDir / "slaves/sdc");
        makeSymlink(dmDir, sysfs / "dev/block/254:0");

        const auto cleanup = nt::makeScopeGuard([] { MediaProbe::setProbeHooksForTesting(std::nullopt); });
        MediaProbe::ProbeHooksForTesting hooks;
        hooks.sysfsRoot = sysfs.string();
        hooks.statFn = [](std::string_view, struct stat *out) {
            *out = {};
            out->st_mode = S_IFDIR | 0755;
            out->st_dev = makedev(254, 0);
            return true;
        };
        hooks.fsTypeFn = [](std::string_view, unsigned long *out) {
            *out = kExt4Magic;
            return true;
        };
        MediaProbe::setProbeHooksForTesting(hooks);

        NT_COMPARE(MediaProbe::classify("/encrypted/music"), MediaProbe::Class::Rotational);
    }

    void tmpfsAnonymousDeviceIsFast()
    {
        const auto cleanup = nt::makeScopeGuard([] { MediaProbe::setProbeHooksForTesting(std::nullopt); });
        MediaProbe::ProbeHooksForTesting hooks;
        hooks.statFn = [](std::string_view, struct stat *out) {
            *out = {};
            out->st_mode = S_IFDIR | 0755;
            out->st_dev = makedev(0, 77);
            return true;
        };
        hooks.fsTypeFn = [](std::string_view, unsigned long *out) {
            *out = kTmpfsMagic;
            return true;
        };
        MediaProbe::setProbeHooksForTesting(hooks);

        NT_COMPARE(MediaProbe::classify("/ramdisk/music"), MediaProbe::Class::Fast);
    }

    void overlayOverRotationalBackingIsRotational()
    {
        nt::TempDir temp("media-probe-");
        NT_VERIFY(temp.isValid());
        const auto sysfs = temp.filePath("sys");
        const auto mountInfo = temp.filePath("mountinfo");

        const auto hddDisk = sysfs / "devices/pci/block/sdd";
        writeTextFile(hddDisk / "queue/rotational", "1\n");
        makeSymlink(hddDisk, sysfs / "dev/block/8:48");

        writeTextFile(mountInfo,
                      "44 28 0:88 / /merged rw - overlay overlay rw,lowerdir=/backing/lower,upperdir=/backing/upper\n");

        const auto cleanup = nt::makeScopeGuard([] { MediaProbe::setProbeHooksForTesting(std::nullopt); });
        MediaProbe::ProbeHooksForTesting hooks;
        hooks.sysfsRoot = sysfs.string();
        hooks.mountInfoPath = mountInfo.string();
        hooks.statFn = [](std::string_view path, struct stat *out) {
            *out = {};
            out->st_mode = S_IFDIR | 0755;
            if (path == "/backing/lower") {
                out->st_dev = makedev(8, 48);
            } else {
                out->st_dev = makedev(0, 88);
            }
            return true;
        };
        hooks.fsTypeFn = [](std::string_view path, unsigned long *out) {
            *out = (path == "/backing/lower") ? kExt4Magic : kOverlayMagic;
            return true;
        };
        MediaProbe::setProbeHooksForTesting(hooks);

        NT_COMPARE(MediaProbe::classify("/merged/track.flac"), MediaProbe::Class::Rotational);
    }

    void unresolvedAnonymousDeviceFallsBackToRotational()
    {
        nt::TempDir temp("media-probe-");
        NT_VERIFY(temp.isValid());
        const auto mountInfo = temp.filePath("mountinfo");
        writeTextFile(mountInfo,
                      "60 28 0:99 / /zfs/music rw - zfs tank/music rw,xattr\n");

        const auto cleanup = nt::makeScopeGuard([] { MediaProbe::setProbeHooksForTesting(std::nullopt); });
        MediaProbe::ProbeHooksForTesting hooks;
        hooks.sysfsRoot = temp.filePathString("empty-sys");
        hooks.mountInfoPath = mountInfo.string();
        hooks.statFn = [](std::string_view, struct stat *out) {
            *out = {};
            out->st_mode = S_IFDIR | 0755;
            out->st_dev = makedev(0, 99);
            return true;
        };
        hooks.fsTypeFn = [](std::string_view, unsigned long *out) {
            *out = kZfsMagic;
            return true;
        };
        MediaProbe::setProbeHooksForTesting(hooks);

        NT_COMPARE(MediaProbe::classify("/zfs/music"), MediaProbe::Class::Rotational);
    }
};

NT_MAIN(MediaProbeTest)
