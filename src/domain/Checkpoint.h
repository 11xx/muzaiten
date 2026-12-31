#pragma once

#include "core/ScanFile.h"
#include "domain/DomainCoordinator.h"
#include "musicdata/DocumentReader.h"

#include <chrono>
#include <map>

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

enum class CheckpointMode { Advance, Compact, Rollover };
enum class CheckpointPhase { Pinned, BeforeSegment, SegmentDurable, BeforeManifest, ManifestVisible, SegmentStaged };
using CheckpointProgress = std::function<void(CheckpointPhase)>;

// The stores hold other records than the last point although their counters are equal.
inline constexpr const char *checkpointDiverged = "Store data changed without an advancing source frontier";
// The stores are older than the last point.
inline constexpr const char *checkpointBehind = "Paired stores are behind the published checkpoint";

struct CheckpointLimits {
    // Time depends on what else the machine does. The growth of the WAL files is
    // what a pinned read costs, and has its own limit.
    std::chrono::milliseconds pinnedTime = std::chrono::hours(3);
    std::uint64_t walGrowthBytes = 512ULL << 20;
    std::uint64_t scratchBytes = 8ULL << 30;
    std::uint64_t decodedBytes = 8ULL << 30;
    std::uint64_t serializedBytes = 2ULL << 30;
    std::size_t verifierBytes = 2048ULL << 20;
};

struct CheckpointMetrics {
    std::chrono::milliseconds drain{}, pin{}, snapshot{}, materialize{}, verify{};
    std::uint64_t walGrowthBytes = 0, scratchBytes = 0, decodedBytes = 0, serializedBytes = 0;
    // Record bodies that the capture wrote to its scratch database.
    std::uint64_t storedBodies = 0;
};

// Names the exact writes that a point holds. Each write leaves a random stamp in
// its store, so equal stamps prove the same state where equal counters do not: a
// library restored from a backup counts on from older numbers.
struct CheckpointSource {
    std::string point; // SHA-256 of the point's last segment
    std::string coreStamp, historyStamp;

    bool operator==(const CheckpointSource &) const = default;
};

struct CheckpointKnown {
    CheckpointSource source;
    // The files as they were when the point was last read. Without them the
    // files of the point are read again.
    std::map<std::filesystem::path, ScanReadWitness> files;
};

struct CheckpointOutcome {
    CheckpointManifest manifest;
    CheckpointMetrics metrics;
    // File identities for the manifest and each verified member of its current chain.
    std::map<std::filesystem::path, ScanReadWitness> verifiedFiles;
    CheckpointSource source;
    bool published = false;
    // The stores or the files of the point were read, not only recognized.
    bool compared = false, filesRead = false;
};

struct CheckpointDirectoryIdentity {
    std::uint64_t device, inode;
    auto operator<=>(const CheckpointDirectoryIdentity &) const = default;
};

struct CheckpointFileExportOutcome {
    CheckpointManifest manifest;
    CheckpointMetrics metrics;
    std::filesystem::path file;
};

// The isolated caller supplies a private recovery folder. Advance protects a
// pinned cut. Compact republishes the effective state of the existing chain as
// a standalone root. Rollover publishes a standalone root when possible and
// otherwise keeps the earliest verified ancestor prefix needed for closure plus
// one consolidated child segment. A rollover of a known state reads the files
// of its point only, or nothing when these are unchanged too.
CoreResult<DomainRequest> checkpoint(DomainCoordinator &owner, muzaiten::native::AliveToken requester,
    std::filesystem::path directory, CheckpointMode mode,
    std::function<void(CoreResult<CheckpointOutcome>)> reply, CheckpointLimits limits = {},
    CheckpointProgress progress = {}, std::optional<CheckpointDirectoryIdentity> expectedDirectory = {},
    std::optional<CheckpointKnown> known = {});

// Exports a standalone one-file recovery checkpoint at outputFile without
// replacing an existing path or altering any configured recovery folder. Fails
// explicitly when no lossless standalone one-file representation exists.
CoreResult<DomainRequest> exportCheckpointFile(DomainCoordinator &owner, muzaiten::native::AliveToken requester,
    std::filesystem::path outputFile,
    std::function<void(CoreResult<CheckpointFileExportOutcome>)> reply,
    CheckpointLimits limits = {});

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
enum class CheckpointDiscovery { Best, IncludeEarlier };

CoreResult<CheckpointRecoveryScan> discoverCheckpoints(const std::filesystem::path &directory,
    CheckpointLimits limits = {}, const std::function<bool()> &cancelled = {},
    CheckpointDiscovery mode = CheckpointDiscovery::Best);
CoreResult<CheckpointRecoveryPoint> inspectCheckpoint(const std::filesystem::path &directory,
    const CheckpointLineage &lineage, const musicdata::BundleRecoveryPoint &point,
    CheckpointLimits limits = {}, const std::function<bool()> &cancelled = {});

}
