#include "fs/MediaProbe.h"

#include <QDir>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>

#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace {

constexpr unsigned long kTmpfsMagic = 0x01021994UL;
constexpr unsigned long kBtrfsMagic = 0x9123683EUL;
constexpr unsigned long kZfsMagic = 0x2FC12FC1UL;
constexpr unsigned long kOverlayMagic = 0x794C7630UL;
constexpr unsigned long kExt4Magic = 0xEF53UL;

void writeTextFile(const QString &path, const QByteArray &text)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(f.write(text), text.size());
    f.close();
}

void makeSymlink(const QString &target, const QString &linkPath)
{
    QDir().mkpath(QFileInfo(linkPath).absolutePath());
    QVERIFY(::symlink(QFile::encodeName(target).constData(), QFile::encodeName(linkPath).constData()) == 0);
}

} // namespace

class MediaProbeTest final : public QObject {
    Q_OBJECT

private slots:
    void btrfsAnonymousDeviceResolvesRotationalAndFast();
    void anonymousDeviceResolvesViaMountInfoBlockSource();
    void stackedBlockDeviceChecksSlaves();
    void tmpfsAnonymousDeviceIsFast();
    void overlayOverRotationalBackingIsRotational();
    void unresolvedAnonymousDeviceFallsBackToRotational();
};

void MediaProbeTest::btrfsAnonymousDeviceResolvesRotationalAndFast()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString sysfs = temp.filePath(QStringLiteral("sys"));
    const QString uuid = QStringLiteral("11111111-2222-3333-4444-555555555555");

    const QString hddDisk = sysfs + QStringLiteral("/devices/pci/block/sda");
    const QString hddPart = hddDisk + QStringLiteral("/sda1");
    writeTextFile(hddDisk + QStringLiteral("/queue/rotational"), "1\n");
    QDir().mkpath(hddPart);
    makeSymlink(hddPart, sysfs + QStringLiteral("/fs/btrfs/%1/devices/sda1").arg(uuid));

    const auto cleanup = qScopeGuard([] { MediaProbe::setProbeHooksForTesting(std::nullopt); });
    MediaProbe::ProbeHooksForTesting hooks;
    hooks.sysfsRoot = sysfs;
    hooks.mountInfoPath = temp.filePath(QStringLiteral("empty-mountinfo"));
    hooks.statFn = [](const QString &, struct stat *out) {
        *out = {};
        out->st_mode = S_IFDIR | 0755;
        out->st_dev = makedev(0, 42);
        return true;
    };
    hooks.fsTypeFn = [](const QString &, unsigned long *out) {
        *out = kBtrfsMagic;
        return true;
    };
    hooks.btrfsUuidFn = [uuid](const QString &) { return uuid; };
    MediaProbe::setProbeHooksForTesting(hooks);

    QCOMPARE(MediaProbe::classify(QStringLiteral("/music/btrfs-hdd")), MediaProbe::Class::Rotational);

    // Mixed SSD + HDD Btrfs pool must still classify as Rotational.
    const QString ssdDisk = sysfs + QStringLiteral("/devices/pci/block/nvme0n1");
    writeTextFile(ssdDisk + QStringLiteral("/queue/rotational"), "0\n");
    makeSymlink(ssdDisk, sysfs + QStringLiteral("/fs/btrfs/%1/devices/nvme0n1").arg(uuid));
    QCOMPARE(MediaProbe::classify(QStringLiteral("/music/btrfs-mixed")), MediaProbe::Class::Rotational);

    // Pure SSD Btrfs pool classifies as Fast.
    QVERIFY(QFile::remove(sysfs + QStringLiteral("/fs/btrfs/%1/devices/sda1").arg(uuid)));
    QCOMPARE(MediaProbe::classify(QStringLiteral("/music/btrfs-ssd")), MediaProbe::Class::Fast);
}

void MediaProbeTest::anonymousDeviceResolvesViaMountInfoBlockSource()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString sysfs = temp.filePath(QStringLiteral("sys"));
    const QString mountInfo = temp.filePath(QStringLiteral("mountinfo"));

    const QString hddDisk = sysfs + QStringLiteral("/devices/pci/block/sdb");
    const QString hddPart = hddDisk + QStringLiteral("/sdb2");
    writeTextFile(hddDisk + QStringLiteral("/queue/rotational"), "1\n");
    QDir().mkpath(hddPart);
    makeSymlink(hddPart, sysfs + QStringLiteral("/dev/block/8:18"));

    writeTextFile(mountInfo,
                  "35 28 0:55 / /music/archive rw,relatime - btrfs /dev/sdb2 rw,space_cache=v2\n");

    const auto cleanup = qScopeGuard([] { MediaProbe::setProbeHooksForTesting(std::nullopt); });
    MediaProbe::ProbeHooksForTesting hooks;
    hooks.sysfsRoot = sysfs;
    hooks.mountInfoPath = mountInfo;
    hooks.statFn = [](const QString &path, struct stat *out) {
        *out = {};
        if (path == QLatin1String("/dev/sdb2")) {
            out->st_mode = S_IFBLK | 0660;
            out->st_rdev = makedev(8, 18);
            return true;
        }
        out->st_mode = S_IFDIR | 0755;
        out->st_dev = makedev(0, 55);
        return true;
    };
    hooks.fsTypeFn = [](const QString &, unsigned long *out) {
        *out = kBtrfsMagic;
        return true;
    };
    hooks.btrfsUuidFn = [](const QString &) { return QString{}; };
    MediaProbe::setProbeHooksForTesting(hooks);

    QCOMPARE(MediaProbe::classify(QStringLiteral("/music/archive/album")), MediaProbe::Class::Rotational);
}

