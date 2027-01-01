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
    // Held releases whose body or evidence changed. Empty when the commit can
    // change catalogue rows of files that none of these fields lead to.
    std::optional<std::vector<std::string>> changedReleases = {};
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

// Live compares each file with its storage and leaves out one that has changed
// or vanished. Recorded reports files as the catalogue recorded them and never
// touches their storage.
enum class FileCheck { Live, Recorded };

struct LocalDirectoryVisitor {
    std::function<void(std::string_view)> directory;
    std::function<void(const LocalDirectoryFile &)> file;
    bool recordedOnly = false;
};

struct LocalCatalogueRevision {
    std::string localGeneration;
    std::string writerOrigin;
    std::int64_t revision = -1;

    bool operator==(const LocalCatalogueRevision &) const = default;
};

struct LocalCatalogueFile {
    std::string path, file;
    // The recording that the scan gave the file. For a moved file whose own
    // recording stepped back it is the song that the file was before.
    std::string observedRecording;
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
    // Carried from an older library and not read by a scan yet. The credits
    // name artists without artist IDs.
    bool carried = false;
    // The recorded position of a carried file and the scanned one of a moved file.
    int medium = 0, position = 0;
};

struct LocalCatalogueReadOptions {
    bool includeRecordingFields = false;
    bool includeWorkFields = false;
    // Visits only these files, in the order of a complete visit.
    const std::vector<std::string> *files = nullptr;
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

// Thread-confined connection. A ReadSnapshot pins one committed SQLite read
// transaction for its lifetime. A ReusableRead handle stays outside any SQLite
// transaction between ReadSnapshotScope lifetimes. Cancellation callbacks must
// not re-enter it.
class CoreStore {
    struct Connection;
public:
    class ReadSnapshotScope {
    public:
        ReadSnapshotScope() = default;
        ~ReadSnapshotScope();
        ReadSnapshotScope(ReadSnapshotScope &&) noexcept;
        ReadSnapshotScope &operator=(ReadSnapshotScope &&) noexcept;
        ReadSnapshotScope(const ReadSnapshotScope &) = delete;
        ReadSnapshotScope &operator=(const ReadSnapshotScope &) = delete;

    private:
        friend class CoreStore;
        explicit ReadSnapshotScope(Connection *owner) : connection(owner) {}
        Connection *connection = nullptr;
    };

    class ExcludedDirectoriesScope {
    public:
        ExcludedDirectoriesScope() = default;
        ExcludedDirectoriesScope(const CoreStore &store, const std::vector<std::string> *patterns) noexcept
            : m_store(&store), m_previous(store.m_scopedExcludedDirectories)
        {
            store.m_scopedExcludedDirectories = patterns;
        }
        ~ExcludedDirectoriesScope()
        {
            if (m_store) m_store->m_scopedExcludedDirectories = m_previous;
        }
        ExcludedDirectoriesScope(const ExcludedDirectoriesScope &) = delete;
        ExcludedDirectoriesScope &operator=(const ExcludedDirectoriesScope &) = delete;

    private:
        const CoreStore *m_store = nullptr;
        const std::vector<std::string> *m_previous = nullptr;
    };

    static CoreResult<CoreStore> open(const CorePath &path);
    static CoreResult<CoreStore> openReusableReader(const CorePath &path);
    static CoreResult<CoreStore> openBoundedSnapshot(const CorePath &path,
        const std::function<bool()> &cancelled, unsigned maxVmSteps);
    CoreResult<ReadSnapshotScope> beginSnapshot(const CorePath &path);
    bool matchesPath(const CorePath &path) const;
    void shrinkMemory() const;
    ~CoreStore();
    CoreStore(CoreStore &&) noexcept;
    CoreStore &operator=(CoreStore &&) noexcept;

    CoreResult<CoreInstallation> installation() const;
    CoreResult<int> storeSchemaVersion() const;
    static bool isGenerationLocked(const CorePath &path);
    CoreResult<ExtensionConversionReport> planExtensionObservationConversion(
        const std::vector<ExtensionConversionManifest> &manifests,
        bool liveInstanceDetected = false,
        const std::function<bool()> &cancelled = {}) const;
    CoreResult<std::optional<FileScanToken>> fileRoot(std::string_view absoluteRoot) const;
    CoreResult<std::optional<FilePlacement>> filePlacement(std::int64_t root, std::string_view relativePath) const;
    CoreResult<std::vector<FilePlacement>> filePlacements(std::int64_t root, std::string_view after,
        unsigned limit, FilePlacementFilter filter = FilePlacementFilter::All) const;

