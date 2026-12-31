#pragma once

#include "app/AppPaths.h"
#include "core/FileRatingObservation.h"
#include "domain/CoreViews.h"
#include "domain/GenreSettings.h"
#include "domain/FilePlacements.h"
#include "domain/RatingIntents.h"
#include "musicdata/RecordShape.h"
#include "mpd/MpdCatalogue.h"

#include <atomic>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace muzaiten::domain {

struct CoreMpdArtist {
    std::string name;
    int albumCount = 0;
};

struct CoreMpdAlbum {
    std::string title;
    std::string albumArtistName;
    std::string date;
    std::string representativeDir;
    int trackCount = 0;
};

struct CoreMpdTrack {
    std::string path;
    std::string parentDir;
    std::string filename;
    std::string title;
    std::string artistName;
    std::string albumArtistName;
    std::string albumTitle;
    int trackNumber = 0;
    int discNumber = 0;
    std::int64_t durationMs = 0;
    std::string date;
    std::string mbArtistId;
    std::string mbAlbumArtistId;
    std::string mbReleaseId;
    std::string mbRecordingId;
    std::string mbTrackId;
};

namespace binding { class LocalBindingRestore; struct RecordingBucket; struct RecordingPreview; }
namespace detail { class GenerationLease; class LocalSnapshot; class Transaction; struct PairProtocol; }
class CoreStore;
class SourceIndex;
class DomainCoordinator;
struct DomainStoreFixture;
struct CoreCommand;
struct ApplyFileBindings;
struct RatingPublicationRead;
struct CoreCommandOutcome;
struct ObservationIdentity;
struct ExtensionConversionManifest;
struct ExtensionConversionReport;

enum class CoreErrorCode {
    Unopened, UnsafePath, Busy, WrongApplication, UnknownSchema, Rejected, Cancelled, Storage,
    MigrationRequired, StaleRevision, WrongOwner, Unheld, ResourceRefused, Unrouted, RecoveryRequired, InvalidAncestry
};

enum class StoreOperation { None, OpenCore, OpenHistory, InspectHistory };

struct CoreError {
    CoreErrorCode code;
    std::string detail;
    int sqliteResult = 0;
    StoreOperation operation = StoreOperation::None;
};

template<class T>
using CoreResult = std::expected<T, CoreError>;

// A local directory coordinate, separate from every portable identity.
class GenerationId {
public:
    static GenerationId mint();
    static CoreResult<GenerationId> parse(std::string_view value);
    const std::string &text() const { return id; }

private:
    explicit GenerationId(std::string value) : id(std::move(value)) {}
    std::string id;
};

// Canonical portable TypeID check shared across checkpoint and selection readers.
bool isCanonicalTypeId(std::string_view value, std::string_view expectedPrefix);

// Canonical listener reconciliation invariant shared across activation receipt readers.
bool isConsistentActivationReconciliation(std::string_view reconciliation,
    std::string_view reconciledListener, std::string_view explicitListener);

// Canonical checkpoint lineage and recovery-point identifier invariant shared
// across activation and fresh-restore receipt readers.
bool isCanonicalReceiptLineage(std::string_view sourceInstallation,
    std::string_view sourceCoreOrigin, std::string_view sourceHistoryOrigin,
    std::string_view installedInstallation,
    std::string_view installedCoreOrigin, std::string_view installedHistoryOrigin,
    std::string_view pointGeneration);

class CorePath {
public:
    const GenerationId &generationId() const { return generation; }
    const AppPaths::Profile &profilePaths() const { return profile; }
    std::string filePath() const;

    // An explicit path, when supplied, must name the selected Core file exactly.
    static CoreResult<CorePath> checked(const AppPaths::Profile &profile, const GenerationId &generation,
        std::string_view explicitFile = {});

private:
    friend class CoreStore;
    friend class DomainCoordinator;
    friend struct DomainStoreFixture;
    friend class detail::GenerationLease;
    friend class detail::LocalSnapshot;
    friend class HistoryPath;
    friend class HistoryStore;
    enum class StageKind { None, UsedGeneration, FreshProfile };
    CorePath(AppPaths::Profile selected, GenerationId identifier, std::filesystem::path path,
        StageKind stage = StageKind::None)
        : profile(std::move(selected)), generation(std::move(identifier)), file(std::move(path)), stageKind(stage) {}
    static CoreResult<CorePath> checkedStaging(const AppPaths::Profile &profile, const GenerationId &generation,
        std::string_view stageDirectory);
    static CoreResult<CorePath> checkedFreshStaging(const AppPaths::Profile &profile, const GenerationId &generation);
    CoreResult<void> recheck() const;
    bool isStaging() const { return stageKind != StageKind::None; }
    AppPaths::Profile profile;
    GenerationId generation;
    std::filesystem::path file;
    StageKind stageKind = StageKind::None;
};

