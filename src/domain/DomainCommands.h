#pragma once

#include "core/QueueRevision.h"
#include "core/ScanFile.h"
#include "domain/AuthorityTypes.h"
#include "domain/CatalogueObservationInterface.h"
#include "domain/HistoryStore.h"
#include "domain/IdentityConversion.h"
#include "domain/binding/FileContentProof.h"
#include "domain/binding/PlacementWalk.h"

class ExtensionHost;

namespace muzaiten::domain {

namespace binding { class FileContentProof; class LocalBindingRestore; }

struct CatalogueItem {
    musicdata::RecordKind kind;
    musicdata::Bytes body;
};

struct AdmitCatalogue {
    musicdata::Carrier carrier = musicdata::Carrier::Mlb;
    std::string origin, exportGeneration, playlist;
    musicdata::ValueProfile profile = musicdata::ValueProfile::Muzaiten;
    std::vector<CatalogueItem> records;
};

class AdmitObservation {
public:
    const PreparedCatalogueObservation *selection() const { return checked.get(); }

private:
    friend class ::ExtensionHost;
    explicit AdmitObservation(std::shared_ptr<const PreparedCatalogueObservation> selection)
        : checked(std::move(selection)) {}

    std::shared_ptr<const PreparedCatalogueObservation> checked;
};

struct SetOriginTrust {
    std::string origin;
    UserTrust decision;
};

struct RatingEdit { std::optional<unsigned> score; };
struct PreferenceEdit { std::optional<Preference> preference; };
using AnnotationValue = std::variant<RatingEdit, PreferenceEdit>;

struct AdmitObservationAnnotation {
    AdmitObservation observation;
    std::int64_t at;
    AnnotationValue value;
};

struct EditAnnotation {
    std::string listener, subject;
    std::int64_t at;
    AnnotationValue value;
    std::optional<std::vector<std::string>> expectedHeads = {};
};

// Rates one album. Every song that was scanned states a release of its own, so
// an album is the set of releases of its songs. All of them get the same act.
struct RateReleases {
    std::string listener;
    std::vector<std::string> releases;
    std::int64_t at;
    RatingEdit rating;
};

enum class RadioAnnotation { NeverRadio, NoLearn, ContentPin };
std::string_view radioAnnotationKind(RadioAnnotation key);

struct EditRadioAnnotations {
    RadioAnnotation key;
    std::int64_t at;
    std::vector<std::pair<std::string, bool>> values;
};

// Direct installation-local recording edit, with an explicit file selection.
struct EditLocalRating {
    RatingSelection selected;
    std::int64_t at;
    RatingEdit value;
    std::optional<std::vector<std::string>> expectedHeads = {};
    std::optional<std::string> expectedSubject = {};
};

struct ChangeRatingIntent {
    enum class Action { Claim, Cancel, Apply } action;
    std::int64_t intent;
    std::optional<std::string> previousAttempt;
    std::optional<std::int64_t> observedVersion = {};
    std::string observedBasis = {};
};

struct ResolveRatingDifference {
    RatingDifference selection;
    bool apply;
};

struct SplitRatingBinding {
    std::string acceptedLink;
};

struct FileTagCapture {
    std::string path, codec;
    std::int64_t size = 0, modified = 0, duration = 0;
    int bitrate = 0, sampleRate = 0, channels = 0, bitDepth = 0;
    std::vector<std::uint8_t> archive;
    std::int64_t archiveSize = 0;
    bool hasError = false;
};

struct RatingPublicationRead {
    ScanReadWitness witness;
    FileTagCapture tags;
    std::shared_ptr<const binding::FileContentProof> content = {};
};

struct CompleteFileCapture {
    FileCaptureTarget target;
    ScanReadWitness witness;
    FileTagCapture tags;
    std::shared_ptr<const binding::FileContentProof> content = {};
    std::optional<binding::RootIdentity> rootIdentity = {};
};

struct AdmitAdHocLocalFile {
    std::string nativePath;
    ScanReadWitness witness;
    FileTagCapture tags;
    std::optional<std::vector<std::string>> enabledRoots = {};
    std::optional<binding::AdHocContentProof> content = {};
};

struct AdHocFileAdmission {
    std::string file;
    std::int64_t version = 0;
    std::string recording;
    std::string canonicalRecording;
    std::string evidence;
    bool managed = false;
    ScanReadWitness witness{};