void MediaProbeTest::stackedBlockDeviceChecksSlaves()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString sysfs = temp.filePath(QStringLiteral("sys"));

    const QString hddDisk = sysfs + QStringLiteral("/devices/pci/block/sdc");
    writeTextFile(hddDisk + QStringLiteral("/queue/rotational"), "1\n");

    // Virtual dm-0 reports queue/rotational=0, but its slave sdc is rotational=1.
    const QString dmDir = sysfs + QStringLiteral("/devices/virtual/block/dm-0");
    writeTextFile(dmDir + QStringLiteral("/queue/rotational"), "0\n");
    makeSymlink(hddDisk, dmDir + QStringLiteral("/slaves/sdc"));
    makeSymlink(dmDir, sysfs + QStringLiteral("/dev/block/254:0"));

    const auto cleanup = qScopeGuard([] { MediaProbe::setProbeHooksForTesting(std::nullopt); });
    MediaProbe::ProbeHooksForTesting hooks;
    hooks.sysfsRoot = sysfs;
    hooks.statFn = [](const QString &, struct stat *out) {
        *out = {};
        out->st_mode = S_IFDIR | 0755;
        out->st_dev = makedev(254, 0);
        return true;
    };
    hooks.fsTypeFn = [](const QString &, unsigned long *out) {
        *out = kExt4Magic;
        return true;
    };
    MediaProbe::setProbeHooksForTesting(hooks);

    QCOMPARE(MediaProbe::classify(QStringLiteral("/encrypted/music")), MediaProbe::Class::Rotational);
}

void MediaProbeTest::tmpfsAnonymousDeviceIsFast()
{
    const auto cleanup = qScopeGuard([] { MediaProbe::setProbeHooksForTesting(std::nullopt); });
    MediaProbe::ProbeHooksForTesting hooks;
    hooks.statFn = [](const QString &, struct stat *out) {
        *out = {};
        out->st_mode = S_IFDIR | 0755;
        out->st_dev = makedev(0, 77);
        return true;
    };
    hooks.fsTypeFn = [](const QString &, unsigned long *out) {
        *out = kTmpfsMagic;
        return true;
    };
    MediaProbe::setProbeHooksForTesting(hooks);

    QCOMPARE(MediaProbe::classify(QStringLiteral("/ramdisk/music")), MediaProbe::Class::Fast);
}

void MediaProbeTest::overlayOverRotationalBackingIsRotational()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString sysfs = temp.filePath(QStringLiteral("sys"));
    const QString mountInfo = temp.filePath(QStringLiteral("mountinfo"));

    const QString hddDisk = sysfs + QStringLiteral("/devices/pci/block/sdd");
    writeTextFile(hddDisk + QStringLiteral("/queue/rotational"), "1\n");
    makeSymlink(hddDisk, sysfs + QStringLiteral("/dev/block/8:48"));

    writeTextFile(mountInfo,
                  "44 28 0:88 / /merged rw - overlay overlay rw,lowerdir=/backing/lower,upperdir=/backing/upper\n");

    const auto cleanup = qScopeGuard([] { MediaProbe::setProbeHooksForTesting(std::nullopt); });
    MediaProbe::ProbeHooksForTesting hooks;
    hooks.sysfsRoot = sysfs;
    hooks.mountInfoPath = mountInfo;
    hooks.statFn = [](const QString &path, struct stat *out) {
        *out = {};
        out->st_mode = S_IFDIR | 0755;
        if (path == QLatin1String("/backing/lower")) {
            out->st_dev = makedev(8, 48);
        } else {
            out->st_dev = makedev(0, 88);
        }
        return true;
    };
    hooks.fsTypeFn = [](const QString &path, unsigned long *out) {
        *out = (path == QLatin1String("/backing/lower")) ? kExt4Magic : kOverlayMagic;
        return true;
    };
    MediaProbe::setProbeHooksForTesting(hooks);

    QCOMPARE(MediaProbe::classify(QStringLiteral("/merged/track.flac")), MediaProbe::Class::Rotational);
}

void MediaProbeTest::unresolvedAnonymousDeviceFallsBackToRotational()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString mountInfo = temp.filePath(QStringLiteral("mountinfo"));
    writeTextFile(mountInfo,
                  "60 28 0:99 / /zfs/music rw - zfs tank/music rw,xattr\n");

    const auto cleanup = qScopeGuard([] { MediaProbe::setProbeHooksForTesting(std::nullopt); });
    MediaProbe::ProbeHooksForTesting hooks;
    hooks.sysfsRoot = temp.filePath(QStringLiteral("empty-sys"));
    hooks.mountInfoPath = mountInfo;
    hooks.statFn = [](const QString &, struct stat *out) {
        *out = {};
        out->st_mode = S_IFDIR | 0755;
        out->st_dev = makedev(0, 99);
        return true;
    };
    hooks.fsTypeFn = [](const QString &, unsigned long *out) {
        *out = kZfsMagic;
        return true;
    };
    MediaProbe::setProbeHooksForTesting(hooks);

    QCOMPARE(MediaProbe::classify(QStringLiteral("/zfs/music")), MediaProbe::Class::Rotational);
}

QTEST_APPLESS_MAIN(MediaProbeTest)
#include "test_media_probe.moc"