struct CatalogueRecord {
    musicdata::RecordKind kind;
    musicdata::ByteView body; // canonical CBOR map without the record name envelope
};

// Source coordinates describe a passage already selected by a catalogue caller.
// They carry attribution only. The store validates each standalone record.
struct CatalogueSource {
    musicdata::Carrier carrier;
    std::string_view origin;
    std::string_view exportGeneration;
    std::string_view playlist;
    musicdata::ValueProfile profile = musicdata::ValueProfile::Muzaiten;
    bool verifiedDocument = false;
};

struct CatalogueBatch {
    static constexpr std::size_t maxRecords = 8192;
    static constexpr std::size_t maxBytes = 32 * 1024 * 1024;
    static constexpr std::size_t maxRecordBytes = 1024 * 1024;

    CatalogueSource source;
    std::span<const CatalogueRecord> records;
};

struct CoreInstallation {
    std::string localGeneration;
    std::string listener;
    std::string writerOrigin;
    std::uint64_t frontier;
};

struct EntityTarget {
    std::string id;
    auto operator<=>(const EntityTarget &) const = default;
};

struct LiteralTarget {
    std::string text;
    auto operator<=>(const LiteralTarget &) const = default;
};

struct LinkKey {
    std::string from, relation;
    std::variant<EntityTarget, LiteralTarget> to;
    auto operator<=>(const LinkKey &) const = default;
};

enum class ParentIssue { CrossKey, Cycle };
struct AssertionDiagnostic {
    ParentIssue issue;
    std::string child, parent;
    auto operator<=>(const AssertionDiagnostic &) const = default;
};

struct AssertionHeads {
    std::vector<std::string> ids;
    std::vector<AssertionDiagnostic> diagnostics;
};

using musicdata::LinkState;
struct LinkHeads {
    AssertionHeads heads;
    LinkState state = LinkState::Inactive;
    bool negative = false;
};

enum class AliasRelation { SameAs, SameListener };
struct InertAlias {
    LinkKey key;
    AliasInertReason reason;
    auto operator<=>(const InertAlias &) const = default;
};

struct AliasGroup {
    std::string canonical;
    std::vector<std::string> members;
    std::vector<InertAlias> inert;
};

struct AliasMember {
    AliasRelation relation;
    std::string id;
    auto operator<=>(const AliasMember &) const = default;
};

struct OriginTrustChange {
    std::string origin;
    bool trusted;
};

struct CoreInvalidation {
    std::vector<LinkKey> links;
    std::vector<AnnotationKey> annotations;
    std::vector<AliasMember> aliases;
    std::optional<OriginTrustChange> trust;
    std::vector<std::string> holdings;
};

struct CatalogueCommit {
    std::uint64_t frontier;
    bool changed;
    CoreInvalidation invalidation;
    // Private listing instances completed by disclosure joins.
    std::vector<std::string> changedListingInstances;
    std::vector<std::string> changedLocalFiles = {};
    std::optional<std::int64_t> changedFileRoot = {};
};

enum class UserTrust { Grant, Revoke };

struct Holding {
    std::optional<std::string> id;   // anonymous extensions have no portable ID
    std::string kind;               // actual kind, including inline "track" and "ext"
    musicdata::Bytes body;
    std::optional<std::string> release; // owning release for a held track
};

enum class CoreOpen { ReadSnapshot, ReusableRead, WriteExisting, Initialize, PeerSnapshot };

struct LocalDirectoryFile {
    std::string_view path, id;
    std::int64_t placementVersion;
    ScanFileSignature signature;
    bool pending;
    ScanReadWitness observed;
    // The exact capture for this placement, if it has completed.
    musicdata::ByteView archive;
    std::int64_t archiveSize = 0;
    std::int64_t durationMs = 0;
    std::string_view recording;
    bool adHoc = false;
};

struct CorePlaylist {
    std::int64_t row;
    musicdata::Value header;
    std::int64_t itemCount;
};

struct PublicCatalogueDisplay {
    std::string title;
    std::uint64_t durationMs = 0;
    bool hasCatalogueMetadata = false;
};

