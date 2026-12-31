#pragma once

#include "core/FileIdentity.h"
#include "core/ScanFile.h"

#include <sys/stat.h>

inline std::optional<ScanReadWitness> scanReadWitness(const struct stat &info)
{
    if (!S_ISREG(info.st_mode)) return {};
    return ScanReadWitness{{info.st_size, info.st_mtim.tv_sec, static_cast<int>(info.st_mtim.tv_nsec)},
        info.st_dev, info.st_ino, info.st_ctim.tv_sec, static_cast<int>(info.st_ctim.tv_nsec)};
}

inline std::optional<ScanReadWitness> scanPathWitness(const std::string &path)
{
    struct stat info {};
    if (lstat(path.c_str(), &info) != 0) return {};
    return scanReadWitness(info);
}

// A record carried from an older library names a size and a modification time,
// without the native coordinates only a scan observes.
inline bool scanWitnessCarried(const ScanReadWitness &stored) noexcept
{
    return stored.device == 0 && stored.inode == 0 && stored.ctimeSeconds == 0 && stored.ctimeNanoseconds == 0;
}

// Nanoseconds count wherever the record has them.
inline bool scanSignatureMatchesRecord(const ScanFileSignature &record, const ScanFileSignature &live) noexcept
{
    return record.size == live.size && record.mtimeSeconds == live.mtimeSeconds
        && (!record.mtimeNanoseconds || record.mtimeNanoseconds == live.mtimeNanoseconds);
}

// Compare a persisted ScanReadWitness against a live observation across mounts
// or reboots. Same-operation TOCTOU checks continue to use exact operator==.
inline bool scanWitnessMatchesPersisted(const ScanReadWitness &stored, const ScanReadWitness &live) noexcept
{
    if (scanWitnessCarried(stored)) return scanSignatureMatchesRecord(stored.signature, live.signature);
    return stored.signature == live.signature
        && stored.inode == live.inode
        && stored.ctimeSeconds == live.ctimeSeconds
        && stored.ctimeNanoseconds == live.ctimeNanoseconds
        && muzaiten::fs_identity::devicesMatchPersisted(stored.device, live.device);
}

inline bool scanWitnessMatchesPersisted(const std::optional<ScanReadWitness> &stored,
    const std::optional<ScanReadWitness> &live) noexcept
{
    return stored.has_value() && live.has_value() && scanWitnessMatchesPersisted(*stored, *live);
}

inline bool scanWitnessSameObjectPersisted(const ScanReadWitness &stored, const ScanReadWitness &live) noexcept
{
    return stored.signature == live.signature
        && stored.inode == live.inode
        && muzaiten::fs_identity::devicesMatchPersisted(stored.device, live.device);
}

inline bool scanWitnessSameObjectPersisted(const std::optional<ScanReadWitness> &stored,
    const ScanReadWitness &live) noexcept
{
    return stored.has_value() && scanWitnessSameObjectPersisted(*stored, live);
}
