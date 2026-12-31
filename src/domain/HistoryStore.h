#pragma once

#include "domain/CoreStore.h"
#include "musicdata/ViewTime.h"

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>

namespace muzaiten::domain {

struct SelectedGenerationRecord {
    GenerationId generation;
    std::string operation;
    std::string priorGeneration;
};

// Maximum number of activation hops allowed from a selected generation back to
// its root or legacy adoption anchor.
inline constexpr int kMaxActivationLineageDepth = 1024;

struct ActivationSelectionReceipt {
    std::uint64_t version = 2;
    GenerationId installedGeneration;
    std::string operation;
    GenerationId priorGeneration;
    std::string priorOperation;
    std::string legacyAdoption;
    std::string localListener;
    std::string installedCoreOrigin;
    std::string installedHistoryOrigin;
};

struct FreshRestoreSelectionReceipt {
    GenerationId installedGeneration;
    std::string operation;
    std::string localListener;
    std::string coreOrigin;
    std::string historyOrigin;
};

// Kept inside a generation that was created empty and not restored or adopted.
inline constexpr auto newInstallationName = "new-installation.cbor";
musicdata::Bytes encodeNewInstallation(const FreshRestoreSelectionReceipt &receipt);
CoreResult<FreshRestoreSelectionReceipt> decodeNewInstallation(musicdata::ByteView raw);

class HistoryPath {
public:
    static CoreResult<HistoryPath> checked(const AppPaths::Profile &profile, const GenerationId &generation,
        std::string_view explicitFile = {});
    // Internal helper for restore activation staging inside a dot-prefixed
    // directory (.muzaiten-stage-<generation>) outside the GenerationId namespace.
    static CoreResult<HistoryPath> forStagingDirectory(const AppPaths::Profile &profile,
        const GenerationId &generation, std::string_view stageDirectory);
    // Internal helper for fresh-profile restore staging inside a dot-prefixed
    // profile directory (.muzaiten-restore-<generation>) before publication.
    static CoreResult<HistoryPath> forFreshStaging(const AppPaths::Profile &profile,
        const GenerationId &generation);
    static CoreResult<std::filesystem::path> selectedFile(const AppPaths::Profile &profile);
    static CoreResult<SelectedGenerationRecord> readSelectedGeneration(const AppPaths::Profile &profile);
    static CoreResult<SelectedGenerationRecord> readLegacyRollback(const AppPaths::Profile &profile);
    static CoreResult<ActivationSelectionReceipt> readActivationSelectionReceipt(
        const AppPaths::Profile &profile, const GenerationId &generation);
    static CoreResult<FreshRestoreSelectionReceipt> readFreshRestoreReceipt(
        const AppPaths::Profile &profile);
    // The receipt a lineage without an adoption starts from: the fresh restore
    // of the profile, or the new installation kept in the root generation.
    static CoreResult<FreshRestoreSelectionReceipt> readRootReceipt(
        const AppPaths::Profile &profile, const GenerationId &root);
    // Whether the selected library goes back to a new installation.
    static bool createdNew(const AppPaths::Profile &profile);
    // Verifies that a generation's Core and History stores match the installed
    // generation, listener, and writer origins recorded in its activation receipt.
    static CoreResult<void> verifyActivationSelectionStores(
        const AppPaths::Profile &profile, const ActivationSelectionReceipt &activation);
    // Verifies an ancestor generation's optional Core and History stores against
    // its activation receipt. Allows genuinely receipt-only ancestors while
    // propagating path-validation failures and refusing partial store pairs.
    static CoreResult<void> verifyOptionalAncestorStores(
        const AppPaths::Profile &profile, const ActivationSelectionReceipt &activation);
    // Validates a non-legacy selection pointer against its generation stores and any
    // activation, fresh-restore or new-installation receipt.
    static CoreResult<void> validateNonLegacySelection(
        const AppPaths::Profile &profile, const SelectedGenerationRecord &selected);
    // Refuses opening a profile whose root or category directory points into an
    // unpublished fresh-profile restore stage pinned by .muzaiten-restore.owner.
    static CoreResult<void> checkNotUnpublishedFreshRestoreStage(
        const AppPaths::Profile &profile);
    // Refuses opening a generation that is currently pinned as an unpublished
    // restore staging target in .muzaiten-restore.owner.
    static CoreResult<void> checkNotUnpublishedRestoreStage(
        const AppPaths::Profile &profile, const GenerationId &generation);
    // Verifies that staged stores without a durable cut record are affirmatively
    // disposable by inspecting recovered private copies without mutating the stage.
    static CoreResult<void> verifyNoCutFreshStageStores(
        const std::filesystem::path &coreFile, const std::filesystem::path &historyFile,
        std::string_view expectedGeneration, bool requireHistory);
    bool storesExist() const;
    // Compares the identity stored in both databases with a receipt's names.
    bool matchesIdentity(std::string_view listener, std::string_view coreOrigin,
        std::string_view historyOrigin) const;
    // Compares the writers named by the acknowledged write witnesses. Opening
    // either store refuses one that differs from its witness.
    bool witnessesOrigins(std::string_view coreOrigin, std::string_view historyOrigin) const;
    const CorePath &corePath() const { return core; }
    std::string filePath() const;

private:
    friend class HistoryStore;
    friend class DomainCoordinator;
    friend struct DomainStoreFixture;
    HistoryPath(CorePath partner, std::filesystem::path path)
        : core(std::move(partner)), file(std::move(path)) {}
    CoreResult<void> recheck() const;
    CorePath core;
    std::filesystem::path file;
};

struct HistoryInstallation {
    std::string localGeneration, listener, writerOrigin, coreWriterOrigin;
    std::uint64_t frontier;
};

// ResumeWriter reopens a store that this lease already verified and closed while
// idle. Snapshots may be open beside it.
enum class HistoryOpen { ReadSnapshot, WriteExisting, InitializePair, ResumeWriter };

struct HistoryRecord {
    musicdata::RecordKind kind;
    musicdata::ByteView body;
};

// A scoped passage from an admitted document. Dataset closure and sharing
// policy are checked at ingress. Cross-store references are portable IDs.
struct HistoryBatch {
    musicdata::Carrier carrier;
    std::span<const HistoryRecord> records;
    musicdata::ValueProfile profile = musicdata::ValueProfile::Muzaiten;
    bool verifiedDocument = false;
};

struct HistoryCommit {
    std::uint64_t frontier;
    bool changed;
    unsigned insertedObservations = 0;
};

struct ListenCursor {
    std::optional<musicdata::ViewTime> utc;
    std::string id;
};

struct ListenPage {
    std::vector<Holding> records;
    std::optional<ListenCursor> next;
};

struct NativeListenAssociation {
    std::string extension, session, recording, occurrence, connection;
};

struct PendingNativeListenAssociation {
    std::string listen;
    NativeListenAssociation scope;
};

struct NativeListen {
    std::string_view id; // client-minted listen TypeID
    std::string_view recording;
    musicdata::ByteView at; // canonical event-time CBOR map
    // Empty means omitted. A nonempty source is a canonical listen-source map.
    musicdata::ByteView source = {};
    musicdata::ByteView display = {};
    std::string_view occurrence = {};
    std::string snapshot = {};
    std::optional<NativeListenAssociation> association = {};
};

struct HistoryRuntimeRecord {
    std::string id, kind;
    std::string body;
};

struct NativeHistoryRow {
    Holding listen;
    std::string snapshot;
};

struct HistoryDisplayRow {
    NativeHistoryRow entry;
    bool locallyRecorded;
};

struct NativeListenOutcome {
    std::string id, history;
    std::uint64_t acceptedFrontier;
    bool replayed;
};

// Owns one thread-affine connection. ReadSnapshot pins the History frontier
// and all reads at open. Pair validation does not fence the two stores.
// Open the writer first when a process uses both modes.
class HistoryStore {
public:
    static CoreResult<HistoryStore> open(const HistoryPath &path);
    ~HistoryStore();
    HistoryStore(HistoryStore &&) noexcept;
    HistoryStore &operator=(HistoryStore &&) noexcept;

