#pragma once

#include "domain/DomainCoordinator.h"
#include "musicdata/DocumentReader.h"

#include <chrono>

namespace muzaiten::domain {

struct CheckpointLineage {
    std::string installation, coreOrigin, historyOrigin;
    auto operator<=>(const CheckpointLineage &) const = default;
};

struct CheckpointManifest {
    CheckpointLineage lineage;
    // From the verified MLB headers; older checkpoints can lack this identity.
    std::string localListener;
    PairedCut cut{};
    std::vector<musicdata::BundleRecoveryPoint> segments;
    std::uint64_t capturedAtMs = 0;
    std::uint64_t completedAtMs = 0;
};

enum class CheckpointMode { Advance, Compact };
enum class CheckpointPhase { Pinned, BeforeSegment, SegmentDurable, BeforeManifest, ManifestVisible, SegmentStaged };
using CheckpointProgress = std::function<void(CheckpointPhase)>;

struct CheckpointLimits {
    std::chrono::milliseconds pinnedTime = std::chrono::seconds(60);
    std::uint64_t walGrowthBytes = 128ULL << 20;
    std::uint64_t scratchBytes = 2ULL << 30;
    std::uint64_t decodedBytes = 2ULL << 30;
    std::uint64_t serializedBytes = 512ULL << 20;
    std::size_t verifierBytes = 1280ULL << 20;
};

struct CheckpointMetrics {
    std::chrono::milliseconds drain{}, pin{}, snapshot{}, materialize{}, verify{};
    std::uint64_t walGrowthBytes = 0, scratchBytes = 0, decodedBytes = 0, serializedBytes = 0;
};

struct CheckpointOutcome {
    CheckpointManifest manifest;
    CheckpointMetrics metrics;
    bool published = false;
};

// The isolated caller supplies a private recovery folder. Advance protects a
// pinned cut. Compact republishes the effective state of the existing chain.
CoreResult<DomainRequest> checkpoint(DomainCoordinator &owner, QObject *requester,
    std::filesystem::path directory, CheckpointMode mode,
    std::function<void(CoreResult<CheckpointOutcome>)> reply, CheckpointLimits limits = {},
    CheckpointProgress progress = {});

// Opens the manifest and verifies its exact chain without opening either store.
CoreResult<CheckpointManifest> verifyCheckpoint(const std::filesystem::path &directory,
    const CheckpointLineage &lineage, CheckpointLimits limits = {});

}