    bool operator==(const AdHocFileAdmission &) const = default;
};

struct DeferFileCapture {
    FileCaptureTarget target;
};

struct FinishFileScan {
    FileScanToken scan;
    bool succeeded;
    ScanRootAvailability availability = ScanRootAvailability::Unobserved;
    std::shared_ptr<const binding::PlacementWalk> walk = {};
};

inline constexpr std::size_t maxBindingRunChanges = 128;
inline constexpr std::size_t maxBindingRoots = 64;

struct ApplyFileBindings {
    std::string generation, stamp;
    std::uint64_t scanRun;
    std::vector<std::string> roots;
    bool fileTags, recordingMbids, localMoves, restoredBindings;
    std::size_t changeLimit;

    struct Selection {
        std::vector<std::string> fileClaims, recordingKeys;
    };
    std::optional<Selection> selection = {};
    bool localContentMatch = true;
};

struct StageFileBindingRestore {
    std::shared_ptr<const binding::LocalBindingRestore> proof;
};

struct FileCaptureAdmission {
    FilePlacementHandle handle;
    std::string recording, evidence;
};

struct PlaylistOccurrencePrivateMetadata {
    std::optional<std::string> query = {};
    std::optional<std::string> externalId = {};
    std::optional<std::int64_t> addedAt = {};
    std::optional<std::int64_t> modifiedAt = {};
    bool clearCandidates = false;
    std::optional<std::vector<std::string>> candidatePaths = {};
    std::optional<std::string> reviewStatus = {};
    bool clearExtensionOrigin = false;
    std::optional<std::string> extensionId = {};
    std::optional<std::string> service = {};
    std::optional<std::string> serviceKey = {};
    std::optional<std::string> mediaUri = {};
    std::optional<std::string> suppliedTitle = {};
    std::optional<std::string> suppliedArtist = {};
    std::optional<std::string> suppliedAlbum = {};
    std::optional<std::int64_t> suppliedDurationMs = {};
};

struct EntryProvenanceInput {
    std::string act;
    std::optional<std::string> via = {};
    std::optional<std::string> run = {};
};

// Draft-5 occurrence members. Core supplies and owns the id.
struct PlaylistOccurrenceInput {
    musicdata::Bytes body;
    std::optional<std::string> comment = {};
    std::optional<PlaylistOccurrencePrivateMetadata> privateMetadata = {};
    std::optional<EntryProvenanceInput> entryProvenance = {};
    bool commentTruncated = false;
};

struct CreatePlaylist {
    std::string name, description;
    std::string ordering = "manual", visibility = "private";
    bool collaborative = false, voting = false;
    std::vector<PlaylistOccurrenceInput> occurrences = {};
};

struct UpdatePlaylist {
    std::string playlist;
    std::optional<std::string> name, description;
    bool retire = false;
};

struct AppendPlaylistOccurrences {
    std::string playlist;
    std::vector<PlaylistOccurrenceInput> occurrences;
    // Absence appends. An explicit empty anchor requires an empty playlist.
    std::optional<std::string> afterOccurrence = {};
};
struct UpdatePlaylistOccurrence {
    std::string playlist, occurrence;
    PlaylistOccurrenceInput value;
};
struct UpdatePlaylistOccurrences {
    std::string playlist;
    std::vector<UpdatePlaylistOccurrence> updates;
};
struct RemovePlaylistOccurrences {
    std::string playlist;
    std::vector<std::string> occurrences;
};
struct ReorderPlaylistOccurrences {
    std::string playlist;
    std::vector<std::string> order;
};
struct RestorePlaylistOccurrences {
    std::string playlist;
    std::vector<std::string> order;
};

// The whole result of an edit in one act: rows that joined, left, moved or changed.
struct SavePlaylistOccurrences {
    std::string playlist;
    // The playlist revision that the listener saw. A later one refuses the save.
    std::string revision;
    // Every row of the result. Each empty entry takes the next new occurrence.
    std::vector<std::string> order;
    std::vector<PlaylistOccurrenceInput> occurrences = {};
    std::vector<UpdatePlaylistOccurrence> updates = {};
};

struct PlaylistCommand {
    std::variant<CreatePlaylist, UpdatePlaylist, AppendPlaylistOccurrences, UpdatePlaylistOccurrence,
        RemovePlaylistOccurrences, ReorderPlaylistOccurrences, RestorePlaylistOccurrences, UpdatePlaylistOccurrences,
        SavePlaylistOccurrences> body;
};

struct QueueOccurrenceInput {
    std::string id;
    PlaylistOccurrenceInput value;
    musicdata::Bytes privateHints = {};
};

struct ReplaceCurrentQueue {
    QueueMetadata metadata;
    std::vector<QueueOccurrenceInput> occurrences;
};
struct UpdateQueueCursor {
    std::string key;
    std::int64_t index, playNextIndex;
};
struct SaveNamedQueue {
    QueueMetadata metadata;
    std::vector<QueueOccurrenceInput> occurrences;
};
struct PushQueueBacklog {
    QueueMetadata metadata;
    std::vector<QueueOccurrenceInput> occurrences;
    bool radio = false;
    // Negative means unlimited.
    std::int64_t limit = -1;
};
struct RemoveQueueSnapshots { std::vector<std::string> keys; };
struct TrimQueueBacklogs { std::int64_t regularLimit, radioLimit; };

struct AppendQueueOccurrences {
    std::string extension, connection;
    bool playNext = false;
    std::vector<std::string> listingIds;
    std::vector<QueueOccurrenceInput> occurrences;
    // Host-owned manifest service names authorizing public listings (excluded from command fingerprint).
    std::vector<std::string> allowedServices = {};
};

struct QueueCommand {
    std::variant<ReplaceCurrentQueue, UpdateQueueCursor, SaveNamedQueue,
        PushQueueBacklog, RemoveQueueSnapshots, TrimQueueBacklogs, AppendQueueOccurrences> body;
};

struct ProposeListingLink {
    std::string extension, connection, listing, recording;
    musicdata::Bytes evidence;
    // Host-owned manifest service names authorizing public listings (excluded from command fingerprint).
    std::vector<std::string> allowedServices = {};
};

inline constexpr std::string_view legacyBridgeRule = "org.muzaiten.legacy-bridge/1";
inline constexpr std::string_view legacyAdoptionIdentityRule = "org.muzaiten.legacy-adoption-identity/1";

struct LegacyIdentityLinkProof {
    std::string legacyFile, legacyRecording, scannerFile, scannerRecording, captureEvidence, path;
    ScanReadWitness witness;
    std::int64_t witnessDurationMs = 0;
};

struct ReconcileLegacyIdentities {
    std::vector<std::string> enabledRoots;
    std::vector<LegacyIdentityLinkProof> links;
    std::int64_t at = 0;
};

// Offers the files of an adopted older library before a scan has read them.
// Each placement and capture repeats what the older library recorded and is
// marked as carried. Whoever uses such a file compares it with its record.
struct CarryLegacyFiles {
    static constexpr std::size_t maxBatchSize = 512;
    std::vector<std::string> enabledRoots;
    std::vector<std::string> evidence;
};

struct AdmitFileChromaprint {
    std::string file;
    ScanReadWitness witness;
    std::uint32_t algorithm = 2;
    std::uint64_t durationMs = 0;
    musicdata::Bytes fingerprint;
    std::int64_t at = 0;
};

inline constexpr std::string_view localAudioMatchRule = "org.muzaiten.local-audio-match/1";
inline constexpr std::string_view chromaprintBerMethod = "org.muzaiten.chromaprint-ber/1";

struct AdmitAudioMatch {
    std::string subjectFile;
    std::string otherFile;
    std::string subjectFingerprintEvidence;
    std::string otherFingerprintEvidence;
    std::string method = std::string(chromaprintBerMethod);
    std::uint32_t score = 0;
    std::uint64_t overlapMs = 0;
    std::int64_t offsetMs = 0;
    bool allowAutoLink = true;
    std::int64_t at = 0;
};

struct AudioMatchOutcome {
    std::string evidenceId;
    std::optional<std::string> linkId = {};
    std::string disposition;
    std::string recordingFrom;
    std::string recordingTo;

