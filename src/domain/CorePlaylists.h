#pragma once

#include "domain/DomainCommands.h"

#include <set>

namespace muzaiten::domain::detail {
class Database;
musicdata::Value portableBundleSection(musicdata::Value header, bool retired);
bool normalizeStoredHeaderDraft(musicdata::Value &header);
struct PortableOrderOutcome {
    bool current = false;
    bool proposal = false;
    bool changed() const { return current || proposal; }
};
PortableOrderOutcome admitPortableOrder(const Database &db, const Database &stage,
    musicdata::Carrier carrier, musicdata::Value &header, std::int64_t start,
    musicdata::ByteView segment, musicdata::ByteView digest, const std::function<bool()> &cancelled,
    bool restoreQueue = false, bool ownRestore = false);
bool rowlessRetiredOrderNeedsRepair(const Database &db, const Database &stage,
    std::string_view playlist, std::int64_t start, musicdata::ByteView segment,
    const std::function<bool()> &cancelled);
bool repairRowlessRetiredOrder(const Database &db, const Database &stage,
    musicdata::Value &header, std::int64_t start, musicdata::ByteView segment,
    const std::function<bool()> &cancelled);
bool sourcesPreservePrefix(const musicdata::Value *existing, const musicdata::Value *incoming);
std::vector<std::size_t> mergeSourceTable(musicdata::Value::Array &merged, const musicdata::Value *incoming);
void remapOccurrenceSource(musicdata::Value &body, const std::vector<std::size_t> &sourceMap);
void remapPlaylistHistoryPlaces(musicdata::RecordKind kind, musicdata::Value &body,
    const std::vector<std::size_t> &positions);
void remapPlaylistHistorySources(musicdata::RecordKind kind, musicdata::Value &body,
    const std::vector<std::size_t> &sourceMap);
void validatePlaylistCoordinates(const Database &db, std::int64_t playlistRow, const musicdata::Value &header,
    const std::function<void()> &checkStop);
struct HistoricalSectionRow {
    musicdata::RecordKind kind;
    std::int64_t seq = 0;
    musicdata::Bytes body;
};
bool carrierRequiresTarget(musicdata::Carrier carrier, std::string_view kind);
bool isPortableConfigurationExt(const musicdata::Value &body);
bool coreHoldsTarget(const Database &core, std::string_view target);
void validateArchivedSectionRows(const musicdata::Value &header, bool retired,
    const std::vector<HistoricalSectionRow> &orderedRows, const std::function<void()> &checkStop,
    CoreErrorCode errorCode = CoreErrorCode::RecoveryRequired,
    const std::function<bool(std::string_view)> &isTargetHeld = {});
void validateHistoricalSection(musicdata::Carrier carrier, std::string_view playlist,
    const std::vector<HistoricalSectionRow> &rows, const std::function<void()> &checkStop,
    CoreErrorCode errorCode = CoreErrorCode::RecoveryRequired,
    const std::function<bool(std::string_view)> &isTargetHeld = {});
void validatePortableProposal(musicdata::Carrier carrier, std::string_view playlist,
    std::string_view expectedKind, const musicdata::Value &header, bool retired,
    const std::vector<HistoricalSectionRow> &orderedRows, const std::function<void()> &checkStop,
    CoreErrorCode errorCode = CoreErrorCode::RecoveryRequired,
    const std::function<bool(std::string_view)> &isTargetHeld = {});
struct ActiveSectionRow {
    musicdata::RecordKind kind;
    std::int64_t seq = 0;
    std::string id;
    musicdata::Bytes body;
};
struct ActiveSectionPartition {
    std::vector<ActiveSectionRow> wirePlaces;
    std::vector<ActiveSectionRow> archivedFormers;
    std::vector<ActiveSectionRow> wireControls;
};
struct RetiredSourceRow {
    musicdata::RecordKind kind;
    std::string id;
    musicdata::Bytes body;
};
struct LegacyActiveAncestor {
    musicdata::Value header;
    std::vector<RetiredSourceRow> occurrences;
    std::vector<RetiredSourceRow> formers;
    std::vector<RetiredSourceRow> controls;
};
bool reconstructLegacyRetiredArchive(std::string_view playlistId, musicdata::Value &header,
    std::vector<HistoricalSectionRow> &rows, const std::vector<LegacyActiveAncestor> &activeAncestors,
    const std::set<std::string> &allReferencedTargets, const std::set<std::string> &proposalCoveredTargets,
    const std::function<void()> &checkStop, CoreErrorCode errorCode = CoreErrorCode::RecoveryRequired,
    const std::function<bool(std::string_view)> &isTargetHeld = {});
ActiveSectionPartition partitionActiveSectionRows(const Database &db, std::int64_t playlistRow,
    const musicdata::Value &header, const std::function<void()> &checkStop);
void mergeRetiredHistoricalContext(const Database &db, std::int64_t playlistRow, std::string_view playlistId,
    musicdata::Value &heldHeader, const musicdata::Value *ancestorSources,
    const std::vector<RetiredSourceRow> &ancestorPlaces, const std::vector<RetiredSourceRow> &ancestorControls,
    bool mergeControls, const std::function<void()> &checkStop);
void restoreArchivedOrderRow(const Database &db, std::string_view playlist, musicdata::RecordKind kind,
    std::int64_t sequence, musicdata::ByteView bytes);
bool restoreArchivedActiveFormer(const Database &db, std::string_view playlist, musicdata::ByteView bytes);
// Public IDs of every occurrence that a table names in any text or blob.
std::set<std::string> occurrenceMentions(const Database &db, std::string_view table,
    const std::function<bool()> &cancelled);
// Queue changes and ended lists before the newest `keep` that weren't cleaned.
std::size_t settledQueueCount(const Database &db, std::size_t keep);
musicdata::Bytes queueFingerprint(const QueueCommand &command, std::optional<std::uint64_t> frontier);
CoreCommandOutcome writeQueue(const Database &db, const QueueCommand &command, const std::function<bool()> &cancelled);
void projectReplayedQueueAppend(const Database &db, CoreCommandOutcome &outcome);
std::vector<CoreQueueDocument> readQueues(const Database &db, std::string_view role, std::string_view key,
    bool hasQueueHints = true);

musicdata::Bytes playlistFingerprint(const PlaylistCommand &command, std::optional<std::uint64_t> frontier);
CoreCommandOutcome writePlaylist(const Database &db, const PlaylistCommand &command, const std::function<bool()> &cancelled);
}