    CoreResult<std::vector<PendingFileRead>> pendingFileReads(std::string_view directory, unsigned limit) const;
    CoreResult<std::optional<PendingFileRead>> pendingFileRead(std::string_view absolutePath) const;
    CoreResult<int> pendingFileCount() const;

    // Views passed to the visitor are valid only for the duration of the callback.
    // A missing scope means no source directories are configured.
    CoreResult<void> visitLocalDirectory(std::string_view directory,
        const std::optional<std::vector<std::string>> &enabledRoots,
        const LocalDirectoryVisitor &visit, const std::function<bool()> &cancelled = {},
        const std::vector<std::string> *excludedDirectories = nullptr) const;
    // Visits the native path of every recorded file beneath a directory, at any
    // depth, without touching storage. Paths under one source root arrive in
    // order; overlapping roots can repeat a path. Returns false when more than
    // maxFiles rows match, after visiting the first maxFiles.
    CoreResult<bool> visitLocalDirectoryTree(std::string_view directory,
        const std::optional<std::vector<std::string>> &enabledRoots, std::size_t maxFiles,
        const std::function<void(std::string_view path)> &visit, const std::function<bool()> &cancelled = {},
        const std::vector<std::string> *excludedDirectories = nullptr) const;
    CoreResult<void> visitLocalFile(std::string_view path, const FilePlacementHandle &file,
        const std::function<void(const LocalDirectoryFile &)> &visit, bool allowNewerVersion = false,
        FileCheck check = FileCheck::Live) const;
    CoreResult<void> visitLocalFileRatingArchives(std::span<const FilePlacementHandle> files,
        const std::function<void(std::size_t index, musicdata::ByteView archive, std::int64_t archiveSize)> &visit,
        const std::function<bool()> &cancelled = {}) const;
    CoreResult<void> visitLocalFileRatings(std::span<const FilePlacementHandle> files,
        const std::function<void(std::size_t index, int rating0To100)> &onSummaryRating,
        const std::function<void(std::size_t index, musicdata::ByteView archive, std::int64_t archiveSize)> &onFallbackArchive,
        const std::function<bool()> &cancelled = {}) const;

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
    CoreResult<void> visitLocalFileSummaries(const std::optional<std::vector<std::string>> &enabledRoots,
        const std::function<void(const LocalFileSummaryRow &)> &visit,
        const std::function<bool()> &cancelled = {},
        const std::vector<std::string> *excludedDirectories = nullptr,
        const std::vector<std::string> *files = nullptr) const;
    // The files whose summary and witness are stored with the version of their
    // capture, in the order of their rows and without the recording. It reads no
    // capture: whoever asks knows the files with a current one, for example
    // from a list built at the same catalogue revision.
    CoreResult<void> visitStoredFileSummaries(const std::function<bool(std::string_view)> &wanted,
        const std::function<void(const LocalFileSummaryRow &)> &visit,
        const std::function<bool()> &cancelled = {}) const;
    CoreResult<void> visitCapturedLocalFile(std::string_view path, const std::optional<ScanReadWitness> &expected,
        const std::function<void(const LocalDirectoryFile &)> &visit,
        const std::optional<ScanReadWitness> &observedLive = {}) const;

