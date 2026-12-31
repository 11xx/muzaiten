#pragma once

#include "core/ScanFile.h"

#include <cstdint>
#include <optional>
#include <string>

namespace muzaiten::domain {

namespace binding {

struct RootIdentity {
    std::uint64_t device, inode;
    bool operator==(const RootIdentity &) const = default;
};

}

struct FileScanToken {
    std::int64_t root, epoch;
    std::string generation;
    bool operator==(const FileScanToken &) const = default;
};

struct BeginFileScan {
    std::string absoluteRoot;
};

struct UpdateFilePlacements {
    FileScanToken scan;
    ScanFileChanges files;
    std::optional<binding::RootIdentity> enumeratedRoot = {};
};

// Clears one page. The caller repeats it until a reply reports no change, so that
// other work reaches the writer in between.
struct ClearPendingFileCaptures {};

struct FilePlacementHandle {
    std::string file;
    std::int64_t version;
    bool operator==(const FilePlacementHandle &) const = default;
};

struct FilePlacement {
    std::string relativePath;
    FilePlacementHandle handle;
    ScanFileSignature signature;
    bool present, pending;
    bool retry = false;
    std::optional<ScanReadWitness> captured = std::nullopt;
    bool failed = false;
    bool failedCurrent = false;
};

struct FileCaptureTarget {
    FileScanToken scan;
    std::string relativePath;
    FilePlacementHandle handle;
    ScanFileSignature signature;
};

struct PendingFileRead {
    FileCaptureTarget target;
    std::string absolutePath;
};

enum class FilePlacementFilter { All, Pending };
inline constexpr unsigned maxFilePlacementPage = 512;

}
