#include "harness/ProcessResourceProbe.h"

#include <dirent.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

namespace muzaiten::p4 {

namespace {

bool parseKbLine(std::string_view line, std::string_view prefix, std::uint64_t &bytesOut)
{
    if (!line.starts_with(prefix)) {
        return false;
    }
    const char *p = line.data() + prefix.size();
    char *end = nullptr;
    const unsigned long long kb = std::strtoull(p, &end, 10);
    if (end == p) {
        return false;
    }
    bytesOut = static_cast<std::uint64_t>(kb) * 1024ULL;
    return true;
}

bool parseBytesLine(std::string_view line, std::string_view prefix, std::uint64_t &bytesOut)
{
    if (!line.starts_with(prefix)) {
        return false;
    }
    const char *p = line.data() + prefix.size();
    char *end = nullptr;
    const unsigned long long val = std::strtoull(p, &end, 10);
    if (end == p) {
        return false;
    }
    bytesOut = static_cast<std::uint64_t>(val);
    return true;
}

} // namespace

ProcessResourceProbe::Snapshot ProcessResourceProbe::sampleSelf()
{
    return samplePid(::getpid());
}

ProcessResourceProbe::Snapshot ProcessResourceProbe::samplePid(pid_t pid)
{
    Snapshot out;
    if (pid == ::getpid()) {
        struct rusage usage{};
        if (::getrusage(RUSAGE_SELF, &usage) == 0) {
            out.minorPageFaults = static_cast<std::uint64_t>(usage.ru_minflt);
            out.majorPageFaults = static_cast<std::uint64_t>(usage.ru_majflt);
            out.maxRssBytes = static_cast<std::uint64_t>(usage.ru_maxrss) * 1024ULL;
        }
    }

    const std::string procBase = "/proc/" + std::to_string(static_cast<long>(pid));

    // /proc/<pid>/smaps_rollup: report PSS and USS separately.
    {
        std::ifstream smaps(procBase + "/smaps_rollup");
        std::uint64_t privateClean = 0;
        std::uint64_t privateDirty = 0;
        std::string line;
        while (std::getline(smaps, line)) {
            std::uint64_t val = 0;
            if (parseKbLine(line, "Pss:", val)) {
                out.pssBytes = val;
            } else if (parseKbLine(line, "Private_Clean:", val)) {
                privateClean = val;
            } else if (parseKbLine(line, "Private_Dirty:", val)) {
                privateDirty = val;
            } else if (parseKbLine(line, "Shared_Clean:", val)) {
                out.sharedCleanBytes = val;
            } else if (parseKbLine(line, "Shared_Dirty:", val)) {
                out.sharedDirtyBytes = val;
            }
        }
        out.ussBytes = privateClean + privateDirty;
    }

    // /proc/<pid>/io
    {
        std::ifstream io(procBase + "/io");
        std::string line;
        while (std::getline(io, line)) {
            std::uint64_t val = 0;
            if (parseBytesLine(line, "rchar:", val)) {
                out.ioRcharBytes = val;
            } else if (parseBytesLine(line, "read_bytes:", val)) {
                out.ioReadBytes = val;
            }
        }
    }

    // /proc/<pid>/fd + fstat for open FD count and unlinked-inode disk retention.
    const std::string fdDirPath = procBase + "/fd";
    if (DIR *dir = ::opendir(fdDirPath.c_str())) {
        const int dirFd = ::dirfd(dir);
        while (struct dirent *ent = ::readdir(dir)) {
            if (ent->d_name[0] == '.') {
                continue;
            }
            ++out.openFdCount;
            if (pid == ::getpid()) {
                char *end = nullptr;
                const long fd = std::strtol(ent->d_name, &end, 10);
                if (end != ent->d_name && *end == '\0' && fd >= 0 && fd != dirFd) {
                    struct stat st{};
                    if (::fstat(static_cast<int>(fd), &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 0) {
                        ++out.unlinkedInodeCount;
                        out.unlinkedInodeBytes += static_cast<std::uint64_t>(st.st_blocks) * 512ULL;
                    }
                }
            } else {
                struct stat st{};
                const std::string entryPath = fdDirPath + "/" + ent->d_name;
                if (::stat(entryPath.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 0) {
                    ++out.unlinkedInodeCount;
                    out.unlinkedInodeBytes += static_cast<std::uint64_t>(st.st_blocks) * 512ULL;
                }
            }
        }
        ::closedir(dir);
    }

    return out;
}

} // namespace muzaiten::p4