    bool operator==(const AudioMatchOutcome &) const = default;
};

struct ResolveAudioMatch {
    enum class Decision { Accept, Reject, Retract };
    std::string recordingA;
    std::string recordingB;
    Decision decision = Decision::Accept;
    std::int64_t at = 0;
};

struct AdmitAuthorityResolution {
    std::string requested;
    std::string outcome; // "same" | "redirect" | "not-found" | "unavailable"
    std::optional<std::string> resolved = {};
    std::optional<AuthorityRecordingMetadata> metadata = {};
    std::int64_t at = 0;
};

struct AuthorityResolutionOutcome {
    std::string requestedEntity;
    std::optional<std::string> resolvedEntity = {};
    std::string evidenceId;
    std::optional<std::string> linkId = {};
    std::optional<std::string> redirectLinkId = {};
    std::optional<std::string> metadataEvidenceId = {};
    std::string outcome;

    bool operator==(const AuthorityResolutionOutcome &) const = default;
};

struct AdmitAcoustIdCandidates {
    std::string file;
    std::vector<std::string> acoustIdTracks;
    std::vector<std::string> recordingMbids;
    std::int64_t at = 0;
};

struct AdmitArtworkObservation {
    enum class SourceKind {
        Account,    // private-image/1: source = { account: { service, key } }
        Catalogue,  // Adapter asserts a public image. Requires a public listing, otherwise stored as Account.
        Embedded,   // private-image/1: source = { embedded: { file, picture? } }
        Sidecar,    // private-image/1: source = { sidecar: { locator } }
        Url,        // Reserved for receipt compatibility. Delivery URLs are rejected on admission.
    };