    // Where each file is or was, in no particular order. Unknown IDs are left out.
    CoreResult<std::vector<std::string>> localFilePaths(const std::vector<std::string> &files) const;
    // Local files whose catalogue rows can differ between two revisions, or
    // nothing when this process did not list every commit between them.
    CoreResult<std::optional<std::vector<std::string>>> changedCatalogueFiles(std::int64_t from, std::int64_t to) const;
    // Carried files come last.
    CoreResult<void> visitLocalCatalogue(const std::optional<std::vector<std::string>> &enabledRoots,
        const std::function<void(LocalCatalogueFile)> &visit, const std::function<bool()> &cancelled,
        LocalCatalogueReadOptions options = {},
        const std::vector<std::string> *excludedDirectories = nullptr) const;
    CoreResult<LocalCatalogueFileLookup> visitLocalCatalogueFile(std::string_view path,
        const std::optional<std::vector<std::string>> &enabledRoots,
        const std::function<void(const LocalDirectoryFile &,
                                 const std::vector<LocalCatalogueFile::Membership> &)> &visit) const;
    // Evidence IDs of older library rows whose files Core can offer before a
    // scan reads them. See CarryLegacyFiles.
    CoreResult<std::vector<std::string>> legacyFilesToCarry(std::span<const std::string> enabledRoots,
        const std::function<bool()> &cancelled = {}) const;
    CoreResult<void> visitBridgedLocalFiles(
        const std::function<void(std::string_view file, std::string_view locator, std::string_view recording,
            const musicdata::Value &columns)> &visit) const;
    CoreResult<void> visitBridgedLocalFileByPath(std::string_view nativePath,
        const std::function<void(std::string_view file, std::string_view recording,
            const musicdata::Value &columns)> &visit) const;
    CoreResult<void> visitBridgedLocalFile(std::string_view file, std::string_view nativePath,
        const std::function<void(std::string_view recording, const musicdata::Value &columns)> &visit) const;
    CoreResult<std::string> observedRecordingForPath(std::string_view path) const;
    // The recording that the library lists the file under when a scan gave it
    // `recording`. It differs for a moved file, which keeps its song.
    CoreResult<std::string> standingRecording(std::string_view file, std::string_view recording) const;
    // Returns the observed recording of a live captured placement, or an empty ID.
    CoreResult<std::string> currentObservedRecordingForPath(std::string_view path) const;
    CoreResult<LocalEdition> localEdition(std::string_view release, const CoreViewOptions &options) const;
    CoreResult<std::string> localArtistCanonical(std::string_view artist) const;
    CoreResult<LocalArtistAliases> localArtistAliases(std::size_t maxBytes,
        const std::function<bool()> &cancelled = {}) const;

    struct CurrentFileCapture {
        std::int64_t version;
        ScanFileSignature signature;
        std::string recording, evidence;
        std::optional<std::string> track;
        musicdata::Bytes archive;
        std::int64_t archiveSize;
        std::vector<std::pair<std::string, std::string>> subjectEvidence;
        std::optional<ScanReadWitness> witness = {};

        [[nodiscard]] std::expected<FileRatingObservation, MetadataBlob::DecodeError> ratingObservation() const;
    };
    static CoreResult<std::shared_ptr<const binding::LocalBindingRestore>> prepareLocalBindingRestore(
        const CorePath &destination, const GenerationId &former, std::string_view bundleDigest,
        const CatalogueBatch &bundle);

    CoreResult<std::optional<CurrentFileCapture>> currentFileCapture(std::string_view file) const;

    CoreResult<std::optional<RatingSelection>> ratingSelection(std::string_view absolutePath) const;
    CoreResult<std::vector<RatingReviewRow>> ratingReview(std::optional<std::int64_t> before) const;
    CoreResult<std::vector<RatingSplitChoice>> ratingSplits(std::string_view recording) const;
    CoreResult<std::vector<RatingReviewRow>> ratingDifferences(std::string_view recording,
        std::optional<std::string_view> split = {}) const;
    CoreResult<void> finishRatingRetirement(std::int64_t intent, std::string_view attempt);
    CoreResult<void> finishRatingCleanup(std::int64_t intent, std::string_view attempt);
    CoreResult<std::vector<RatingJournalEntry>> ratingJournals(std::int64_t after = 0) const;
    CoreResult<std::vector<RatingIntentStatus>> ratingIntents(std::string_view edit,
        std::int64_t after = 0, unsigned limit = maxRatingIntentPage) const;
    CoreResult<RatingMirrorClaim> ratingMirrorClaim(std::int64_t intent, std::string_view attempt) const;
    struct RatingIntentRootContext {
        std::string rootPath, relativePath;
        bool rootUnavailable = false;
        std::string rootDevice = {}, rootInode = {};
        std::vector<std::pair<std::string, std::string>> confirmedRoots = {};
    };
    CoreResult<std::optional<std::pair<std::string, std::string>>> ratingIntentPlacement(std::int64_t intent) const;
    CoreResult<std::optional<RatingIntentRootContext>> ratingIntentRoot(std::int64_t intent) const;

