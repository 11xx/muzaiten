#pragma once

#include "domain/Checkpoint.h"
#include "domain/CorePlaylists.h"
#include "domain/CoreSql.h"
#include "musicdata/TransformRecords.h"
#include "native/JsonFwd.h"

#include <map>
#include <memory>
#include <set>

namespace muzaiten::domain::detail {

native::Json checkpointEventBodyJson(const native::Json &source);

inline constexpr auto checkpointListenerMember = "org.muzaiten.recovery-listener.v1";
inline constexpr auto checkpointArchiveManifestKind = "org.muzaiten.recovery-section-archive/1";
inline constexpr auto checkpointArchiveRowKind = "org.muzaiten.recovery-retired-section-row/1";
inline constexpr auto checkpointHistoricalSectionKind = "org.muzaiten.recovery-historical-section/1";
inline constexpr auto checkpointQueueHintsKind = "org.muzaiten.recovery-queue-hints/1";
inline constexpr auto checkpointInertExtensionKind = "org.muzaiten.recovery-portable-inert-extension/1";

struct InertExtensionRecord {
    std::string digestHex;
    std::size_t digestBytes = 0;
    bool digestIsBlob = false;
    std::int64_t seq = 0;
    std::int64_t rawCarrier = 0;
    musicdata::Bytes body;
};

struct ParsedArchiveManifest {
    std::string playlist;
    bool retired = false;
    std::uint64_t count = 0;
    std::string snapshot;
    std::string generation;
};

bool validLowerHexDigest(std::string_view text);
musicdata::Carrier strictCarrierValue(RowId raw, bool allowMhm,
    CoreErrorCode errorCode = CoreErrorCode::RecoveryRequired);
std::string_view strictCarrierName(musicdata::Carrier format, bool allowMhm,
    CoreErrorCode errorCode = CoreErrorCode::RecoveryRequired);
musicdata::Carrier validateInertExtensionRecord(const InertExtensionRecord &record, std::string_view expectedId,
    musicdata::Value &decodedBody, CoreErrorCode errorCode = CoreErrorCode::RecoveryRequired);
void validateRecoveryPassageFields(musicdata::Carrier format, RowId sequence, const musicdata::Value &scope,
    const musicdata::Value &body, CoreErrorCode errorCode = CoreErrorCode::RecoveryRequired);
ParsedArchiveManifest validateArchiveManifest(const musicdata::Value &ext,
    CoreErrorCode errorCode = CoreErrorCode::RecoveryRequired);
void validateArchiveRowFields(const musicdata::Value &ext, std::string &playlist,
    std::optional<std::string> &snapshot, musicdata::RecordKind &recKind, RowId &seq,
    musicdata::Bytes &rowBody, CoreErrorCode errorCode = CoreErrorCode::RecoveryRequired);
std::pair<std::string, std::string> validateListenOccurrenceWitness(const musicdata::Value &ext,
    CoreErrorCode errorCode = CoreErrorCode::RecoveryRequired);

std::map<std::string, std::vector<InertExtensionRecord>> loadInertExtensionsById(const Database &core,
    const std::function<void()> &check);

struct ArchiveSnapshotRow {
    musicdata::RecordKind kind;
    RowId seq = 0;
    musicdata::Bytes body;
};

void sortArchiveSnapshotRows(std::vector<ArchiveSnapshotRow> &rows);
std::string archiveSnapshotDigest(const std::vector<ArchiveSnapshotRow> &rows);

struct ProtectedHistoricalSection {
    std::string digestHex;
    musicdata::Carrier carrier = musicdata::Carrier::Mlb;
    std::string playlistId;
    std::vector<HistoricalSectionRow> rows;
    std::set<std::string> definedIds;
};

std::vector<ProtectedHistoricalSection> collectProtectedHistoricalSections(const Database &core,
    std::set<std::string> uncovered, const std::function<void()> &check);

class CheckpointInventory final : public musicdata::RecordVisitor {
public:
    enum Side : RowId { Held, Previous };
    // A record of the previous point whose body was not kept has to be read.
    // The whole inventory is then made again with every body.
    struct BodyNeeded {};

    explicit CheckpointInventory(std::uint64_t budget, bool everyBody = true);
    ~CheckpointInventory() override;

    static void identify(const PairedRead &read, CheckpointManifest &manifest);
    // Refuses with an error once the pinned read exceeds its time or the growth
    // of the WAL files that it causes. The arguments have to outlive the check.
    static std::function<void()> pinnedCheck(const PairedRead &read, const CheckpointLimits &limits,
        CheckpointMetrics &metrics, const std::function<bool()> &cancelled);
    // A previous point that is already replayed keeps the bodies of unchanged
    // records out of the scratch database.
    void capture(const PairedRead &read, const CheckpointLimits &limits,
        CheckpointMetrics &metrics, const std::function<bool()> &cancelled);

