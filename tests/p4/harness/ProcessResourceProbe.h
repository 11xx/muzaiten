#pragma once

#include <cstdint>
#include <sys/types.h>

namespace muzaiten::p4 {

// Linux process resource collector reporting getrusage page faults/RSS,
// /proc/<pid>/smaps_rollup separate PSS and USS, /proc/<pid>/io bytes, and
// /proc/<pid>/fd open FD count plus unlinked-inode retained disk bytes.
class ProcessResourceProbe final {
public:
    struct Snapshot {
        std::uint64_t minorPageFaults = 0;
        std::uint64_t majorPageFaults = 0;
        std::uint64_t maxRssBytes = 0;

        std::uint64_t pssBytes = 0;
        std::uint64_t ussBytes = 0;
        std::uint64_t sharedCleanBytes = 0;
        std::uint64_t sharedDirtyBytes = 0;

        std::uint64_t ioRcharBytes = 0;
        std::uint64_t ioReadBytes = 0;

        std::uint64_t openFdCount = 0;
        std::uint64_t unlinkedInodeCount = 0;
        std::uint64_t unlinkedInodeBytes = 0;
    };

    static Snapshot sampleSelf();
    static Snapshot samplePid(pid_t pid);
};

} // namespace muzaiten::p4