    struct PublicListingPairMatch {
        std::string listingId;
        std::string recordingId;
    };
    CoreResult<bool> hasOwnOriginTrust(std::string_view origin) const;
    CoreResult<std::optional<std::string>> observationIdentity(const ObservationIdentity &key) const;
    CoreResult<std::optional<PublicListingPairMatch>> publicListingPair(std::string_view service,
        std::string_view key, const CoreViewOptions &options = {}) const;
    CoreResult<std::optional<std::string>> recordingForHeldListing(std::string_view listing,
        const CoreViewOptions &options = {}) const;
    CoreResult<bool> hasPairedHistoryListen(std::string_view recordingId) const;
    static std::uint64_t observationCollisionRefusals();
    CoreResult<std::optional<Holding>> find(std::string_view id) const;
    CoreResult<bool> holdsOccurrence(std::string_view id) const;
    CoreResult<std::vector<Holding>> evidenceFor(std::string_view subject, std::string_view kind,
        unsigned limit) const;
    CoreResult<std::vector<Holding>> extensionsAbout(std::string_view subject, unsigned limit) const;

    CoreResult<LinkHeads> linkHeads(const LinkKey &key, AssertionTrust trust = {}) const;
    CoreResult<std::vector<std::pair<LinkKey, LinkHeads>>> fileBindingHeads(std::string_view file) const;
    // Includes committed private writer operations that leave the catalogue frontier unchanged.
    CoreResult<std::string> committedWriteStamp() const;
    CoreResult<LocalCatalogueRevision> localCatalogueRevision() const;
    CoreResult<GenreSettings> genreSettings() const;

    CoreResult<std::int64_t> mpdSourceId() const;
    CoreResult<std::string> mpdCatalogueRevision() const;
    CoreResult<std::vector<CoreMpdArtist>> mpdAlbumArtists() const;
    CoreResult<std::vector<CoreMpdAlbum>> mpdAlbumsForArtist(std::string_view artist) const;
    CoreResult<std::vector<CoreMpdTrack>> mpdTracksForArtist(std::string_view artist,
        const std::vector<std::string> &albums) const;
    CoreResult<void> visitMpdTracks(const std::function<bool(const CoreMpdTrack &)> &visit) const;