inline constexpr std::string_view playlistItemMetadataKind = "org.muzaiten.playlist-item/1";

struct CorePlaylistOccurrence {
    std::int64_t row, place;
    musicdata::Value body;
    musicdata::Value privateHints = {};
};

struct PlaylistEditorRow {
    std::int64_t row = 0;
    std::int64_t place = 0;
    musicdata::ByteView body;
    musicdata::ByteView legacyMatch;
    musicdata::ByteView editorMetadata;
    std::optional<std::string_view> comment;
};

struct QueueMetadata {
    std::string key, name;
    std::int64_t currentIndex = -1, playNextIndex = -1;
    std::string sourceKind = "queue", sourcePlaylist, sourceName;
    std::int64_t savedAt = 0;
    std::string radioSession;
};

struct CoreQueueSummary {
    std::string id, role, key, name, sourceKind, sourceName;
    std::int64_t savedAt, currentIndex, trackCount;
};

struct CoreQueueDocument {
    std::string id, role;
    QueueMetadata metadata;
    std::int64_t ringSequence;
    std::vector<CorePlaylistOccurrence> occurrences;
};

struct LocalDirectoryVisitor {
    std::function<void(std::string_view)> directory;
    std::function<void(const LocalDirectoryFile &)> file;
    // Reports files as the catalogue recorded them. The visit then never touches
    // their storage, and a file that has since changed or vanished is included.
    bool recordedOnly = false;
};

struct LocalCatalogueRevision {
    std::string localGeneration;
    std::string writerOrigin;
    std::int64_t revision = -1;

    bool operator==(const LocalCatalogueRevision &) const = default;
};

struct LocalCatalogueFile {
    std::string path, file, observedRecording;
    std::int64_t placementVersion = 0;
    std::int64_t modified = 0;
    std::string observedRelease;
    musicdata::Value releaseFields;
    musicdata::Value performerFields;
    musicdata::Value workFields;

    struct Membership {
        std::string canonicalRecording, recording;
        SourceBinding source;
    };
    std::vector<Membership> memberships;
    bool scannerEdition = false;
    musicdata::Value observedReleaseLayout = {};
    std::vector<std::string> tagComposers = {};
};

struct LocalCatalogueReadOptions {
    bool includeRecordingFields = false;
    bool includeWorkFields = false;
};

enum class LocalCatalogueFileLookup { Matched, ManagedUnavailable, NotManaged };

struct LocalEdition {
    musicdata::Value layout;
    MetadataView metadata;
};

struct LocalArtistAliases {
    std::map<std::string, std::string, std::less<>> canonical;
    bool complete = true;
};

enum class LegacyIdentityCommitStage {
    BeforeRootsLock,
    AfterVerification,
};
using LegacyIdentityCommitHook = std::function<void(LegacyIdentityCommitStage)>;
LegacyIdentityCommitHook setLegacyIdentityCommitHookForTesting(LegacyIdentityCommitHook hook);
using AdHocFileCommitHook = std::function<void()>;
AdHocFileCommitHook setAdHocFileCommitHookForTesting(AdHocFileCommitHook hook);
using ObservationAnnotationCommitHook = std::function<void()>;
ObservationAnnotationCommitHook setObservationAnnotationCommitHookForTesting(ObservationAnnotationCommitHook hook);

struct LocalFileSummaryRow {
    std::string_view fileId;
    std::int64_t placementVersion = 0;
    std::string_view path;
    ScanFileSignature signature;
    ScanReadWitness observed;
    std::string_view recording;
    bool hasSummary = false;
    std::string_view title;
    std::string_view artistName;
    std::string_view albumArtistName;
    std::string_view albumTitle;
    std::string_view titleSort;
    std::string_view artistSort;
    std::string_view albumArtistSort;
    std::string_view albumSort;
    std::string_view date;
    std::string_view originalDate;
    std::string_view codec;
    int trackNumber = 0;
    int discNumber = 0;
    std::int64_t durationMs = 0;
    int sampleRateHz = 0;
    int bitrateKbps = 0;
    int channels = 0;
    int bitDepth = 0;
    int fileRating = -1;
    bool hasRadioSummary = false;
    std::string_view genres;
    std::string_view mediaTags;
    std::string_view mbRecordingId;
    std::string_view mbReleaseGroupId;
    musicdata::ByteView archive;
    std::int64_t archiveSize = 0;
};

}