    void shrinkMemory() const;
    CoreResult<HistoryInstallation> installation() const;
    CoreResult<std::optional<std::string>> listenOccurrence(std::string_view listen) const;
    CoreResult<std::optional<Holding>> find(std::string_view id) const;
    CoreResult<bool> hasNativeListenReceipt(std::string_view id) const;
    // Uses the accepted startup frontier to exclude live writes awaiting acknowledgement.
    CoreResult<std::optional<PendingNativeListenAssociation>> nextNativeListenAssociation(std::uint64_t through) const;
    CoreResult<ListenPage> listens(std::string_view history, unsigned limit,
        const std::optional<ListenCursor> &after = {}) const;
    CoreResult<std::vector<Holding>> lineages(std::string_view kind, unsigned limit) const;
    // Resolves every ID in order against the pinned generation, rejecting imported listens.
    CoreResult<std::vector<NativeHistoryRow>> nativeListens(const std::vector<std::string> &ids) const;
    CoreResult<std::vector<NativeHistoryRow>> recentNativeListens(unsigned limit) const;
    CoreResult<std::vector<HistoryDisplayRow>> recentListens(unsigned limit) const;
    // Streams listens in reverse chronological order starting at `offset`.
    // `limit == 0` visits every remaining listen without a fixed page cap.
    CoreResult<void> visitRecentListens(std::uint64_t offset, std::uint64_t limit,
        const std::function<bool(HistoryDisplayRow &&)> &visit) const;
    struct ListenText {
        std::int64_t row; // identity accepted by visitListensAt
        musicdata::ByteView body;
        std::string_view snapshot;
    };
    // Streams every listen in visitRecentListens order without its public
    // identity. The views are valid only during the call.
    CoreResult<void> visitListenText(const std::function<void(const ListenText &)> &visit,
        const std::function<bool()> &cancelled = {}) const;
    // Visits the given rows in the given order. A row keeps its identity for
    // the lifetime of its generation; an unheld row is refused.
    CoreResult<void> visitListensAt(std::span<const std::int64_t> rows,
        const std::function<void(HistoryDisplayRow &&)> &visit) const;
    CoreResult<std::uint64_t> listenCount() const;
    CoreResult<std::uint64_t> nativeListenCount() const;
    CoreResult<std::uint64_t> importedListenCount() const;
    CoreResult<bool> hasListenForRecording(std::string_view recordingId) const;
    CoreResult<std::vector<HistoryRuntimeRecord>> recentRuntimeRecords(std::string_view kind, unsigned limit) const;
    CoreResult<void> visitRadioListens(
        const std::function<void(const musicdata::Value &listen, std::string_view lineage)> &visit) const;
    struct RadioListenSummary {
        std::string_view lineage;
        std::string_view recordingId;
        std::string_view fileId;
        std::int64_t atSecs = 0;
    };
    CoreResult<void> visitRadioListenSummaries(
        const std::function<void(const RadioListenSummary &)> &visit,
        const std::function<bool()> &cancelled = {}) const;
    CoreResult<void> visitRadioEvidence(std::string_view kind,
        const std::function<void(const musicdata::Value &evidence)> &visit) const;
    CoreResult<void> visitRuntimeRecords(std::string_view kind,
        const std::function<void(std::string_view body)> &visit) const;
    CoreResult<std::vector<Holding>> evidenceFor(std::string_view subject, std::string_view kind,
        unsigned limit) const;
    // Model heads for the original key, before trust or alias grouping.
    CoreResult<LinkHeads> linkHeads(const LinkKey &key) const;
    CoreResult<AssertionHeads> annotationHeads(const AnnotationKey &key) const;
    CoreResult<std::vector<std::string>> citations(std::string_view revision, unsigned limit) const;

private:
    friend class DomainCoordinator;
    friend struct DomainStoreFixture;
    friend struct detail::PairProtocol;
    static CoreResult<HistoryStore> open(const HistoryPath &path, HistoryOpen mode,
        std::shared_ptr<detail::GenerationLease> lease, const CoreInstallation *partner);
    CoreResult<HistoryCommit> accept(const HistoryBatch &batch, const std::function<bool()> &cancelled = {});
    // The cancellation callback must not re-enter the store.
    CoreResult<NativeListenOutcome> append(const NativeListen &command, const std::function<bool()> &cancelled = {},
        std::optional<std::uint64_t> expectedFrontier = {}, bool witnessed = false, bool *retryCoreWitness = nullptr);
    CoreResult<void> retireNativeListenAssociation(std::string_view id, const std::function<bool()> &cancelled);

    struct RuntimeWrite {
        const HistoryRuntimeRecord &event;
        std::function<bool()> cancelled;
        CoreResult<void> &result; // this event's own refusal
    };
    // Writes the accepted events in one transaction.
    CoreResult<void> appendRuntime(std::span<const RuntimeWrite> events);
    CoreResult<HistoryCommit> appendObservations(std::span<const HistoryRecord> records, const std::function<bool()> &cancelled);

    void refreshCounts(std::uint64_t sequence, const std::function<bool()> &cancelled);

    // Declares that this process may close and resume the writer until the lease
    // ends. Its snapshots then keep the shared WAL index writable.
    static void keepWriterResumable(const HistoryPath &path, const std::shared_ptr<detail::GenerationLease> &lease);

    struct Connection;
    explicit HistoryStore(std::unique_ptr<Connection> connection);
    const Connection &connection(bool writable = false) const;
    std::unique_ptr<Connection> db;
};

}
