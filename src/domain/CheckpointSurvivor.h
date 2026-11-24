#pragma once

#include "domain/Checkpoint.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace muzaiten::domain {

enum class SurvivorStoreKind { Core, History };

enum class SurvivorCutRelation {
    AtCut,
    AheadOfCut,
    BehindCut,
    ConflictingLineage,
    Divergent,
};

enum class SurvivorWitnessStatus {
    Matched,
    BaselineAbsent,
    UnacknowledgedCommits,
    Missing,
    WitnessAheadOfStore,
    TokenMismatch,
    OriginMismatch,
    Malformed,
};

enum class SurvivorChangeKind {
    Added,
    Disclosed,
    Changed,
    Removed,
    MissingFromSurvivor,
    OlderInSurvivor,
};

enum class SurvivorItemCategory {
    Holding,
    Section,
    Trust,
    GenreSetting,
    PortablePassage,
    OrderProposal,
    RuntimeEvent,
    ListenOccurrenceWitness,
};

enum class SurvivorUncertaintyKind {
    PeerStoreUnavailable,
    PeerFilePresentUninspected,
    PeerWitnessUnverifiable,
    InFlightPairWork,
    QuarantinedPairWork,
    UnsettledRatingPublication,
    PendingDeliveryAssociation,
    DerivedCountsNotCurrent,
    UnacknowledgedLocalCommits,
    UncommittedWalTail,
    HotJournalRolledBack,
    WitnessInconsistent,
    CheckpointPrefixSelected,
    CheckpointListenerUnknown,
    PeerOriginUnbound,
    NonPortableChangesPossible,
};

struct SurvivorPeerPin {
    std::string origin;
    std::uint64_t serial = 0;
    std::string token;
    auto operator<=>(const SurvivorPeerPin &) const = default;
};

struct SurvivorWitnessReport {
    SurvivorWitnessStatus status = SurvivorWitnessStatus::BaselineAbsent;
    bool filePresent = false;
    std::uint64_t committedStampSerial = 0;
    std::optional<std::uint64_t> acknowledgedSerial;
    std::optional<std::string> acknowledgedToken;
    std::optional<SurvivorPeerPin> peerPin;
    std::string detail;
};

struct SurvivorWalReport {
    bool walPresent = false;
    std::uint64_t walBytes = 0;
    bool shmPresent = false;
    bool journalPresent = false;
    std::uint64_t journalBytes = 0;
    std::uint64_t committedWalFrames = 0;
    std::uint64_t committedWalTransactions = 0;
    bool uncommittedWalTail = false;
    bool hotJournalRolledBack = false;
};

struct SurvivorPairState {
    // Core-side pair ledger (present for Core schema >= 5).
    std::optional<std::uint64_t> admitted;
    std::optional<std::uint64_t> settled;
    std::optional<std::uint64_t> quarantined;
    std::optional<std::string> firstQuarantine;
    // History-side pair receipts (present for History schema >= 2).
    std::optional<std::uint64_t> applied;
    std::optional<std::uint64_t> maxReceiptCoreFrontier;
    std::optional<std::uint64_t> receiptQuarantined;
    bool receiptSequenceBroken = false;
    bool countsDirty = false;
};

inline constexpr std::size_t maxSurvivorReportedChanges = 65536;
inline constexpr std::size_t maxSurvivorPendingPairEvents = 4096;
inline constexpr std::size_t maxSurvivorPendingListensPerEvent = 1024;

struct SurvivorPendingPairEvent {
    std::uint64_t sequence = 0;
    std::uint64_t coreFrontier = 0;
    std::optional<std::string> commandId;
    bool hasMixedObservation = false;
    std::size_t pendingHistoryRecords = 0;
    std::uint64_t pendingListenCount = 0;
    bool pendingListenIdsTruncated = false;
    std::vector<std::string> pendingListenIds;
};

struct SurvivorInFlightWork {
    std::uint64_t pendingPairEventCount = 0;
    bool pendingPairEventsTruncated = false;
    std::size_t maxPendingPairEvents = 0;
    std::size_t maxPendingListensPerEvent = 0;
    std::vector<SurvivorPendingPairEvent> pendingPairEvents;
    std::uint64_t unsettledRatingPublications = 0;
    std::uint64_t pendingDeliveryAssociations = 0;
};

struct SurvivorIdentity {
    SurvivorStoreKind store = SurvivorStoreKind::Core;
    std::string installation;
    std::string localListener;
    std::string coreOrigin;
    std::optional<std::string> historyOrigin;
    std::uint64_t frontier = 0;
    int schemaVersion = 0;
};

struct SurvivorChange {
    SurvivorItemCategory category = SurvivorItemCategory::Holding;
    SurvivorChangeKind kind = SurvivorChangeKind::Added;
    std::string recordType;
    std::string id;
    std::string detail;
    auto operator<=>(const SurvivorChange &) const = default;
};

struct SurvivorUncertainty {
    SurvivorUncertaintyKind kind = SurvivorUncertaintyKind::PeerStoreUnavailable;
    std::string detail;
    auto operator<=>(const SurvivorUncertainty &) const = default;
};

struct SurvivorChangeSummary {
    std::uint64_t added = 0;
    std::uint64_t disclosed = 0;
    std::uint64_t changed = 0;
    std::uint64_t removed = 0;
    std::uint64_t missingFromSurvivor = 0;
    std::uint64_t olderInSurvivor = 0;
    bool truncated = false;
    bool hasForwardOnlyEvidence = false;
    std::size_t maxReportedChanges = 0;
    auto operator<=>(const SurvivorChangeSummary &) const = default;
};

struct InspectSurvivor {
    std::filesystem::path survivorFile;
    std::optional<SurvivorStoreKind> expectedStore;
    std::filesystem::path checkpointDirectory;
    CheckpointLineage lineage;
    musicdata::BundleRecoveryPoint point;
    bool acceptPrefix = false;
    std::optional<std::filesystem::path> leaseFile;
    std::optional<std::filesystem::path> scratchDirectory;
    std::size_t maxReportedChanges = 4096;
    std::size_t maxPendingPairEvents = 64;
    std::size_t maxPendingListensPerEvent = 64;
};

struct SurvivorInspectionReport {
    SurvivorIdentity survivor;
    CheckpointRecoveryPoint cut;
    SurvivorCutRelation relation = SurvivorCutRelation::Divergent;
    std::vector<std::string> lineageMismatches;
    std::vector<std::string> divergenceReasons;

    // A lone surviving store is never spliced into a restored pair.
    bool splicePermitted = false;
    bool peerFilePresent = false;
    bool closedWorkingCopyUsed = true;

    SurvivorWitnessReport witness;
    SurvivorWalReport wal;
    SurvivorPairState pair;
    SurvivorInFlightWork inFlight;

    SurvivorChangeSummary summary;
    std::vector<SurvivorChange> changes;
    std::vector<SurvivorUncertainty> uncertainties;
};

// Inspects one surviving Core or History database (with any retained WAL,
// journal, and accepted-write witness) against an exact verified checkpoint
// cut. Refuses active writers before creating any closed working copy and
// preserves all source bytes on every exit.
CoreResult<SurvivorInspectionReport> inspectSurvivor(const InspectSurvivor &request,
    CheckpointLimits limits = {}, const std::function<bool()> &cancelled = {});

}
