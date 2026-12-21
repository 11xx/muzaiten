#pragma once

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>

namespace muzaiten::fs_identity {

// Linux anonymous block devices (major == 0: Btrfs subvolumes, overlayfs, FUSE,
// autofs, NFS, tmpfs) allocate dynamic minor numbers on each mount or reboot.
// A zero st_dev value is reserved as NODEV/unset and never treated as anonymous.
inline bool isAnonymousDevice(std::uint64_t device) noexcept
{
    return device != 0 && major(static_cast<dev_t>(device)) == 0;
}

// Persisted cross-reboot device match: block devices (major != 0) require exact
// st_dev equality, while two non-zero anonymous devices (major == 0) may shift
// minor across reboots and are corroborated by inode, timestamps, size, or fsid.
inline bool devicesMatchPersisted(std::uint64_t stored, std::uint64_t live) noexcept
{
    if (stored == live) return true;
    return isAnonymousDevice(stored) && isAnonymousDevice(live);
}

inline std::uint64_t filesystemIdForFd(int fd) noexcept
{
    if (fd < 0) return 0;
    struct statfs sfs {};
    if (::fstatfs(fd, &sfs) != 0) return 0;
    const auto hi = static_cast<std::uint64_t>(static_cast<std::uint32_t>(sfs.f_fsid.__val[0]));
    const auto lo = static_cast<std::uint64_t>(static_cast<std::uint32_t>(sfs.f_fsid.__val[1]));
    return (hi << 32) | lo;
}

inline std::uint64_t filesystemIdForPath(const char *path) noexcept
{
    if (!path || !*path) return 0;
    struct statfs sfs {};
    if (::statfs(path, &sfs) != 0) return 0;
    const auto hi = static_cast<std::uint64_t>(static_cast<std::uint32_t>(sfs.f_fsid.__val[0]));
    const auto lo = static_cast<std::uint64_t>(static_cast<std::uint32_t>(sfs.f_fsid.__val[1]));
    return (hi << 32) | lo;
}

inline std::string formatFsidToken(std::uint64_t fsid)
{
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(21);
    out.append("fsid:");
    for (int shift = 60; shift >= 0; shift -= 4) {
        out.push_back(hex[(fsid >> shift) & 0x0fu]);
    }
    return out;
}

inline std::optional<std::uint64_t> parseFsidToken(std::string_view text) noexcept
{
    if (text.size() != 21 || !text.starts_with("fsid:")) return std::nullopt;
    std::uint64_t value = 0;
    for (std::size_t i = 5; i < 21; ++i) {
        const char ch = text[i];
        std::uint64_t digit = 0;
        if (ch >= '0' && ch <= '9') digit = static_cast<std::uint64_t>(ch - '0');
        else if (ch >= 'a' && ch <= 'f') digit = static_cast<std::uint64_t>(ch - 'a' + 10);
        else return std::nullopt;
        value = (value << 4) | digit;
    }
    return value != 0 ? std::optional(value) : std::nullopt;
}

inline std::optional<std::uint64_t> parseDecimalU64(std::string_view text) noexcept
{
    if (text.empty()) return std::nullopt;
    std::uint64_t value = 0;
    const auto res = std::from_chars(text.data(), text.data() + text.size(), value);
    if (res.ec != std::errc{} || res.ptr != text.data() + text.size()) return std::nullopt;
    return value;
}

inline std::string stableVolumeToken(std::uint64_t dev, std::uint64_t fsid)
{
    if (fsid != 0) return formatFsidToken(fsid);
    return std::to_string(dev);
}

inline bool volumeTokenMatches(std::string_view stored, std::uint64_t liveDev, std::uint64_t liveFsid) noexcept
{
    if (const auto storedFsid = parseFsidToken(stored)) {
        return liveFsid != 0 && *storedFsid == liveFsid;
    }
    if (const auto storedDev = parseDecimalU64(stored)) {
        return devicesMatchPersisted(*storedDev, liveDev);
    }
    return false;
}

inline bool deviceStringsMatchPersisted(std::string_view stored, std::string_view live) noexcept
{
    if (stored == live) return true;
    const auto a = parseDecimalU64(stored);
    const auto b = parseDecimalU64(live);
    return a.has_value() && b.has_value() && devicesMatchPersisted(*a, *b);
}

// Match a persisted directory ownership record carrying (dev, optional fsid)
// against a live directory stat + fstatfs. When fsid was recorded, anonymous
// devices match by exact fsid; non-anonymous devices require exact st_dev.
inline bool stageDeviceMatches(std::uint64_t storedDev, std::uint64_t storedFsid,
    std::uint64_t liveDev, std::uint64_t liveFsid) noexcept
{
    if (storedFsid != 0) {
        if (isAnonymousDevice(storedDev) && isAnonymousDevice(liveDev)) {
            return liveFsid != 0 && storedFsid == liveFsid;
        }
        return storedDev == liveDev && (liveFsid == 0 || storedFsid == liveFsid);
    }
    return devicesMatchPersisted(storedDev, liveDev);
}

} // namespace muzaiten::fs_identity
