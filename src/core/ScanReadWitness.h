#pragma once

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
