#pragma once

#include "native/JsonFwd.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace muzaiten::domain {

inline constexpr std::string_view identityConversionSchema = "muzaiten-s1-identity-conversion/1";
inline constexpr std::string_view identityConversionRule = "org.muzaiten.s1-identity-conversion/1";
inline constexpr std::string_view identityConversionSentinelPrefix = "s1-identity-conversion/1:";
inline constexpr std::string_view identityConversionChunkPrefix = "s1-identity-conversion-chunk/1:";
// Shared decoded-value budget enforced by both conversion receipt writers and readers.
inline constexpr std::size_t conversionReceiptMaxDecodedBytes = 32 * 1024 * 1024;
// Maximum inline or per-chunk serialized report payload size, well under the decoded budget.
inline constexpr std::size_t conversionReceiptChunkTargetBytes = 4 * 1024 * 1024;
// Hard upper bound on chunk count and total reassembled report JSON size across chunks.
inline constexpr std::size_t conversionReceiptMaxChunkCount = 16;
inline constexpr std::size_t conversionReceiptMaxTotalReportBytes =
    conversionReceiptChunkTargetBytes * conversionReceiptMaxChunkCount;

struct ExtensionConversionServiceItem {
    std::string subjectKind;
    std::string service;
    std::string item;
    std::optional<bool> playable = std::nullopt;

    bool operator==(const ExtensionConversionServiceItem &) const = default;
};

struct ExtensionConversionManifest {
    std::string id;
    std::vector<std::string> services;
    std::vector<ExtensionConversionServiceItem> serviceItems;

    [[nodiscard]] bool hasServiceMap() const { return !services.empty() && !serviceItems.empty(); }
    [[nodiscard]] std::string_view primaryService() const
    {
        return services.empty() ? std::string_view{} : std::string_view(services.front());
    }
    [[nodiscard]] bool declaresService(std::string_view service) const;
    [[nodiscard]] std::optional<ExtensionConversionServiceItem> serviceItemFor(std::string_view subjectKind) const;
    [[nodiscard]] std::optional<ExtensionConversionServiceItem> playableServiceItem() const;

    bool operator==(const ExtensionConversionManifest &) const = default;
};

struct ExtensionConversionCounts {
    std::uint64_t recordingsPreserved = 0;
    std::uint64_t recordingsMergedSameAs = 0;
    std::uint64_t observationPairConflict = 0;
    std::uint64_t collisionGroupsResolved = 0;
    std::uint64_t extensionOwnerRowsPromoted = 0;
    std::uint64_t unprovedAccountRows = 0;
    std::uint64_t listingsKeptPublic = 0;
    std::uint64_t listingsMintedPublic = 0;
    std::uint64_t listingsLinkedSameAs = 0;
    std::uint64_t mahafAccountListingsLinked = 0;
    std::uint64_t releasesRemapped = 0;
    std::uint64_t releasesQuarantinedOlak = 0;
    std::uint64_t artistsRemappedPublic = 0;
    std::uint64_t artistsRetiredFabricated = 0;
    std::uint64_t artistsMintedLocalCredit = 0;
    std::uint64_t catalogueMetadataEmitted = 0;
    std::uint64_t listingOfLinksEmitted = 0;
    std::uint64_t identifiedByLinksEmitted = 0;
    std::uint64_t chromaprintsCopied = 0;
    std::uint64_t legacyPrivateMetadataRetained = 0;
    std::uint64_t legacyPrivateImagesFlagged = 0;
    std::uint64_t queueUrisCheckedUnchanged = 0;
    std::uint64_t playlistOccurrencesRoutable = 0;
    std::uint64_t skippedUnmapped = 0;
    std::uint64_t skippedInvalidKey = 0;
    std::uint64_t anomalies = 0;

    bool operator==(const ExtensionConversionCounts &) const = default;
};

struct LoadedConversionManifest {
    std::string id;
    std::vector<std::string> services;

    bool operator==(const LoadedConversionManifest &) const = default;
};

struct MergedRecordingEntry {
    std::string kept;
    std::string aliased;
    std::string key;

    bool operator==(const MergedRecordingEntry &) const = default;
};

struct PairConflictEntry {
    std::string key;
    std::string kept;
    std::vector<std::string> conflicting;
    std::vector<std::string> annotations;

    bool operator==(const PairConflictEntry &) const = default;
};

struct CollisionSourceAssignment {
    std::optional<std::int64_t> subjectKind;
    std::string publicId;

    auto operator<=>(const CollisionSourceAssignment &) const = default;
};

