#pragma once

#include "domain/DomainCoordinator.h"
#include "musicdata/DocumentReader.h"

#include <chrono>

namespace muzaiten::musicdata { class RecordVisitor; }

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

CoreResult<void> readCheckpointSelection(const std::filesystem::path &directory,
    const CheckpointManifest &manifest, musicdata::RecordVisitor &visitor, CheckpointLimits limits,
    const std::function<bool()> &cancelled);

enum class CheckpointPointKind { Current, Retained, Prefix };

struct CheckpointRecoveryPoint {
    CheckpointManifest manifest;
    CheckpointPointKind kind;
    // Manifest tip that declares the omitted segments, when known.
    std::optional<musicdata::BundleRecoveryPoint> suffixThrough;
    std::vector<musicdata::BundleRecoveryPoint> unrecoveredSuffix;
};

struct CheckpointRecoveryLineage {
    CheckpointLineage lineage;
    enum class Current { Verified, Missing, Damaged } current = Current::Missing;
    std::string currentIssue;
    std::optional<std::vector<musicdata::BundleRecoveryPoint>> unverifiedCurrentSuffix;
    std::vector<CheckpointRecoveryPoint> points;
};

struct CheckpointRecoveryScan {
    std::vector<CheckpointRecoveryLineage> lineages;
    std::uint64_t serializedBytes = 0, decodedBytes = 0;
    std::size_t segmentsVerified = 0;
};

// Finds published lineages and their best verified points. An exact lookup
// verifies only the named lineage and returns the requested point or an error.
// Discovery budgets are shared across all reads in the request.
CoreResult<CheckpointRecoveryScan> discoverCheckpoints(const std::filesystem::path &directory,
    CheckpointLimits limits = {}, const std::function<bool()> &cancelled = {});
CoreResult<CheckpointRecoveryPoint> inspectCheckpoint(const std::filesystem::path &directory,
    const CheckpointLineage &lineage, const musicdata::BundleRecoveryPoint &point,
    CheckpointLimits limits = {}, const std::function<bool()> &cancelled = {});

}
