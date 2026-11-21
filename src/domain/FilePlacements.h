#pragma once

#include "core/ScanFile.h"

#include <string>

namespace muzaiten::domain {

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
};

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