struct ResolvedCollisionEntry {
    std::string extension;
    std::string account;
    std::string service;
    std::string item;
    std::string opaqueKey;
    std::string recordKind;
    std::string winner;
    std::vector<std::string> retiredIds;
    std::vector<CollisionSourceAssignment> sourceAssignments;

    bool operator==(const ResolvedCollisionEntry &) const = default;
};

struct V29MappingEntry {
    std::string extension;
    std::string account;
    std::string service;
    std::string item;
    std::string opaqueKey;
    std::int64_t subjectKind = 0;
    std::string recordKind;
    std::string publicId;

    auto operator<=>(const V29MappingEntry &) const = default;
};

struct CoordMappingEntry {
    int scope = 1;
    std::string extension;
    std::string account;
    std::string service;
    std::string item;
    std::string opaqueKey;
    std::string recordKind;
    std::string publicId;

    auto operator<=>(const CoordMappingEntry &) const = default;
};

struct QuarantinedReleaseEntry {
    std::string id;
    std::string extension;
    std::string account;
    std::string opaqueKey;
    std::string reason;

    bool operator==(const QuarantinedReleaseEntry &) const = default;
};

struct RetiredArtistLookupEntry {
    std::string extension;
    std::string account;
    std::string service;
    std::string item;
    std::string opaqueKey;
    std::string artistId;
    std::string reason;

    bool operator==(const RetiredArtistLookupEntry &) const = default;
};

struct UnprovedAccountRowEntry {
    std::string id;
    std::string extension;
    std::string account;
    std::string service;
    std::string item;
    std::string opaqueKey;
    std::string recordKind;
    std::string reason;

    bool operator==(const UnprovedAccountRowEntry &) const = default;
};

struct SkippedConversionRowEntry {
    std::string extension;
    std::string service;
    std::string item;
    std::string opaqueKey;
    std::string recordKind;
    std::string reason;

    bool operator==(const SkippedConversionRowEntry &) const = default;
};

struct ConversionAnomalyEntry {
    std::string code;
    std::string detail;
    std::vector<std::string> ids;

    bool operator==(const ConversionAnomalyEntry &) const = default;
};

struct ExtensionConversionReport {
    std::string schema = std::string(identityConversionSchema);
    std::string mode = "dry-run";
    std::string corePath;
    int schemaVersion = 0;
    std::uint64_t frontierBefore = 0;
    std::uint64_t frontierAfter = 0;
    std::string planDigest;
    std::uint64_t plannedActions = 0;
    bool alreadyConverted = false;
    bool changed = false;
    bool replayed = false;
    bool liveInstanceDetected = false;
    bool reportTruncated = false;
    std::vector<std::string> appliedSentinels;
    std::vector<LoadedConversionManifest> manifestsLoaded;
    ExtensionConversionCounts counts;
    std::vector<MergedRecordingEntry> mergedRecordings;
    std::vector<PairConflictEntry> pairConflicts;
    std::vector<ResolvedCollisionEntry> resolvedCollisions;
    std::vector<V29MappingEntry> retiredV29Mappings;
    std::vector<CoordMappingEntry> retiredCoordMappings;
    std::vector<QuarantinedReleaseEntry> quarantinedReleases;
    std::vector<RetiredArtistLookupEntry> retiredArtistLookups;
    std::vector<UnprovedAccountRowEntry> unprovedRows;
    std::vector<SkippedConversionRowEntry> skipped;
    std::vector<ConversionAnomalyEntry> anomalies;

    bool operator==(const ExtensionConversionReport &) const = default;
};

struct ConvertExtensionObservations {
    std::string confirmDigest;
    std::vector<ExtensionConversionManifest> manifests;
    std::int64_t at = 0;
};

struct ConversionReceipt {
    std::string planDigest;
    std::uint64_t frontierBefore = 0;
    std::uint64_t frontierAfter = 0;
    std::uint64_t plannedActions = 0;
    std::string reportJson;

    bool operator==(const ConversionReceipt &) const = default;
};

[[nodiscard]] bool isValidConversionDigest(std::string_view digest);
[[nodiscard]] native::Json extensionConversionReportJson(const ExtensionConversionReport &report);
[[nodiscard]] std::string serializeBoundedConversionReportJson(
    const ExtensionConversionReport &report,
    std::size_t maxBytes = conversionReceiptMaxTotalReportBytes);
[[nodiscard]] std::string formatExtensionConversionTable(const ExtensionConversionReport &report);

} // namespace muzaiten::domain