    CoreResult<std::optional<CoreQueueDocument>> currentQueue() const;
    CoreResult<std::optional<std::vector<CorePlaylistOccurrence>>> currentQueuePage(
        std::int64_t firstPlace, unsigned limit) const;
    CoreResult<std::vector<CoreQueueSummary>> savedQueueSummaries() const;
    CoreResult<std::vector<CoreQueueDocument>> savedQueues() const;
    CoreResult<std::optional<CoreQueueDocument>> queueDocument(std::string_view keyOrId) const;
    CoreResult<std::vector<CorePlaylist>> playlists() const;
    CoreResult<std::optional<CorePlaylist>> playlist(std::string_view id) const;
    CoreResult<std::vector<CorePlaylistOccurrence>> playlistOccurrences(std::string_view id) const;
    // All views are borrowed from the same snapshot for the duration of the callback.
    CoreResult<void> visitPlaylistEditorRows(std::string_view id,
        const std::function<void(const PlaylistEditorRow &)> &visit,
        const std::function<bool()> &cancelled) const;
    CoreResult<std::vector<std::pair<musicdata::RecordKind, musicdata::Value>>> playlistHistory(std::string_view id) const;
    CoreResult<std::string> resolvePlaylistRecording(std::string_view recording, std::string_view boundSource,
        const std::optional<std::vector<std::string>> &enabledRoots,
        const std::function<void(const LocalDirectoryFile &)> &visit, const std::function<bool()> &cancelled) const;
    // Row IDs of catalogue subjects, shared by the batch reads of one pinned
    // snapshot. Row IDs are not valid under any other snapshot.
    struct ResolvedSubject {
        std::int64_t row = 0;
        std::optional<std::int64_t> canonical; // Set when the subject belongs to a same-as group.
    };
    using ResolvedSubjects = std::map<std::string, ResolvedSubject, std::less<>>;
    // Canonical IDs under installation trust, in the order of the argument.
    CoreResult<std::vector<std::string>> canonicalRecordings(std::span<const std::string> recordings,
        const std::function<bool()> &cancelled = {}, ResolvedSubjects *known = nullptr) const;
    struct PlaylistRecordingQuery {
        std::string_view recording;
        std::string_view boundSource;
    };
    // Visits every query exactly once, in storage order rather than query order.
    CoreResult<void> resolvePlaylistRecordings(std::span<const PlaylistRecordingQuery> queries,
        const std::optional<std::vector<std::string>> &enabledRoots,
        const std::function<void(std::size_t index, std::string_view canonical,
            const LocalFileSummaryRow *summary, const LocalDirectoryFile *adHoc)> &visit,
        const std::function<bool()> &cancelled = {}, ResolvedSubjects *known = nullptr,
        FileCheck check = FileCheck::Live) const;
    CoreResult<bool> fileBindingWorkReady(const ApplyFileBindings &policy) const;
    CoreResult<bool> isRatingPublicationSuccessor(std::string_view fileId,
        const ScanReadWitness &heldWitness, const ScanReadWitness &liveWitness) const;
    CoreResult<AssertionHeads> annotationHeads(const AnnotationKey &key, AssertionTrust trust = {}) const;
    CoreResult<AliasGroup> canonical(AliasRelation relation, std::string_view member,
        AssertionTrust trust = {}) const;

    CoreResult<AnnotationView> groupedAnnotations(std::string_view listener, std::string_view subject,
        std::string_view kind, const CoreViewOptions &options = {}) const;
    CoreResult<PreferenceView> preferenceView(std::string_view listener, std::string_view subject,
        const CoreViewOptions &options = {}) const;
    CoreResult<std::vector<PersonalView>> personalViews(std::string_view listener,
        std::span<const std::string> subjects, const ActiveRatingPolicy &selection = {},
        const CoreViewOptions &options = {}) const;
    CoreResult<std::vector<ActiveRating>> activeRatings(std::string_view listener,
        std::span<const std::string> subjects, const ActiveRatingPolicy &selection = {},
        const CoreViewOptions &options = {}, ResolvedSubjects *known = nullptr) const;
    CoreResult<std::vector<ActivePreference>> activePreferences(std::string_view listener,
        std::span<const std::string> subjects, const CoreViewOptions &options = {},
        ResolvedSubjects *known = nullptr) const;
    CoreResult<std::map<std::string, ActiveRating, std::less<>>> allActiveRatings(std::string_view listener,
        const ActiveRatingPolicy &selection = {}, const CoreViewOptions &options = {},
        std::string_view subjectKind = {}) const;
    // Album ratings that a conversion kept from the legacy library, by album
    // artist and album title.
    using LegacyAlbumRatings = std::map<std::pair<std::string, std::string>, unsigned>;
    CoreResult<LegacyAlbumRatings> legacyAlbumRatings() const;
    struct ActiveRadioFlags {
        std::set<std::string, std::less<>> neverRadio;
        std::set<std::string, std::less<>> noLearn;
        std::set<std::string, std::less<>> contentPin;
    };
    CoreResult<ActiveRadioFlags> allActiveRadioFlags(std::string_view listener,
        const CoreViewOptions &options = {}) const;
    CoreResult<std::map<std::string, std::string, std::less<>>> allRecordingAliases(
        const std::function<bool()> &cancelled = {}) const;
    CoreResult<std::string> sameAsAliasStamp(const std::function<bool()> &cancelled = {}) const;
    CoreResult<CitationBasis> citationBasis(std::string_view revision, const CoreViewOptions &options = {}) const;
    CoreResult<IdentifierLookup> identifierLookup(std::string_view key, const CoreViewOptions &options = {}) const;
    CoreResult<SubjectIdentifiers> subjectIdentifiers(std::string_view subject, const CoreViewOptions &options = {}) const;
    CoreResult<PreferredIdentifier> preferredIdentifier(std::string_view subject,
        std::span<const std::string> namespaces, std::span<const std::string> keys = {},
        const CoreViewOptions &options = {}) const;
    CoreResult<MetadataView> metadataView(std::string_view subject, std::span<const MetadataSource> priorities = {},
        const CoreViewOptions &options = {}) const;
    CoreResult<PublicCatalogueDisplay> publicListingCatalogueDisplay(std::string_view listingId,
        std::string_view fallbackRecordingId = {}, const CoreViewOptions &options = {}) const;
    CoreResult<std::vector<RecordingSource>> recordingSources(std::string_view recording,
        const CoreViewOptions &options = {}) const;
    CoreResult<bool> ownsListing(std::string_view extension, std::string_view connection,
        std::string_view listing, std::span<const std::string> allowedServices = {}) const;
    CoreResult<bool> accountOwnsSubject(std::string_view extension, std::string_view account,
        std::string_view subject, const CoreViewOptions &options = {}) const;
    using ListingObservationOwner = domain::ListingObservationOwner;
    CoreResult<std::optional<ListingObservationOwner>> listingObservationOwner(std::string_view listing) const;
    CoreResult<std::vector<std::string>> listingCandidates(std::string_view after, unsigned limit) const;
    CoreResult<std::optional<std::string>> listingForResolvedSubject(std::string_view extension,
        std::string_view connection, std::string_view subject, const CoreViewOptions &options,
        std::span<const std::string> allowedServices = {}) const;
    CoreResult<std::vector<std::string>> listingResolvedSubjects(std::string_view extension,
        std::string_view connection, std::string_view listing, const CoreViewOptions &options = {},
        std::span<const std::string> allowedServices = {}) const;
    CoreResult<std::optional<std::string>> fileLocator(std::string_view fileId) const;
    struct LocalChromaprintCandidate {
        std::string fileId;
        std::string nativePath;
        std::string recording;
        std::int64_t durationMs = 0;
        bool hasChromaprint = false;
        bool adHoc = false;
    };
    CoreResult<std::vector<LocalChromaprintCandidate>> localFilesForFingerprinting(
        std::optional<std::string_view> fileFilter = std::nullopt,
        std::optional<std::string_view> pathFilter = std::nullopt) const;

