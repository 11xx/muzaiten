#pragma once

#include "core/ScanFile.h"

#include <atomic>
#include <string>
#include <vector>

// Fast parallel directory enumeration inspired by fd: a bounded pool of threads
// pulls directories off a shared queue and classifies entries via dirent.d_type,
// avoiding a stat() per entry (the dominant cost of recursive directory iteration).
// Each supported audio file carries the native identity and timestamps from
// its lstat so an incremental scan can compare it with the last capture.
class DirectoryWalker {
public:
    struct Found {
        std::string path;
        ScanReadWitness observed;
    };

    struct ReadIssue {
        std::string path;
        int error = 0;
        std::size_t count = 0;
    };

    struct Config {
        int threads = 4;
        bool lowPriority = true;
        const std::atomic_bool *cancel = nullptr;
        ReadIssue *issue = nullptr;
        std::vector<std::string> excludedDirectories = {};
    };

    explicit DirectoryWalker(Config config);

    // Blocking. Returns absolute paths of supported audio files under root.
    // Symlinks are not followed (matching the previous scanner semantics).
    std::vector<Found> enumerate(const std::string &root) const;

private:
    Config m_config;
};