    // Subject linkage: links depicted-by to `release` when non-empty, falling back to `recording`.
    std::string recording;
    std::string release = {};

    SourceKind sourceKind = SourceKind::Account;
    std::string service;
    std::string artworkKey;
    std::string listing = {}; // Held attribution for Account or Catalogue, independent of image scope.
    std::string embeddedFile = {};
    std::optional<std::uint32_t> embeddedPicture = {};
    std::string sidecarLocator = {};
    std::string url = {};

    std::array<std::uint8_t, 32> sha256{};
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::string format;
    std::array<std::uint8_t, 33> pdq{};
    bool hasPdq = true;
    musicdata::Bytes placeholder = {};
    musicdata::Bytes palette = {};
    std::int64_t at = 0;
};

struct AdmitArtworkObservations {
    static constexpr std::size_t maxBatchSize = 64;
    std::vector<AdmitArtworkObservation> observations;
};

struct AdmitListingChromaprint {
    std::string listing;
    std::string recording;
    std::uint32_t algorithm = 2;
    std::uint64_t durationMs = 0;
    musicdata::Bytes fingerprint;
    std::int64_t at = 0;
};

struct CoreCommand {
    // For an annotation this is also the portable edit TypeID. Other
    // commands use an independent, opaque client ID.
    std::string id;
    std::variant<AdmitCatalogue, SetOriginTrust, EditAnnotation, AdmitObservation, AdmitObservationAnnotation,
        BeginFileScan, UpdateFilePlacements, CompleteFileCapture, DeferFileCapture, ClearPendingFileCaptures, FinishFileScan, ApplyFileBindings, StageFileBindingRestore,
        EditLocalRating, ChangeRatingIntent, ResolveRatingDifference, SplitRatingBinding, PlaylistCommand, QueueCommand, EditRadioAnnotations, RateReleases,
        ProposeListingLink, ReconcileLegacyIdentities, CarryLegacyFiles, AdmitAdHocLocalFile, AdmitFileChromaprint, AdmitAudioMatch, ResolveAudioMatch,
        AdmitAuthorityResolution, AdmitAcoustIdCandidates, AdmitArtworkObservation, AdmitArtworkObservations, AdmitListingChromaprint,
        ConvertExtensionObservations> body;
    std::optional<std::uint64_t> expectedFrontier;
    std::optional<QueueRevision::Fence> queueRevision = {};
};

struct LinkProposalOutcome {
    std::string link, evidence, state;
    bool operator==(const LinkProposalOutcome &) const = default;
};

struct ObservationAdmission {
    std::string subject, listing, evidence;
    std::vector<std::string> artists;
    bool operator==(const ObservationAdmission &) const = default;
};

struct BindingRunOutcome {
    std::uint64_t scanRun = 0;
    std::size_t additions = 0, withdrawals = 0, sources = 0;
    bool pending = false, moreWork = false, changeLimited = false;
    bool operator==(const BindingRunOutcome &) const = default;
};

struct CoreCommandOutcome {
    struct QueueOccurrence {
        musicdata::Bytes body;
        std::int64_t place = -1;
        musicdata::Bytes privateHints = {};
    };
    // Absent when replaying a forwarded edit with no local acceptance receipt.
    std::optional<std::uint64_t> acceptedFrontier;
    bool changed, replayed;
    std::vector<std::string> revisions;
    std::optional<ObservationAdmission> observation = {};
    std::optional<FileScanToken> fileScan = {};
    std::vector<FilePlacementHandle> filePlacements = {};
    std::optional<FileCaptureAdmission> fileCapture = {};
    std::optional<AdHocFileAdmission> adHocFile = {};
    std::optional<BindingRunOutcome> bindings = {};
    std::vector<RatingTargetDecision> ratingTargets = {};
    std::optional<std::string> playlistId = {};
    std::vector<std::string> occurrenceIds = {};
    std::optional<LinkProposalOutcome> linkProposal = {};
    std::optional<std::string> evidenceId = {};
    std::vector<std::string> evidenceIds = {};
    std::optional<AudioMatchOutcome> audioMatch = {};
    std::optional<AuthorityResolutionOutcome> authorityResolution = {};
    std::optional<ConversionReceipt> conversion = {};
    bool playlistChanged = false; // live notification, excluded from receipts
    bool queueSnapshotsChanged = false;
    bool queueChanged = false; // live notification, excluded from receipts
    std::vector<QueueOccurrence> committedQueueAppend = {}; // live projection, excluded from receipts
    std::string committedQueueKey = {};
    bool createdCurrentQueue = false; // Live projection only.
    bool catalogueChanged = false; // live notification, excluded from receipts
};

struct ListenCommand {
    std::string id, recording;
    musicdata::Bytes at, source;
    std::optional<std::uint64_t> expectedFrontier;
    musicdata::Bytes display = {};
    std::string occurrence = {};
    std::string snapshot = {};
    std::optional<NativeListenAssociation> association = {};
};

struct RetireNativeListenAssociation { std::string listen; };

// Two scoped passages from one admitted observation. The explicit recording
// is a required local witness. Other cross-store references retain wire scope.
struct MixedObservation {
    AdmitCatalogue catalogue;
    std::string requiredRecording;
    std::vector<CatalogueItem> history;
};

struct CrossStoreCommand {
    std::string id;
    MixedObservation body;
};

struct CrossStoreOutcome {
    std::uint64_t sequence, coreFrontier, historyFrontier;
    bool coreChanged, historyChanged, replayed;
    std::optional<std::string> quarantine;
};

struct PairedCut {
    std::uint64_t coreFrontier, historyFrontier;
    std::uint64_t admitted, settled, applied, quarantined;
    std::optional<std::string> firstQuarantine;

    bool complete() const { return admitted == settled && settled == applied && quarantined == 0; }
};

enum class PairDisposition { Pending = 0, Completed = 1, Quarantined = 2 };

struct PairOperation {
    std::optional<std::string> commandId; // absent for a Core invalidation
    PairDisposition disposition;
    std::uint64_t coreFrontier;
    std::optional<std::uint64_t> historyFrontier;
    std::optional<std::string> diagnostic;
    CoreInvalidation invalidation;
};

}