    struct IndexedChromaprint {
        std::string fileId;
        std::string evidenceId;
        std::string recordingId;
        std::uint32_t algorithm = 2;
        std::uint64_t durationMs = 0;
        musicdata::Bytes fingerprint;
    };
    CoreResult<std::vector<IndexedChromaprint>> indexedChromaprints(
        std::optional<std::string_view> fileFilter = std::nullopt) const;
    CoreResult<bool> hasIndexedChromaprint(std::string_view fileOrListingId) const;
    CoreResult<std::vector<IndexedChromaprint>> chromaprintLshCandidates(
        std::string_view fileId, unsigned limit = 64) const;

    struct AudioMatchSummary {
        std::string recordingA;
        std::string recordingB;
        std::string fileA;
        std::string fileB;
        std::string linkId;
        std::string evidenceId;
        std::string state;
        std::string rule;
        std::uint32_t score = 0;
        std::uint64_t overlapMs = 0;
        std::int64_t offsetMs = 0;
    };
    CoreResult<std::vector<AudioMatchSummary>> audioMatchLinks(
        std::optional<std::string_view> stateFilter = std::nullopt) const;

    struct AuthorityStatus {
        std::size_t pendingRecordingMbids = 0;
        std::size_t resolvedSame = 0;
        std::size_t resolvedRedirect = 0;
        std::size_t resolvedNotFound = 0;
        std::size_t resolvedUnavailable = 0;
        std::size_t fingerprintedFiles = 0;
        std::size_t candidateAcoustIdLinks = 0;
        std::vector<std::string> enabledRoots = {};
    };
    CoreResult<AuthorityStatus> authorityStatus() const;
    CoreResult<std::vector<std::string>> pendingAuthorityRecordingKeys(unsigned limit = 100) const;
    CoreResult<std::vector<IndexedChromaprint>> filesPendingAcoustIdLookup(
        std::optional<std::string_view> fileFilter = std::nullopt, unsigned limit = 100) const;
    CoreResult<std::vector<std::string>> localPathsForContentProof(
        std::string_view wholeSha256,
        std::optional<std::tuple<std::string_view, std::int64_t, std::int64_t>> pcmKey = std::nullopt) const;
    CoreResult<std::vector<std::string>> similarCovers(std::string_view artwork, const CoreViewOptions &options = {}) const;