    void replay(const std::function<void(musicdata::RecordVisitor &)> &read);
    void resetPrevious();
    void snapshotPriorAncestors();
    bool prepareRolloverCandidate(const std::function<bool()> &cancelled);
    void begin(musicdata::Carrier) override;
    void record(musicdata::Carrier, musicdata::RecordKind kind, const musicdata::Value &body,
        musicdata::ByteView raw) override;
    void finish(const musicdata::Digest &digest) override;

    musicdata::Digest writeDocument(std::ostream &output, Side side, const CheckpointManifest &manifest,
        const musicdata::BundleRecoveryPoint *base, CheckpointMetrics &metrics, const std::function<bool()> &cancelled);
    std::uint64_t bytes() const;
    bool keepsEveryBody() const { return everyBody; }
    bool requiresOccurrenceAncestor() const;
    bool previousHintsExceedRestore() const { return previousHintsOversized; }
    void pruneExtensions(const std::function<bool()> &cancelled);
    void validatePassages(const std::function<bool()> &cancelled) const;
    void placeListenWitnesses(const std::function<bool()> &cancelled);
    bool compareAdvance(const std::function<bool()> &cancelled);

private:
    enum class ConflictPolicy { FailIfDifferent, MergeImmutable, Overwrite };
    struct FactBody {
        RowId blob;
        musicdata::Bytes digest;
    };
    std::optional<FactBody> findFact(Side side, musicdata::RecordKind kind, std::string_view key);
    FactBody factBody(Side side, musicdata::RecordKind kind, std::string_view key, musicdata::ByteView raw,
        musicdata::Bytes digest);
    void replaceFact(Side side, musicdata::RecordKind kind, std::string_view key, musicdata::ByteView raw);
    void upsertFact(Side side, musicdata::RecordKind kind, std::string_view key, std::string_view ext,
        musicdata::ByteView raw, ConflictPolicy policy);
    void shared(Side side, musicdata::RecordKind kind, const musicdata::Value &body, musicdata::ByteView raw);
    void section(Side side, std::string_view playlist, musicdata::RecordKind kind, RowId seq,
        std::string_view order, musicdata::ByteView raw);
    void holding(musicdata::RecordKind kind, std::string_view id, musicdata::ByteView body);
    void recordArchiveSnapshot(std::string_view playlist, bool retired,
        const std::vector<ArchiveSnapshotRow> &rows);
    void archivePortable(std::string_view name, std::string_view owner, musicdata::Value payload);
    void recordQueueHints(const musicdata::Value &body, musicdata::ByteView raw);
    void emitQueueHints(Side side, bool delta, const std::function<void()> &check);
    void collectPortable(const Database &core, std::string_view origin, const std::function<void()> &check);
    void collectSections(const Database &core, const std::function<void()> &check);
    void collectRuntime(const Database &history, const std::function<void()> &check);
    void collectTrust(const Database &core, const std::function<void()> &check);

    Database db;
    const bool everyBody;
    std::uint64_t bodies = 0;
    std::unique_ptr<Query> stmtFindFact;
    std::unique_ptr<Query> stmtInsertFactBlob;
    std::unique_ptr<Query> stmtInsertFact;
    std::unique_ptr<Query> stmtSelectBlob;
    std::unique_ptr<Query> stmtUpdateFact;
    std::unique_ptr<Query> stmtInsertSection;
    std::unique_ptr<Query> stmtInsertFactSectionSubject;
    std::unique_ptr<Query> stmtInsertListenPlace;
    std::unique_ptr<Query> stmtInsertExtTarget;
    std::unique_ptr<Query> stmtInsertPrevPlace;
    std::unique_ptr<Query> stmtInsertPrevSectionTarget;
    std::unique_ptr<Query> stmtInsertPrevTrack;
    std::unique_ptr<Query> stmtInsertInventory;
    musicdata::Bytes rawBuf;
    std::string previousSection;
    std::map<std::string, std::string> previousSectionKinds;
    std::set<std::string> previousSegmentArchiveManifests;
    bool previousHintsOversized = false;
    RowId previousSeq = 0;
    RowId previousSegment = 0;
    RowId previousSectionId = 0;
    RowId previousSectionRowSeq = 0;
    RowId previousStatePos = 0;
    RowId previousLegacyArchivePos = 0;
    RowId previousHistoricalExtPos = 0;
};

musicdata::Value checkpointFrontier(const CheckpointManifest &manifest);

}
