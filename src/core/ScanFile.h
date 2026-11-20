#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Private filesystem observation. A zero fraction is known when the optional
// has a value. The seconds field uses the same epoch as the native stat call.
struct ScanFileSignature {
    std::int64_t size;
    std::int64_t mtimeSeconds;
    std::optional<int> mtimeNanoseconds;
    bool operator==(const ScanFileSignature &) const = default;
};

struct ScanFileState {
    ScanFileSignature signature;
    std::int64_t version;
    bool present;
};

struct ScanFileChange {
    std::string relativePath;
    std::optional<std::int64_t> expectedVersion; // absent for a new placement
    std::optional<ScanFileSignature> signature;  // absent for a missing file
};

using ScanFileChanges = std::vector<ScanFileChange>;
inline constexpr std::size_t maxScanFileChanges = 256;