    struct ResolvedCoreArtwork {
        std::string sha256Hex;
        musicdata::Bytes placeholderBytes;
        musicdata::Bytes paletteBytes;
        std::string artworkId;
        int width = 0;
        int height = 0;

        bool operator==(const ResolvedCoreArtwork &) const = default;
    };

    struct SubjectArtworkResolution {
        std::vector<ResolvedCoreArtwork> direct;
        std::vector<std::string> localFilePaths;
        std::vector<ResolvedCoreArtwork> similarNeighbors;

        bool operator==(const SubjectArtworkResolution &) const = default;
    };

    CoreResult<SubjectArtworkResolution> resolveArtworkForSubject(
        std::string_view recordingId,
        std::string_view releaseId = {},
        bool preferRelease = true,
        const CoreViewOptions &options = {}) const;
    CoreResult<std::vector<CatalogueView>> catalogueViews(std::span<const std::string> subjects,
        std::span<const MetadataSource> priorities = {}, const CoreViewOptions &options = {}) const;

    CoreResult<binding::RecordingPreview> previewRecordingBinding(const binding::RecordingBucket &bucket,
        const std::function<bool()> &cancelled = {}) const;

private:
    friend class DomainCoordinator;
    friend struct DomainStoreFixture;
    friend struct detail::PairProtocol;
    // Accepts forwarded records. The caller of setUserTrust has already
    // obtained local authority to change the installation's user basis.
    CoreResult<CatalogueCommit> accept(const CatalogueBatch &batch,
        const std::function<bool()> &cancelled = {});
    CoreResult<CatalogueCommit> setUserTrust(std::string_view origin, UserTrust decision,
        const std::function<bool()> &cancelled = {});

    friend class HistoryStore;
    static CoreResult<CoreStore> open(const CorePath &path, CoreOpen mode,
        std::shared_ptr<detail::GenerationLease> lease, bool paired = false,
        const std::function<bool()> &cancelled = {}, unsigned maxReadVmSteps = 0);
    CoreResult<CoreCommandOutcome> execute(const CoreCommand &command, const std::function<bool()> &cancelled,
        bool &invalidated, CoreCommandOutcome *unpublishedEnqueue = nullptr);
    CoreResult<std::string> editGenreSettings(const GenreSettingsEdit &edit, const std::function<bool()> &cancelled);
    CoreResult<bool> applyMpdImport(const MpdCatalogue::Step &step, const std::function<bool()> &cancelled);
    CoreResult<void> recordRatingJournal(const RatingMirrorClaim &claim, std::string_view manifest);
    CoreResult<bool> hasUnbackfilledFileSummaries() const;
    CoreResult<std::size_t> backfillFileSummaries(unsigned limit, const std::function<bool()> &cancelled = {});
    CoreResult<void> fenceRatingPublication(const RatingMirrorClaim &claim, const std::function<void()> &publish);
    CoreResult<RatingPublicationSettlement> settleRatingPublication(std::int64_t intent, std::string_view attempt,
        RatingIntentState state, bool journal, const RatingPublicationRead *published, bool &invalidated,
        bool &captured, bool fileModified = true,
        const std::optional<RatingConflictWitness> &conflictWitness = {});
    void startSourceIndex(std::shared_ptr<std::atomic<std::shared_ptr<const SourceIndex>>> output,
        const GenerationId &generation, const std::function<bool()> &cancelled);
    void commitSources(detail::Transaction &tx, const CatalogueCommit &change,
        const std::function<bool()> &cancelled);
    template<class Call> auto queryView(const CoreViewOptions &options, Call call) const;
    explicit CoreStore(std::unique_ptr<Connection> connection);
    std::unique_ptr<Connection> db;
    mutable const std::vector<std::string> *m_scopedExcludedDirectories = nullptr;
};

}
