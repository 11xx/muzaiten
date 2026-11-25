#pragma once

#include "domain/FilePlacements.h"

#include <span>
#include <utility>

class CoreScanStore;
class ScanPipeline;

namespace muzaiten::domain::binding {

inline constexpr std::size_t maxLocalBindingChanges = 64;

struct RootIdentity {
    std::uint64_t device, inode;
    bool operator==(const RootIdentity &) const = default;
};

// A complete DirectoryWalker pass whose batches drained through ScanDelivery.
// The writer must acknowledge only committed batches for the selected token.
class PlacementWalk {
public:
    const FileScanToken &scan() const { return token; }
    const std::string &root() const { return absoluteRoot; }
    RootIdentity identity() const { return rootIdentity; }
    bool overLimit() const { return overflow; }
    std::span<const ScanFileChange> changes() const { return observed; }

private:
    friend class ::CoreScanStore;
    friend class ::ScanPipeline;
    PlacementWalk(FileScanToken scan, std::string root, RootIdentity identity)
        : token(std::move(scan)), absoluteRoot(std::move(root)), rootIdentity(identity) {}

    FileScanToken token;
    std::string absoluteRoot;
    RootIdentity rootIdentity;
    bool overflow = false;
    ScanFileChanges observed;
};

}
