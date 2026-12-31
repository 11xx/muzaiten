#include "domain/CheckpointRestoreRecords.h"

#include "domain/CheckpointGenreSettings.h"
#include "domain/CheckpointInventory.h"
#include "domain/CoreGraph.h"
#include "domain/CorePlaylists.h"
#include "domain/CoreViewsInternal.h"
#include "domain/HistoryRecords.h"
#include "domain/PairProtocol.h"
#include "domain/binding/BindingWriter.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/RecordMerge.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Json.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <set>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using enum RecordKind;

constexpr auto trustKind = "org.muzaiten.recovery-trust/1";
constexpr auto archiveKind = checkpointArchiveRowKind;
constexpr auto archiveManifestKind = checkpointArchiveManifestKind;
constexpr auto historicalSectionKind = checkpointHistoricalSectionKind;
constexpr auto inertExtKind = checkpointInertExtensionKind;
constexpr auto occurrenceKind = "org.muzaiten.recovery-listen-occurrence/1";
constexpr auto passageKind = "org.muzaiten.recovery-portable-passage/1";
constexpr auto proposalKind = "org.muzaiten.recovery-portable-order-proposal/1";
constexpr auto queueHintsKind = checkpointQueueHintsKind;
constexpr auto queueKey = "org.muzaiten.recovery-queue.v1";
constexpr std::string_view eventPrefix = "org.muzaiten.recovery-event-";

RowId integer(const Value &map, std::string_view key)
{
    const auto *entry = member(map, key);
    if (const auto *n = get<std::uint64_t>(entry); n && *n <= INT64_MAX) return RowId(*n);
    if (const auto *n = get<Negative>(entry); n && n->argument <= INT64_MAX) return -1 - RowId(n->argument);
    fail(CoreErrorCode::Rejected, "Invalid checkpoint recovery integer");
}

std::string_view requiredText(const Value &map, std::string_view key)
{
    if (const auto *value = get<std::string>(member(map, key))) return *value;
    fail(CoreErrorCode::Rejected, "Invalid checkpoint recovery text");
}

std::string_view owner(const Value &ext, std::string_view kind)
{
    const auto &about = items(member(ext, "about"));
    if (about.size() != 1) fail(CoreErrorCode::Rejected, "Recovery extension needs one subject");
    const auto id = asText(about[0]);
    checkIdentity(id, kind);
    return id;
}

std::optional<Bytes> decodeLowerHex32(std::string_view encoded)
{
    if (encoded.size() != 64) return std::nullopt;
    Bytes raw(32);
    auto nibble = [](char c) noexcept -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < 32; ++i) {
        const int hi = nibble(encoded[i * 2]);
        const int lo = nibble(encoded[i * 2 + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        raw[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return raw;
}

Bytes digest(const Value &map, std::string_view key)
{
    const auto raw = decodeLowerHex32(requiredText(map, key));
    if (!raw) fail(CoreErrorCode::Rejected, "Invalid recovery source digest");
    return *raw;
}

ByteView view(const Bytes &raw)
{
    return {raw.data(), raw.size()};
}

Carrier carrier(std::string_view name)
{
    if (name == "mzt") return Carrier::Mzt;
    if (name == "mhm") return Carrier::Mhm;
    if (name == "mlb") return Carrier::Mlb;
    fail(CoreErrorCode::Rejected, "Unknown recovery carrier");
}

const Value &mapMember(const Value &body, std::string_view key)
{
    const auto *value = member(body, key);
    if (!get<Value::Map>(value)) fail(CoreErrorCode::Rejected, "Invalid recovery payload map");
    return *value;
}

RowId identity(const Database &db, std::string_view id)
{
    write(db, "INSERT OR IGNORE INTO identity(public_id,required_kind) VALUES(?1,?2)", id, prefix(id));
    return *identityRow(db, id);
}

bool restoredTargetHeld(const Database &db, std::string_view target)
{
    if (coreHoldsTarget(db, target)) return true;
    const auto targetKind = prefix(target);
    return Query(db, R"(SELECT 1 FROM history_identity i JOIN history_record r USING(rid)
        WHERE i.public_id=?1 AND r.kind=?2 LIMIT 1)", target, targetKind).next();
}

void restoreQueues(const Database &db, const PortableStop &stop)
{
    Query rows(db, R"(SELECT p.playlist_rid,p.header,p.retired,
        (SELECT count(*) FROM occurrence o WHERE o.playlist_rid=p.playlist_rid AND current=1)
        FROM playlist p WHERE kind='queue')");
    while (rows.next()) {
        checkCancelled(stop);
        const auto header = decodeRecord(rows.bytes(1));
        const auto *metadata = member(member(header, "extensions"), queueKey);
        if (!metadata) continue;
        const auto index = integer(*metadata, "current_index");
        const auto next = integer(*metadata, "play_next_index");
        const auto size = rows.integer(3);
        if (index < -1 || (index == -1 && next != -1) || (index >= 0 && (next <= index
                || (!rows.integer(2) && (index >= size || next > size)))))
            fail(CoreErrorCode::Rejected, "Invalid recovery queue cursor");
        const auto ring = integer(*metadata, "ring_sequence");
        const auto role = requiredText(*metadata, "role");
        const auto key = requiredText(*metadata, "key");
        const auto sourceKind = requiredText(*metadata, "source_kind");
        std::optional<std::string_view> source;
        if (member(*metadata, "source_playlist")) {
            source = requiredText(*metadata, "source_playlist");
            checkIdentity(*source, "playlist");
            (void)identity(db, *source);
        }
        if (ring < 0 || key.empty() || !oneOf(role, "current|saved|auto|radio")
            || !oneOf(sourceKind, "queue|album|playlist"))
            fail(CoreErrorCode::Rejected, "Invalid recovery queue metadata");
        write(db, "INSERT INTO ops_queue_doc VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13)",
            rows.integer(0), role, rows.integer(2), key, requiredText(*metadata, "name"), index, next,
            sourceKind, source, requiredText(*metadata, "source_name"), integer(*metadata, "saved_at"),
            ring, requiredText(*metadata, "radio_session"));
    }
}

// Each segment that holds hints for a queue holds the whole set, which may be
// split over several records.
void restoreQueueHints(const Database &db, const Value &ext, RowId segment, std::map<std::string, RowId> &restored)
{
    if (textMember(ext, "class") != "private")
        fail(CoreErrorCode::Rejected, "Invalid recovery queue hints class");
    const auto playlistId = owner(ext, "playlist");
    Query section(db, R"(SELECT p.playlist_rid FROM playlist p JOIN identity i ON i.rid=p.playlist_rid
        WHERE i.public_id=?1 AND p.kind='queue')", playlistId);
    if (!section.next())
        fail(CoreErrorCode::Rejected, "Recovery queue hints have no held queue");
    const auto playlistRow = section.integer(0);
    const auto &payload = mapMember(ext, "value");
    const auto [previous, first] = restored.try_emplace(std::string(playlistId), segment);
    if (first || previous->second != segment) {
        previous->second = segment;
        write(db, R"(DELETE FROM ops_queue_occurrence_hint WHERE occurrence_rid IN
            (SELECT occurrence_rid FROM occurrence WHERE playlist_rid=?1))", playlistRow);
    }
    for (const auto &[rawKey, rawValue] : *get<Value::Map>(&payload)) {
        const auto *occId = get<std::string>(&rawKey);
        const auto *rawHints = get<Bytes>(&rawValue);
        if (!occId || !rawHints)
            fail(CoreErrorCode::Rejected, "Invalid recovery queue hint entry");
        checkIdentity(*occId, "occurrence");
        auto decoded = decodeRecord(*rawHints);
        if (!get<Value::Map>(&decoded))
            fail(CoreErrorCode::Rejected, "Invalid recovery queue hint payload");
        // Restored rows carry no supplier identity so shared boundaries fail closed.
        eraseMember(decoded, "account_display_extension");
        eraseMember(decoded, "account_display_account");
        if (get<Value::Map>(&decoded)->empty()) continue;
        Query occ(db, R"(SELECT o.occurrence_rid FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
            WHERE o.playlist_rid=?1 AND i.public_id=?2)", playlistRow, *occId);
        if (!occ.next()) continue;
        const auto canonical = encodeRecord(decoded);
        write(db, R"(INSERT INTO ops_queue_occurrence_hint VALUES(?1,?2)
            ON CONFLICT(occurrence_rid) DO UPDATE SET body=excluded.body)",
            occ.integer(0), ByteView(canonical));
    }
}

struct RestoredArchiveManifest {
    bool retired = false;
    std::uint64_t count = 0;
    std::string snapshot;
    RowId segment = 0;
};

struct ArchiveRestoreResult {
    std::map<std::string, RestoredArchiveManifest> manifests;
    std::map<RowId, std::vector<std::string>> activePreArchivePlaces;
};

ArchiveRestoreResult restoreSectionArchives(const Database &db, const PortableStage &stage, const PortableStop &stop)
{
    ArchiveRestoreResult result;
    std::map<RowId, std::set<std::string>> standardActiveOccs;
    {
        Query active(db, R"(SELECT o.playlist_rid,i.public_id FROM occurrence o
            JOIN playlist p USING(playlist_rid) JOIN identity i ON i.rid=o.occurrence_rid
            WHERE p.retired=0)");
        while (active.next()) {
            checkCancelled(stop);
            standardActiveOccs[active.integer(0)].emplace(active.text(1));
        }
    }

    struct TaggedRowKey {
        RecordKind kind;
        RowId seq;
        Bytes body;
        auto operator<=>(const TaggedRowKey &) const = default;
    };
    struct LegacyArchiveRow {
        std::string playlist;
        RecordKind kind;
        RowId seq;
        Bytes body;
        RowId segment;
    };

    std::map<std::pair<std::string, std::string>, std::set<TaggedRowKey>> snapshotRows;
    std::vector<LegacyArchiveRow> legacyRows;
    {
        Query rows(stage.rows(), "SELECT body,segment FROM incoming WHERE kind=?1 ORDER BY position", RowId(Ext));
        while (rows.next()) {
            checkCancelled(stop);
            const auto ext = decodeRecord(rows.bytes(0));
            const auto kindName = textMember(ext, "kind");
            const auto segment = rows.integer(1);
            if (kindName == archiveManifestKind) {
                const auto parsed = validateArchiveManifest(ext, CoreErrorCode::Rejected);
                if (const auto it = result.manifests.find(parsed.playlist);
                    it != result.manifests.end() && it->second.segment == segment)
                    fail(CoreErrorCode::Rejected, "Duplicate archived section manifest in segment");
                result.manifests[parsed.playlist] = {parsed.retired, parsed.count, parsed.snapshot, segment};
            } else if (kindName == archiveKind) {
                std::string playlist;
                std::optional<std::string> snapshot;
                RecordKind recKind = Ext;
                RowId seq = 0;
                Bytes raw;
                validateArchiveRowFields(ext, playlist, snapshot, recKind, seq, raw, CoreErrorCode::Rejected);
                if (snapshot) {
                    snapshotRows[{playlist, *snapshot}].insert({recKind, seq, std::move(raw)});
                } else {
                    legacyRows.push_back({playlist, recKind, seq, std::move(raw), segment});
                }
            }
        }
    }

    const auto checkStop = [&] { checkCancelled(stop); };
    const auto isTargetHeld = [&](std::string_view target) { return restoredTargetHeld(db, target); };

    const auto installActiveFormer = [&](RowId playlistRow, std::string_view playlist, const Value &header,
        ByteView raw, bool checkClosure) {
        const auto body = decodeRecord(raw);
        checkRecordShape(Former, body, Carrier::Mzt, ValueProfile::Muzaiten);
        checkSemanticRecord(Former, body);
        const auto occId = std::string(textMember(body, "id"));
        if (const auto stdIt = standardActiveOccs.find(playlistRow);
            stdIt != standardActiveOccs.end() && stdIt->second.contains(occId)) {
            Query ownerCheck(db, R"(SELECT o.playlist_rid FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
                WHERE i.public_id=?1)", occId);
            if (!ownerCheck.next() || ownerCheck.integer(0) != playlistRow)
                fail(CoreErrorCode::WrongOwner, "Contradictory archived occurrence");
            return;
        }
        if (checkClosure) {
            if (const auto *src = member(member(body, "source"), "source");
                src && !marked(src) && !std::holds_alternative<std::monostate>(src->data)) {
                const auto *sources = member(header, "sources");
                const auto *srcArr = (sources && !marked(sources) && !std::holds_alternative<std::monostate>(sources->data))
                    ? get<Value::Array>(sources) : nullptr;
                const auto *n = get<std::uint64_t>(src);
                if (!n || !srcArr || *n >= srcArr->size()) return;
            }
            std::vector<HistoricalSectionRow> singleRow{{Former, -1, {raw.begin(), raw.end()}}};
            validateArchivedSectionRows(header, false, singleRow, checkStop,
                CoreErrorCode::RecoveryRequired, isTargetHeld);
        }
        std::vector<std::string> prePlaces;
        const bool firstForPlaylist = !result.activePreArchivePlaces.contains(playlistRow);
        if (firstForPlaylist) {
            Query ordered(db, R"(SELECT i.public_id FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
                WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", playlistRow);
            while (ordered.next()) prePlaces.emplace_back(ordered.text(0));
        }
        if (restoreArchivedActiveFormer(db, playlist, raw) && firstForPlaylist)
            result.activePreArchivePlaces.emplace(playlistRow, std::move(prePlaces));
    };

    // Manifest-backed playlists use their latest authoritative snapshot exclusively.
    for (const auto &[playlist, manifest] : result.manifests) {
        checkCancelled(stop);
        Query section(db, R"(SELECT p.playlist_rid,p.retired,p.header FROM playlist p JOIN identity i ON i.rid=p.playlist_rid
            WHERE i.public_id=?1)", playlist);
        if (!section.next()) fail(CoreErrorCode::Unheld, "Archived section has no held playlist");
        const auto playlistRow = section.integer(0);
        const bool playlistRetired = section.integer(1) != 0;
        const auto header = decodeRecord(section.bytes(2));
        if (playlistRetired != manifest.retired)
            fail(CoreErrorCode::RecoveryRequired, "Archived section manifest disagrees with playlist state");

        std::vector<ArchiveSnapshotRow> orderedRows;
        if (const auto it = snapshotRows.find({playlist, manifest.snapshot}); it != snapshotRows.end()) {
            orderedRows.reserve(it->second.size());
            for (const auto &entry : it->second)
                orderedRows.push_back({entry.kind, entry.seq, entry.body});
        }
        if (orderedRows.size() != manifest.count)
            fail(CoreErrorCode::RecoveryRequired, "Archived section snapshot is incomplete or inconsistent");

        sortArchiveSnapshotRows(orderedRows);
        if (archiveSnapshotDigest(orderedRows) != manifest.snapshot)
            fail(CoreErrorCode::RecoveryRequired, "Archived section snapshot digest mismatch");

        std::vector<HistoricalSectionRow> unitRows;
        unitRows.reserve(orderedRows.size());
        for (const auto &entry : orderedRows)
            unitRows.push_back({entry.kind, entry.seq, entry.body});
        validateArchivedSectionRows(header, playlistRetired, unitRows, checkStop,
            CoreErrorCode::RecoveryRequired, isTargetHeld);

        if (playlistRetired) {
            for (const auto &entry : orderedRows) {
                checkCancelled(stop);
                restoreArchivedOrderRow(db, playlist, entry.kind, entry.seq, entry.body);
            }
        } else {
            for (const auto &entry : orderedRows) {
                checkCancelled(stop);
                if (entry.kind != Former || entry.seq != -1)
                    fail(CoreErrorCode::Rejected, "Invalid archived active former row");
                installActiveFormer(playlistRow, playlist, header, entry.body, false);
            }
        }
    }

    // Legacy checkpoints without section-archive manifests fall back to newest-segment-first rows.
    std::map<std::string, RowId> occSegment;
    std::map<std::pair<RowId, RowId>, RowId> ctrlSegment;
    for (auto it = legacyRows.rbegin(); it != legacyRows.rend(); ++it) {
        checkCancelled(stop);
        const auto &row = *it;
        if (result.manifests.contains(row.playlist)) continue;
        Query section(db, R"(SELECT p.playlist_rid,p.retired,p.header FROM playlist p JOIN identity i ON i.rid=p.playlist_rid
            WHERE i.public_id=?1)", row.playlist);
        if (!section.next()) fail(CoreErrorCode::Unheld, "Archived row has no held playlist");
        const auto playlistRow = section.integer(0);
        const bool playlistRetired = section.integer(1) != 0;
        const auto header = decodeRecord(section.bytes(2));
        if (!playlistRetired) {
            if (row.kind != Former || row.seq != -1) continue;
            Query priorSec(stage.rows(), R"(SELECT body FROM incoming
                WHERE kind=?1 AND owner=?2 AND segment<=?3 ORDER BY position DESC LIMIT 1)",
                RowId(Section), row.playlist, row.segment);
            if (priorSec.next()) {
                const auto secBody = decodeRecord(priorSec.bytes(0));
                const auto *retFlag = get<bool>(member(secBody, "retired"));
                if (retFlag && *retFlag) continue;
            }
        } else {
            Query laterSec(stage.rows(), R"(SELECT body FROM incoming
                WHERE kind=?1 AND owner=?2 AND segment>?3 ORDER BY position DESC)",
                RowId(Section), row.playlist, row.segment);
            bool superseded = false;
            while (laterSec.next()) {
                const auto secBody = decodeRecord(laterSec.bytes(0));
                const auto *retFlag = get<bool>(member(secBody, "retired"));
                if (!retFlag || !*retFlag) {
                    superseded = true;
                    break;
                }
            }
            if (superseded) continue;
        }
        if (row.kind == Occurrence || row.kind == Former) {
            const auto rowBody = decodeRecord(row.body);
            const auto occId = std::string(textMember(rowBody, "id"));
            if (!occId.empty()) {
                if (const auto seen = occSegment.find(occId); seen != occSegment.end() && seen->second > row.segment)
                    continue;
                occSegment.emplace(occId, row.segment);
            }
        } else {
            const auto ctrlKey = std::pair{playlistRow, row.seq};
            if (const auto seen = ctrlSegment.find(ctrlKey); seen != ctrlSegment.end() && seen->second > row.segment)
                continue;
            ctrlSegment.emplace(ctrlKey, row.segment);
        }
        if (!playlistRetired) {
            installActiveFormer(playlistRow, row.playlist, header, row.body, true);
        } else {
            restoreArchivedOrderRow(db, row.playlist, row.kind, row.seq, row.body);
        }
    }

    return result;
}

void finalizeActiveArchivedFormers(const Database &db,
    const std::map<RowId, std::vector<std::string>> &activePreArchivePlaces, const PortableStop &stop)
{
    const auto checkStop = [&] { checkCancelled(stop); };
    for (const auto &[playlistRow, prePlaces] : activePreArchivePlaces) {
        checkStop();
        Query hdrRow(db, "SELECT header FROM playlist WHERE playlist_rid=?1", playlistRow);
        if (!hdrRow.next()) continue;
        const auto header = decodeRecord(hdrRow.bytes(0));
        std::map<std::string, std::size_t> finalIndex;
        {
            Query ordered(db, R"(SELECT i.public_id FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
                WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", playlistRow);
            std::size_t idx = 0;
            while (ordered.next()) {
                checkStop();
                finalIndex.emplace(std::string(ordered.text(0)), idx++);
            }
        }
        std::vector<std::size_t> positions;
        positions.reserve(prePlaces.size());
        bool identityPlaces = true;
        for (const auto &occId : prePlaces) {
            const auto mapped = finalIndex.at(occId);
            if (mapped != positions.size()) identityPlaces = false;
            positions.push_back(mapped);
        }
        if (!identityPlaces && Query(db, "SELECT 1 FROM playlist_history WHERE playlist_rid=?1 LIMIT 1", playlistRow).next()) {
            struct SavedControl {
                RecordKind kind;
                std::optional<std::string> recordId;
                Bytes body;
            };
            std::vector<SavedControl> saved;
            {
                Query rows(db, "SELECT kind,record_id,body FROM playlist_history WHERE playlist_rid=?1 ORDER BY seq", playlistRow);
                while (rows.next()) {
                    checkStop();
                    const auto raw = rows.bytes(2);
                    saved.push_back({
                        recordKind(rows.text(0)),
                        rows.null(1) ? std::nullopt : std::optional<std::string>(rows.text(1)),
                        {raw.begin(), raw.end()},
                    });
                }
            }
            write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", playlistRow);
            RowId seq = 0;
            std::vector<std::pair<std::uint64_t, Bytes>> remappedTraces;
            const auto flushTraces = [&] {
                if (remappedTraces.empty()) return;
                std::ranges::sort(remappedTraces, {}, &std::pair<std::uint64_t, Bytes>::first);
                for (const auto &[occIdx, raw] : remappedTraces) {
                    (void)occIdx;
                    write(db, "INSERT INTO playlist_history VALUES(?1,?2,'trace',NULL,?3)", playlistRow, seq++, ByteView(raw));
                }
                remappedTraces.clear();
            };
            for (const auto &entry : saved) {
                checkStop();
                auto body = decodeRecord(entry.body);
                remapPlaylistHistoryPlaces(entry.kind, body, positions);
                auto encoded = encodeRecord(body);
                if (entry.kind == Trace) {
                    const auto *occIdx = get<std::uint64_t>(member(body, "occurrence"));
                    if (!occIdx) fail(CoreErrorCode::Storage, "Invalid restored trace occurrence index");
                    remappedTraces.emplace_back(*occIdx, std::move(encoded));
                } else {
                    flushTraces();
                    write(db, "INSERT INTO playlist_history VALUES(?1,?2,?3,?4,?5)", playlistRow, seq++,
                        recordName(entry.kind),
                        entry.recordId ? std::optional<std::string_view>(*entry.recordId) : std::nullopt,
                        ByteView(encoded));
                }
            }
            flushTraces();
        }
        validatePlaylistCoordinates(db, playlistRow, header, checkStop);
    }
}

struct ResolvedControls {
    struct ResolvedRevision {
        std::vector<std::string> order;
        std::string occurrence;
        std::string below;
        bool operator==(const ResolvedRevision &) const = default;
    };
    bool valid = true;
    std::map<std::string, std::vector<std::string>> versionObserved;
    std::map<std::string, ResolvedRevision> revisionTargets;
    std::map<std::string, std::string> episodeOccurrence;
    std::vector<std::vector<std::string>> baselines;
    std::map<std::string, std::vector<std::pair<std::string, std::string>>> proposalChanges;
    std::set<std::string> referencedOccurrences;
};

ResolvedControls resolveControlTargets(const std::vector<RetiredSourceRow> &controls,
    const std::vector<std::string> &places)
{
    ResolvedControls out;
    const auto resolveIndex = [&](const Value *entry, std::string &target) -> bool {
        const auto *idx = get<std::uint64_t>(entry);
        if (!idx || *idx >= places.size()) {
            out.valid = false;
            return false;
        }
        target = places[*idx];
        out.referencedOccurrences.insert(target);
        return true;
    };
    std::vector<std::string> previousOrder;
    for (const auto &ctrl : controls) {
        const auto body = decodeRecord(ctrl.body);
        switch (ctrl.kind) {
        case Version: {
            std::vector<std::string> observed;
            for (const auto &entry : items(member(body, "observed"))) {
                std::string occ;
                if (!resolveIndex(&entry, occ)) return out;
                observed.push_back(std::move(occ));
            }
            if (!ctrl.id.empty()) out.versionObserved.emplace(ctrl.id, std::move(observed));
            break;
        }
        case Revision: {
            ResolvedControls::ResolvedRevision rev;
            for (const auto &segment : items(member(body, "order"))) {
                if (const auto *run = get<Value::Array>(&segment)) {
                    if (run->size() != 2) { out.valid = false; return out; }
                    const auto *start = get<std::uint64_t>(&(*run)[0]);
                    const auto *length = get<std::uint64_t>(&(*run)[1]);
                    if (!start || !length || *length == 0
                        || *start > previousOrder.size() || *length > previousOrder.size() - *start) {
                        out.valid = false;
                        return out;
                    }
                    using Diff = std::vector<std::string>::difference_type;
                    rev.order.insert(rev.order.end(),
                        previousOrder.begin() + static_cast<Diff>(*start),
                        previousOrder.begin() + static_cast<Diff>(*start + *length));
                } else {
                    std::string occ;
                    if (!resolveIndex(&segment, occ)) return out;
                    rev.order.push_back(std::move(occ));
                }
            }
            if (const auto *occ = member(body, "occurrence")) {
                if (!resolveIndex(occ, rev.occurrence)) return out;
            }
            if (const auto *below = member(body, "below")) {
                if (!resolveIndex(below, rev.below)) return out;
            }
            previousOrder = rev.order;
            if (!ctrl.id.empty()) out.revisionTargets.emplace(ctrl.id, std::move(rev));
            break;
        }
        case Trace: {
            std::string occ;
            if (!resolveIndex(member(body, "occurrence"), occ)) return out;
            for (const auto &episode : items(member(body, "episodes"))) {
                if (const auto epId = textMember(episode, "id"); !epId.empty())
                    out.episodeOccurrence.emplace(std::string(epId), occ);
            }
            break;
        }
        case Baseline: {
            std::vector<std::string> order;
            for (const auto &entry : items(member(body, "order"))) {
                std::string occ;
                if (!resolveIndex(&entry, occ)) return out;
                order.push_back(std::move(occ));
            }
            out.baselines.push_back(std::move(order));
            break;
        }
        case Proposal: {
            std::vector<std::pair<std::string, std::string>> changes;
            for (const auto &change : items(member(body, "changes"))) {
                std::string occ, below;
                if (!resolveIndex(member(change, "occurrence"), occ)) return out;
                if (const auto *belowVal = member(change, "below")) {
                    if (!resolveIndex(belowVal, below)) return out;
                }
                changes.emplace_back(std::move(occ), std::move(below));
            }
            if (!ctrl.id.empty()) out.proposalChanges.emplace(ctrl.id, std::move(changes));
            break;
        }
        default: break;
        }
    }
    return out;
}

void restoreRetiredAncestors(const Database &db, const PortableStage &stage,
    const std::map<std::string, RestoredArchiveManifest> &manifests, const PortableStop &stop)
{
    const auto checkStop = [&] { checkCancelled(stop); };
    const auto concreteValue = [](const Value *value) {
        return value && !marked(value) && !std::holds_alternative<std::monostate>(value->data);
    };
    const auto hasNumericSource = [](const Value &occBody) -> std::optional<std::uint64_t> {
        const auto *src = member(member(occBody, "source"), "source");
        if (!src || marked(src) || std::holds_alternative<std::monostate>(src->data)) return std::nullopt;
        if (const auto *n = get<std::uint64_t>(src)) return *n;
        return std::nullopt;
    };

    // Collect every section-scoped target referenced by extensions or listens
    // across the restored state and staged recovery extensions, and track targets
    // already carried inside portable order proposals.
    std::set<std::string> allReferencedTargets;
    std::set<std::string> proposalCoveredTargets;
    {
        Query about(db, "SELECT DISTINCT i.public_id FROM ext_about a JOIN identity i ON i.rid=a.target_rid");
        while (about.next()) {
            checkStop();
            const auto targetId = about.text(0);
            if (oneOf(prefix(targetId), "occurrence|version|revision|proposal|episode"))
                allReferencedTargets.emplace(targetId);
        }
        Query exts(stage.rows(), "SELECT body FROM incoming WHERE kind=?1 ORDER BY position", RowId(Ext));
        while (exts.next()) {
            checkStop();
            const auto ext = decodeRecord(exts.bytes(0));
            const auto kind = textMember(ext, "kind");
            if (kind == passageKind) {
                const auto *payload = member(ext, "value");
                const auto *body = payload ? member(*payload, "body") : nullptr;
                for (const auto &target : items(member(body, "about"))) {
                    const auto targetId = asText(target);
                    if (oneOf(prefix(targetId), "occurrence|version|revision|proposal|episode"))
                        allReferencedTargets.emplace(targetId);
                }
            } else if (kind == occurrenceKind) {
                if (const auto *occVal = get<std::string>(member(ext, "value")); occVal && !occVal->empty())
                    allReferencedTargets.insert(*occVal);
            } else if (kind == proposalKind) {
                const auto *payload = member(ext, "value");
                if (!payload) continue;
                const auto recName = textMember(*payload, "record");
                if (recName == "header") continue;
                const auto recKind = recordKind(recName);
                const auto *body = member(*payload, "body");
                if (!body) continue;
                if (recKind == Occurrence || recKind == Former || recKind == Version
                    || recKind == Revision || recKind == Proposal) {
                    if (const auto recId = textMember(*body, "id"); !recId.empty())
                        proposalCoveredTargets.emplace(recId);
                } else if (recKind == Trace) {
                    for (const auto &episode : items(member(*body, "episodes"))) {
                        if (const auto epId = textMember(episode, "id"); !epId.empty())
                            proposalCoveredTargets.emplace(epId);
                    }
                }
            }
        }
        constexpr std::string_view occKey = "occurrence";
        const ByteView needle(reinterpret_cast<const std::uint8_t *>(occKey.data()), occKey.size());
        Query listens(stage.rows(), "SELECT body FROM incoming WHERE kind=?1 ORDER BY position", RowId(Listen));
        while (listens.next()) {
            checkStop();
            const auto raw = listens.bytes(0);
            if (std::ranges::search(raw, needle).begin() == raw.end()) continue;
            const auto body = decodeRecord(raw);
            if (const auto occId = textMember(body, "occurrence"); !occId.empty())
                allReferencedTargets.emplace(occId);
        }
    }

    Query retired(db, R"(SELECT p.playlist_rid,i.public_id,p.header
        FROM playlist p JOIN identity i ON i.rid=p.playlist_rid WHERE p.retired=1)");
    while (retired.next()) {
        checkStop();
        const auto playlistRow = retired.integer(0);
        const auto id = std::string(retired.text(1));
        auto heldHeader = decodeRecord(retired.bytes(2));

        // Manifest-backed retired archives are authoritative snapshots; validate
        // them strictly against their own coordinates and reserve ancestor
        // reconstruction and control comparison for pre-manifest legacy chains.
        if (manifests.contains(id)) {
            validatePlaylistCoordinates(db, playlistRow, heldHeader, checkStop);
            continue;
        }

        struct HeldOcc {
            RowId rid;
            std::string id;
            bool current;
            std::optional<RowId> place;
            Bytes raw;
        };

        const auto loadHeldOccs = [&] {
            std::vector<HeldOcc> result;
            Query rows(db, R"(SELECT o.occurrence_rid,i.public_id,o.current,o.place,o.body
                FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
                WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", playlistRow);
            while (rows.next()) {
                checkStop();
                const auto raw = rows.bytes(4);
                result.push_back({
                    rows.integer(0),
                    std::string(rows.text(1)),
                    rows.integer(2) != 0,
                    rows.null(3) ? std::nullopt : std::optional(rows.integer(3)),
                    {raw.begin(), raw.end()},
                });
            }
            return result;
        };
        const auto loadHeldControls = [&] {
            std::vector<RetiredSourceRow> result;
            Query rows(db, "SELECT kind,coalesce(record_id,''),body FROM playlist_history WHERE playlist_rid=?1 ORDER BY seq",
                playlistRow);
            while (rows.next()) {
                checkStop();
                const auto raw = rows.bytes(2);
                result.push_back({recordKind(rows.text(0)), std::string(rows.text(1)), {raw.begin(), raw.end()}});
            }
            return result;
        };
        const auto collectHeldTargets = [&](const std::vector<HeldOcc> &occs,
            const std::vector<RetiredSourceRow> &ctrls) {
            std::set<std::string> targets = proposalCoveredTargets;
            for (const auto &occ : occs) targets.insert(occ.id);
            for (const auto &ctrl : ctrls) {
                if (!ctrl.id.empty()) targets.insert(ctrl.id);
                if (ctrl.kind == Trace) {
                    const auto body = decodeRecord(ctrl.body);
                    for (const auto &episode : items(member(body, "episodes"))) {
                        if (const auto epId = textMember(episode, "id"); !epId.empty())
                            targets.emplace(epId);
                    }
                }
            }
            return targets;
        };

        auto heldOccs = loadHeldOccs();
        auto heldControls = loadHeldControls();
        auto heldTargets = collectHeldTargets(heldOccs, heldControls);

        Query ancestors(stage.rows(), "SELECT position,body FROM incoming WHERE kind=?1 AND owner=?2 ORDER BY position DESC",
            RowId(Section), id);
        bool handledPrimaryAncestor = false;
        while (ancestors.next()) {
            checkStop();
            auto header = decodeRecord(ancestors.bytes(1));
            const auto *retiredFlag = get<bool>(member(header, "retired"));
            if (retiredFlag && *retiredFlag) continue;

            std::vector<RetiredSourceRow> ancestorOccurrences, ancestorFormers, ancestorControls;
            std::set<std::string> ancPlaceIds, ancControlIds;
            {
                Query rows(stage.rows(), R"(SELECT kind,id,body FROM incoming
                    WHERE section=?1 AND kind>?2 AND kind<?3 ORDER BY position)",
                    ancestors.integer(0), RowId(Section), RowId(Trailer));
                while (rows.next()) {
                    checkStop();
                    const auto kind = static_cast<RecordKind>(rows.integer(0));
                    const auto raw = rows.bytes(2);
                    RetiredSourceRow entry{kind, std::string(rows.text(1)), {raw.begin(), raw.end()}};
                    if (kind == Occurrence) {
                        ancPlaceIds.insert(entry.id);
                        ancestorOccurrences.push_back(std::move(entry));
                    } else if (kind == Former) {
                        ancPlaceIds.insert(entry.id);
                        ancestorFormers.push_back(std::move(entry));
                    } else {
                        if (!entry.id.empty()) ancControlIds.insert(entry.id);
                        if (kind == Trace) {
                            const auto body = decodeRecord(entry.body);
                            for (const auto &episode : items(member(body, "episodes"))) {
                                if (const auto epId = textMember(episode, "id"); !epId.empty())
                                    ancControlIds.emplace(epId);
                            }
                        }
                        ancestorControls.push_back(std::move(entry));
                    }
                }
            }

            std::set<std::string> missingPlaceIds, missingControlIds;
            for (const auto &pid : ancPlaceIds) {
                if (allReferencedTargets.contains(pid) && !heldTargets.contains(pid))
                    missingPlaceIds.insert(pid);
            }
            for (const auto &cid : ancControlIds) {
                if (allReferencedTargets.contains(cid) && !heldTargets.contains(cid))
                    missingControlIds.insert(cid);
            }

            if (handledPrimaryAncestor) {
                // Earlier verified active ancestors supply any still-missing
                // extension- or listen-referenced historical context past a
                // historyless intermediate section for pre-manifest archives.
                const bool canMergeControls = heldControls.empty()
                    || std::ranges::all_of(heldControls, [](const auto &ctrl) { return ctrl.kind == Revision; });
                const bool mergeControls = canMergeControls && !missingControlIds.empty();
                if (!mergeControls && missingPlaceIds.empty()) continue;
                std::vector<RetiredSourceRow> ancPlaces;
                if (mergeControls) {
                    ancPlaces.reserve(ancestorOccurrences.size() + ancestorFormers.size());
                    for (const auto &entry : ancestorOccurrences) ancPlaces.push_back(entry);
                    for (const auto &entry : ancestorFormers) ancPlaces.push_back(entry);
                } else {
                    for (const auto &entry : ancestorOccurrences) {
                        if (missingPlaceIds.contains(entry.id)) ancPlaces.push_back(entry);
                    }
                    for (const auto &entry : ancestorFormers) {
                        if (missingPlaceIds.contains(entry.id)) ancPlaces.push_back(entry);
                    }
                }
                mergeRetiredHistoricalContext(db, playlistRow, id, heldHeader, member(header, "sources"),
                    ancPlaces, ancestorControls, mergeControls, checkStop);
                heldOccs = loadHeldOccs();
                heldControls = loadHeldControls();
                heldTargets = collectHeldTargets(heldOccs, heldControls);
                continue;
            }
            handledPrimaryAncestor = true;

            const bool needOccurrences = heldOccs.empty();
            const bool needHistory = heldControls.empty();
            const bool needSources = !concreteValue(member(heldHeader, "sources"));

            bool coordsValid = true;
            try {
                validatePlaylistCoordinates(db, playlistRow, heldHeader, checkStop);
            } catch (const Failure &failure) {
                if (failure.error.code == CoreErrorCode::Cancelled) throw;
                coordsValid = false;
            }

            const auto *heldRev = member(heldHeader, "revision");
            const auto *heldBaseRev = member(heldHeader, "base_revision");
            const auto *ancRev = member(header, "revision");
            const bool sameRevision = heldRev && ancRev && encodeRecord(*heldRev) == encodeRecord(*ancRev);
            const bool baseMatchesAncestor = concreteValue(heldBaseRev) && ancRev
                && encodeRecord(*heldBaseRev) == encodeRecord(*ancRev);
            const bool ancHasNeededTarget = !missingPlaceIds.empty() || !missingControlIds.empty();

            const auto sameControls = [&] {
                if (heldControls.size() != ancestorControls.size()) return false;
                for (std::size_t i = 0; i < heldControls.size(); ++i) {
                    if (heldControls[i].kind != ancestorControls[i].kind
                        || heldControls[i].body != ancestorControls[i].body)
                        return false;
                }
                return true;
            };

            std::vector<std::string> heldPlaceIds, ancOrderedPlaceIds;
            std::set<std::string> heldPlaceSet;
            heldPlaceIds.reserve(heldOccs.size());
            for (const auto &occ : heldOccs) {
                heldPlaceIds.push_back(occ.id);
                heldPlaceSet.insert(occ.id);
            }
            ancOrderedPlaceIds.reserve(ancestorOccurrences.size() + ancestorFormers.size());
            for (const auto &entry : ancestorOccurrences) ancOrderedPlaceIds.push_back(entry.id);
            for (const auto &entry : ancestorFormers) ancOrderedPlaceIds.push_back(entry.id);

            const auto heldRes = resolveControlTargets(heldControls, heldPlaceIds);
            const auto ancRes = resolveControlTargets(ancestorControls, ancOrderedPlaceIds);

            const auto sameControlIdentitySet = [&] {
                if (heldControls.size() != ancestorControls.size() || ancestorControls.empty()) return false;
                for (std::size_t i = 0; i < heldControls.size(); ++i) {
                    if (heldControls[i].kind != ancestorControls[i].kind
                        || heldControls[i].id != ancestorControls[i].id)
                        return false;
                }
                if (heldRes.episodeOccurrence.size() != ancRes.episodeOccurrence.size()) return false;
                for (const auto &[epId, _] : ancRes.episodeOccurrence) {
                    if (!heldRes.episodeOccurrence.contains(epId)) return false;
                }
                return true;
            };

            const bool exactSameControls = sameControls();
            const bool matchingControlSet = exactSameControls || sameControlIdentitySet();
            bool controlIdentityMismatch = !heldControls.empty() && !heldRes.valid;
            if (!heldControls.empty() && !ancestorControls.empty() && heldRes.valid && ancRes.valid) {
                for (const auto &[verId, heldObs] : heldRes.versionObserved) {
                    if (const auto it = ancRes.versionObserved.find(verId); it != ancRes.versionObserved.end() && it->second != heldObs)
                        controlIdentityMismatch = true;
                }
                for (const auto &[revId, heldRevTarget] : heldRes.revisionTargets) {
                    if (const auto it = ancRes.revisionTargets.find(revId); it != ancRes.revisionTargets.end() && !(it->second == heldRevTarget))
                        controlIdentityMismatch = true;
                }
                for (const auto &[epId, heldEpOcc] : heldRes.episodeOccurrence) {
                    if (const auto it = ancRes.episodeOccurrence.find(epId); it != ancRes.episodeOccurrence.end() && it->second != heldEpOcc)
                        controlIdentityMismatch = true;
                }
                for (const auto &[propId, heldProp] : heldRes.proposalChanges) {
                    if (const auto it = ancRes.proposalChanges.find(propId); it != ancRes.proposalChanges.end() && it->second != heldProp)
                        controlIdentityMismatch = true;
                }
                if (matchingControlSet) {
                    if (heldRes.baselines != ancRes.baselines) controlIdentityMismatch = true;
                    for (const auto &occId : ancRes.referencedOccurrences) {
                        if (!heldPlaceSet.contains(occId)) controlIdentityMismatch = true;
                    }
                }
            }

            bool missingAncControlOcc = false;
            for (const auto &occId : ancRes.referencedOccurrences) {
                if (!heldPlaceSet.contains(occId)) {
                    missingAncControlOcc = true;
                    break;
                }
            }

            bool hasCurrentHeld = false;
            for (const auto &occ : heldOccs) hasCurrentHeld |= occ.current;
            const bool recoverEmptyLegacy = needOccurrences
                && (sameRevision || baseMatchesAncestor || ancHasNeededTarget);
            const bool recoverMissingHistory = needHistory && !ancestorControls.empty()
                && (sameRevision || baseMatchesAncestor || ancHasNeededTarget);
            const bool canRecoverPartial = matchingControlSet
                && (exactSameControls || missingAncControlOcc || !hasCurrentHeld);
            const bool recoverPartial = !needOccurrences && !needHistory
                && (!coordsValid || controlIdentityMismatch
                    || (!hasCurrentHeld && !ancestorOccurrences.empty()))
                && !ancestorControls.empty() && canRecoverPartial;
            if (controlIdentityMismatch && !recoverPartial)
                fail(CoreErrorCode::WrongOwner, "Archived playlist controls disagree with ancestor occurrence identities");

            bool restoredFromAncestor = false;

            if (recoverEmptyLegacy || recoverMissingHistory || recoverPartial) {
                std::map<std::string, RowId> heldMap;
                std::set<RowId> usedPlaces;
                bool hasCurrent = false;
                for (const auto &occ : heldOccs) {
                    hasCurrent |= occ.current;
                    if (occ.current && occ.place) usedPlaces.insert(*occ.place);
                    heldMap.emplace(occ.id, occ.rid);
                }

                // Restore the ancestor's place ordinals when archives stored
                // every retired occurrence as former (current=0).
                if (!hasCurrent) {
                    RowId place = 0;
                    for (const auto &entry : ancestorOccurrences) {
                        checkStop();
                        if (const auto found = heldMap.find(entry.id); found != heldMap.end()) {
                            write(db, "UPDATE occurrence SET current=1,place=?2 WHERE occurrence_rid=?1",
                                found->second, place++);
                        } else {
                            restoreArchivedOrderRow(db, id, Occurrence, place++, entry.body);
                        }
                        restoredFromAncestor = true;
                    }
                    for (const auto &entry : ancestorFormers) {
                        checkStop();
                        if (!heldMap.contains(entry.id)) {
                            restoreArchivedOrderRow(db, id, Former, -1, entry.body);
                            restoredFromAncestor = true;
                        }
                    }
                } else {
                    for (std::size_t i = 0; i < ancestorOccurrences.size(); ++i) {
                        checkStop();
                        const auto &entry = ancestorOccurrences[i];
                        if (!heldMap.contains(entry.id)) {
                            const bool fitCurrent = recoverPartial && !usedPlaces.contains(RowId(i));
                            restoreArchivedOrderRow(db, id, fitCurrent ? Occurrence : Former,
                                fitCurrent ? RowId(i) : RowId(-1), entry.body);
                            if (fitCurrent) usedPlaces.insert(RowId(i));
                            restoredFromAncestor = true;
                        }
                    }
                    for (const auto &entry : ancestorFormers) {
                        checkStop();
                        if (!heldMap.contains(entry.id)) {
                            restoreArchivedOrderRow(db, id, Former, -1, entry.body);
                            restoredFromAncestor = true;
                        }
                    }
                }

                if ((recoverMissingHistory || recoverPartial) && !ancestorControls.empty()) {
                    std::map<std::string, std::size_t> finalIndex;
                    {
                        Query ordered(db, R"(SELECT i.public_id FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
                            WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", playlistRow);
                        std::size_t idx = 0;
                        while (ordered.next()) {
                            checkStop();
                            finalIndex.emplace(std::string(ordered.text(0)), idx++);
                        }
                    }
                    std::vector<std::size_t> positions;
                    positions.reserve(ancestorOccurrences.size() + ancestorFormers.size());
                    bool identityMap = true;
                    const auto addPlace = [&](const std::string &occId) {
                        const auto mapped = finalIndex.at(occId);
                        if (mapped != positions.size()) identityMap = false;
                        positions.push_back(mapped);
                    };
                    for (const auto &entry : ancestorOccurrences) addPlace(entry.id);
                    for (const auto &entry : ancestorFormers) addPlace(entry.id);

                    if (needHistory || !identityMap || !exactSameControls) {
                        if (!needHistory)
                            write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", playlistRow);
                        RowId control = 0;
                        if (identityMap) {
                            for (const auto &entry : ancestorControls) {
                                checkStop();
                                restoreArchivedOrderRow(db, id, entry.kind, control++, entry.body);
                            }
                        } else {
                            std::vector<std::pair<std::uint64_t, Bytes>> remappedTraces;
                            const auto flushTraces = [&] {
                                if (remappedTraces.empty()) return;
                                std::ranges::sort(remappedTraces, {}, &std::pair<std::uint64_t, Bytes>::first);
                                for (const auto &[occIdx, raw] : remappedTraces) {
                                    (void)occIdx;
                                    restoreArchivedOrderRow(db, id, Trace, control++, raw);
                                }
                                remappedTraces.clear();
                            };
                            for (const auto &entry : ancestorControls) {
                                checkStop();
                                auto body = decodeRecord(entry.body);
                                remapPlaylistHistoryPlaces(entry.kind, body, positions);
                                auto encoded = encodeRecord(body);
                                if (entry.kind == Trace) {
                                    const auto *occIdx = get<std::uint64_t>(member(body, "occurrence"));
                                    if (!occIdx) fail(CoreErrorCode::Storage, "Invalid restored trace occurrence index");
                                    remappedTraces.emplace_back(*occIdx, std::move(encoded));
                                } else {
                                    flushTraces();
                                    restoreArchivedOrderRow(db, id, entry.kind, control++, encoded);
                                }
                            }
                            flushTraces();
                        }
                        restoredFromAncestor = true;
                    }
                }
                if (restoredFromAncestor) {
                    heldOccs = loadHeldOccs();
                    heldControls = loadHeldControls();
                    heldTargets = collectHeldTargets(heldOccs, heldControls);
                }
            }

            // Repair archived source coordinates against the verified active
            // ancestor for pre-manifest archives when provenance establishes
            // the rows belong to it.
            if (const auto *ancestorSources = member(header, "sources");
                (!heldOccs.empty() || !heldControls.empty())
                && concreteValue(ancestorSources) && !sourcesPreservePrefix(ancestorSources, member(heldHeader, "sources"))) {
                std::map<std::string, Bytes> ancestorOccBodies;
                for (const auto &entry : ancestorOccurrences) ancestorOccBodies.emplace(entry.id, entry.body);
                for (const auto &entry : ancestorFormers) ancestorOccBodies.emplace(entry.id, entry.body);

                const auto *ancArr = get<Value::Array>(ancestorSources);
                const auto *heldArr = concreteValue(member(heldHeader, "sources"))
                    ? get<Value::Array>(member(heldHeader, "sources")) : nullptr;
                const bool rowsFromAncestor = sameRevision || restoredFromAncestor
                    || (needSources && (!heldOccs.empty() || !heldControls.empty()));

                if (rowsFromAncestor) {
                    for (const auto &occ : heldOccs) {
                        if (ancestorOccBodies.contains(occ.id)) continue;
                        const auto srcIdx = hasNumericSource(decodeRecord(occ.raw));
                        if (!srcIdx) continue;
                        if (!ancArr || *srcIdx >= ancArr->size()
                            || (heldArr && *srcIdx < heldArr->size()
                                && encodeRecord((*heldArr)[*srcIdx]) != encodeRecord((*ancArr)[*srcIdx])))
                            fail(CoreErrorCode::WrongOwner, "Contradictory archived playlist sources");
                    }
                    setMember(heldHeader, "sources", decodeRecord(encodeRecord(*ancestorSources)));
                    checkRecordShape(Header, heldHeader, Carrier::Mzt, ValueProfile::Muzaiten);
                    write(db, "UPDATE playlist SET header=?2 WHERE playlist_rid=?1", playlistRow, encodeRecord(heldHeader));
                }
            }
            if (allReferencedTargets.empty()) break;
        }

        // Refuse any restore whose final archived occurrences, history controls,
        // source references, or held-target references remain inconsistent.
        validatePlaylistCoordinates(db, playlistRow, heldHeader, checkStop);
        const auto isTargetHeld = [&](std::string_view target) { return restoredTargetHeld(db, target); };
        std::vector<HistoricalSectionRow> finalRows;
        {
            Query places(db, R"(SELECT o.current,o.place,o.body FROM occurrence o
                JOIN identity i ON i.rid=o.occurrence_rid WHERE o.playlist_rid=?1
                ORDER BY o.current DESC,o.place,i.public_id)", playlistRow);
            while (places.next()) {
                checkStop();
                const auto raw = places.bytes(2);
                finalRows.push_back({
                    places.integer(0) != 0 ? Occurrence : Former,
                    places.null(1) ? RowId(-1) : places.integer(1),
                    {raw.begin(), raw.end()},
                });
            }
            Query controls(db, "SELECT seq,kind,body FROM playlist_history WHERE playlist_rid=?1 ORDER BY seq",
                playlistRow);
            while (controls.next()) {
                checkStop();
                const auto raw = controls.bytes(2);
                finalRows.push_back({recordKind(controls.text(1)), controls.integer(0), {raw.begin(), raw.end()}});
            }
        }
        validateArchivedSectionRows(heldHeader, true, finalRows, checkStop,
            CoreErrorCode::RecoveryRequired, isTargetHeld);
    }
}

void restoreOccurrence(const Database &db, const Value &ext)
{
    const auto [listen, place] = validateListenOccurrenceWitness(ext, CoreErrorCode::Rejected);
    Query history(db, R"(SELECT r.body FROM history_identity i JOIN history_record r USING(rid)
        WHERE i.public_id=?1 AND r.kind='listen')", listen);
    if (!history.next()) fail(CoreErrorCode::Unheld, "Recovery occurrence has no held listen");
    const auto body = decodeRecord(history.bytes(0));
    const auto standard = textMember(body, "occurrence");
    if (member(body, "occurrence") && !marked(member(body, "occurrence")) && standard != place)
        fail(CoreErrorCode::WrongOwner, "Recovery occurrence disagrees with the standard listen");
    Query held(db, R"(SELECT 1 FROM identity i JOIN occurrence o ON o.occurrence_rid=i.rid WHERE i.public_id=?1)", place);
    if (!held.next()) fail(CoreErrorCode::Unheld, "Recovery occurrence has no held place");
    // The occurrence may have been rebound after the listen. The immutable
    // listen ID and place ID identify the event across that change.
    write(db, "INSERT OR IGNORE INTO history_recovery_occurrence VALUES(?1,?2)", listen, place);
    Query prior(db, "SELECT occurrence FROM history_recovery_occurrence WHERE listen=?1", listen);
    if (!prior.next() || prior.text(0) != place)
        fail(CoreErrorCode::WrongOwner, "Recovery listen has contradictory occurrence witnesses");
}

void restorePassage(const Database &db, const Value &ext, const Value &payload,
    CatalogueCommit &catalogue, const PortableStop &stop)
{
    (void)owner(ext, "origin");
    const auto hashed = digest(payload, "digest");
    const auto name = requiredText(payload, "carrier");
    const auto format = carrier(name);
    const auto sequence = integer(payload, "sequence");
    const auto &source = mapMember(payload, "scope");
    const auto &body = mapMember(payload, "body");
    validateRecoveryPassageFields(format, sequence, source, body, CoreErrorCode::Rejected);
    const auto scopeBytes = encodeRecord(source);
    const auto raw = encodeRecord(body);
    write(db, "INSERT OR IGNORE INTO ops_portable_scope VALUES(?1,?2,?3)", view(hashed), name, ByteView(scopeBytes));
    Query scope(db, "SELECT carrier,scope FROM ops_portable_scope WHERE digest=?1", view(hashed));
    if (!scope.next() || scope.text(0) != name || !std::ranges::equal(scope.bytes(1), scopeBytes))
        fail(CoreErrorCode::WrongOwner, "Recovery passage disagrees about its source scope");
    const CatalogueRecord record{Ext, raw};
    const auto commit = acceptCatalogue(db, {{format, textMember(source, "origin"), textMember(source, "generation"),
        textMember(source, "playlist"), ValueProfile::Muzaiten, true}, std::span(&record, 1)}, stop);
    if (commit.changed) {
        catalogue.changed = true;
        catalogue.frontier = commit.frontier;
    }
    const auto id = textMember(body, "id");
    Query held = id.empty() ? Query(db, "SELECT rid FROM ext WHERE anonymous_digest=?1", valueDigest(body))
                            : Query(db, "SELECT e.rid FROM identity i JOIN ext e USING(rid) WHERE i.public_id=?1", id);
    if (!held.next()) fail(CoreErrorCode::Storage, "Scoped recovery extension is missing");
    write(db, "INSERT OR IGNORE INTO ops_portable_extension_source VALUES(?1,?2,?3,?4)",
        view(hashed), sequence, held.integer(0), ByteView(raw));
    Query prior(db, "SELECT ext_rid,body FROM ops_portable_extension_source WHERE digest=?1 AND seq=?2", view(hashed), sequence);
    if (!prior.next() || prior.integer(0) != held.integer(0) || !std::ranges::equal(prior.bytes(1), raw))
        fail(CoreErrorCode::WrongOwner, "Recovery passage disagrees about its source record");
}

void restoreProposal(const Database &db, const Value &ext, const Value &payload, bool headers,
    std::map<std::pair<RowId, Bytes>, std::optional<Bytes>> *seenHeaderSegments = nullptr)
{
    const auto sequence = integer(payload, "sequence");
    if ((sequence == -1) != headers) return;
    const auto playlist = owner(ext, "playlist");
    const auto hashed = digest(payload, "digest");
    const auto kind = recordKind(requiredText(payload, "record"));
    const auto &body = mapMember(payload, "body");
    const auto bytes = encodeRecord(body);
    Query held(db, R"(SELECT p.playlist_rid,p.kind FROM playlist p JOIN identity i ON i.rid=p.playlist_rid
        WHERE i.public_id=?1)", playlist);
    if (!held.next()) fail(CoreErrorCode::Unheld, "Recovery proposal needs a held playlist");
    const auto row = held.integer(0);
    checkRecordShape(kind, body, Carrier::Mzt, ValueProfile::Muzaiten);
    checkSemanticRecord(kind, body);
    if (headers) {
        const auto *retired = get<bool>(member(payload, "retired"));
        if (kind != Header || !retired || textMember(body, "playlist") != playlist || textMember(body, "kind") != held.text(1))
            fail(CoreErrorCode::WrongOwner, "Invalid recovery proposal header");
        const auto format = carrier(requiredText(payload, "carrier"));
        if (format == Carrier::Mhm) fail(CoreErrorCode::Rejected, "History cannot carry an order proposal");
        std::optional<Bytes> segBytes;
        if (member(payload, "segment")) {
            const auto segment = digest(payload, "segment");
            const auto segView = view(segment);
            segBytes.emplace(segView.begin(), segView.end());
        }
        write(db, "INSERT OR IGNORE INTO ops_portable_proposal VALUES(?1,?2,?3,?4)",
            row, view(hashed), ByteView(bytes), RowId(*retired));
        write(db, "INSERT OR IGNORE INTO ops_portable_proposal_carrier VALUES(?1,?2,?3)", row, view(hashed), RowId(format));
        Query prior(db, R"(SELECT header,retired,carrier FROM ops_portable_proposal
            JOIN ops_portable_proposal_carrier USING(playlist_rid,digest) WHERE playlist_rid=?1 AND digest=?2)",
            row, view(hashed));
        if (!prior.next() || !std::ranges::equal(prior.bytes(0), bytes) || prior.integer(1) != *retired
            || prior.integer(2) != RowId(format))
            fail(CoreErrorCode::WrongOwner, "Contradictory recovery proposal header");
        if (seenHeaderSegments) {
            const auto hashView = view(hashed);
            const Bytes hashKey(hashView.begin(), hashView.end());
            const auto [segIt, segInserted] = seenHeaderSegments->try_emplace({row, hashKey}, segBytes);
            if (!segInserted && segIt->second != segBytes)
                fail(CoreErrorCode::WrongOwner, "Contradictory recovery proposal segment");
        }
        if (segBytes) {
            write(db, "INSERT OR IGNORE INTO ops_portable_proposal_segment VALUES(?1,?2,?3)",
                row, view(hashed), ByteView(*segBytes));
            Query priorSegment(db, "SELECT segment FROM ops_portable_proposal_segment WHERE playlist_rid=?1 AND digest=?2",
                row, view(hashed));
            if (!priorSegment.next() || !std::ranges::equal(priorSegment.bytes(0), ByteView(*segBytes)))
                fail(CoreErrorCode::WrongOwner, "Contradictory recovery proposal segment");
        }
    } else {
        if (sequence < 0 || kind <= Section || kind >= Trailer)
            fail(CoreErrorCode::Rejected, "Invalid recovery proposal row");
        if (!Query(db, "SELECT 1 FROM ops_portable_proposal WHERE playlist_rid=?1 AND digest=?2 LIMIT 1",
                row, view(hashed)).next())
            fail(CoreErrorCode::RecoveryRequired, "Recovery proposal row has no header");
        if (kind == Occurrence || kind == Former) {
            const auto id = textMember(body, "id");
            write(db, "INSERT OR IGNORE INTO ops_portable_occurrence_owner VALUES(?1,?2)", id, playlist);
            Query prior(db, "SELECT owner FROM ops_portable_occurrence_owner WHERE id=?1", id);
            if (!prior.next() || prior.text(0) != playlist)
                fail(CoreErrorCode::WrongOwner, "Recovery proposal occurrence has another owner");
        }
        write(db, "INSERT OR IGNORE INTO ops_portable_proposal_record VALUES(?1,?2,?3,?4,?5)",
            row, view(hashed), sequence, recordName(kind), ByteView(bytes));
        Query prior(db, R"(SELECT kind,body FROM ops_portable_proposal_record
            WHERE playlist_rid=?1 AND digest=?2 AND seq=?3)", row, view(hashed), sequence);
        if (!prior.next() || prior.text(0) != recordName(kind) || !std::ranges::equal(prior.bytes(1), bytes))
            fail(CoreErrorCode::WrongOwner, "Contradictory recovery proposal row");
    }
}

struct RestoredHistoricalSection {
    Carrier carrier = Carrier::Mlb;
    std::map<RowId, HistoricalSectionRow> rowsBySeq;
};

void restoreHistoricalSection(const Database &db, const Value &ext, const Value &payload,
    std::map<std::pair<Bytes, std::string>, RestoredHistoricalSection> &collected,
    std::map<std::pair<Bytes, RowId>, std::string> &historicalRowOwner)
{
    const auto playlist = owner(ext, "playlist");
    if (textMember(ext, "class") != "private")
        fail(CoreErrorCode::Rejected, "Invalid recovery historical section class");
    const auto hashed = digest(payload, "digest");
    const auto format = carrier(requiredText(payload, "carrier"));
    if (format == Carrier::Mhm) fail(CoreErrorCode::Rejected, "History cannot carry a historical section");
    const auto kind = recordKind(requiredText(payload, "record"));
    const auto sequence = integer(payload, "sequence");
    if (sequence < 0) fail(CoreErrorCode::Rejected, "Invalid recovery historical section sequence");
    const bool isHeader = (kind == Header && format == Carrier::Mzt) || (kind == Section && format == Carrier::Mlb);
    if (!isHeader && (kind < Occurrence || kind > Binding))
        fail(CoreErrorCode::Rejected, "Invalid recovery historical section record kind");
    const auto &body = mapMember(payload, "body");
    const auto bytes = encodeRecord(body);
    Query held(db, R"(SELECT p.playlist_rid,p.kind FROM playlist p JOIN identity i ON i.rid=p.playlist_rid
        WHERE i.public_id=?1)", playlist);
    if (!held.next()) fail(CoreErrorCode::Unheld, "Recovery historical section needs a held playlist");
    checkRecordShape(kind, body, format, ValueProfile::Muzaiten);
    checkSemanticRecord(kind, body);
    if (isHeader) {
        if (textMember(body, "playlist") != playlist || textMember(body, "kind") != held.text(1))
            fail(CoreErrorCode::WrongOwner, "Invalid recovery historical section header");
    } else if (kind == Occurrence || kind == Former) {
        const auto id = textMember(body, "id");
        write(db, "INSERT OR IGNORE INTO ops_portable_occurrence_owner VALUES(?1,?2)", id, playlist);
        Query prior(db, "SELECT owner FROM ops_portable_occurrence_owner WHERE id=?1", id);
        if (!prior.next() || prior.text(0) != playlist)
            fail(CoreErrorCode::WrongOwner, "Recovery historical occurrence has another owner");
    }
    const auto digView = view(hashed);
    const Bytes digBytes(digView.begin(), digView.end());
    const auto [ownerIt, ownerInserted] = historicalRowOwner.try_emplace({digBytes, sequence}, std::string(playlist));
    if (!ownerInserted && ownerIt->second != playlist)
        fail(CoreErrorCode::WrongOwner, "Contradictory recovery historical section row");
    write(db, "INSERT OR IGNORE INTO ops_portable_inert VALUES(?1,?2,?3,?4,?5)",
        digView, sequence, RowId(format), recordName(kind), ByteView(bytes));
    Query prior(db, "SELECT carrier,kind,body FROM ops_portable_inert WHERE digest=?1 AND seq=?2",
        digView, sequence);
    if (!prior.next() || prior.integer(0) != RowId(format) || prior.text(1) != recordName(kind)
        || !std::ranges::equal(prior.bytes(2), bytes))
        fail(CoreErrorCode::WrongOwner, "Contradictory recovery historical section row");

    const auto key = std::pair{digBytes, std::string(playlist)};
    auto [it, inserted] = collected.try_emplace(key, RestoredHistoricalSection{format, {}});
    if (!inserted && it->second.carrier != format)
        fail(CoreErrorCode::RecoveryRequired, "Recovery historical section mixes carrier formats");
    it->second.rowsBySeq.try_emplace(sequence, HistoricalSectionRow{kind, sequence, bytes});
}

void restoreInertExtension(const Database &db, const Value &payload)
{
    const auto hashed = digest(payload, "digest");
    const auto format = carrier(requiredText(payload, "carrier"));
    const auto sequence = integer(payload, "sequence");
    if (sequence < 0) fail(CoreErrorCode::Rejected, "Invalid recovery inert extension sequence");
    const auto &body = mapMember(payload, "body");
    checkRecordShape(Ext, body, format, ValueProfile::Muzaiten);
    checkSemanticRecord(Ext, body);
    const auto extId = textMember(body, "id");
    if (extId.empty()) fail(CoreErrorCode::Rejected, "Invalid recovery inert extension identity");
    checkIdentity(extId, "ext");
    if (!isPortableConfigurationExt(body))
        fail(CoreErrorCode::Rejected, "Recovery inert extension must be a portable configuration");
    const auto bytes = encodeRecord(body);
    write(db, "INSERT OR IGNORE INTO ops_portable_inert VALUES(?1,?2,?3,'ext',?4)",
        view(hashed), sequence, RowId(format), ByteView(bytes));
    Query prior(db, "SELECT carrier,kind,body FROM ops_portable_inert WHERE digest=?1 AND seq=?2",
        view(hashed), sequence);
    if (!prior.next() || prior.integer(0) != RowId(format) || prior.text(1) != "ext"
        || !std::ranges::equal(prior.bytes(2), bytes))
        fail(CoreErrorCode::WrongOwner, "Contradictory recovery inert extension");
}

void restoreEvent(const Database &db, const Value &ext, const Value &payload)
{
    const auto id = requiredText(payload, "id");
    const auto hashed = valueDigest(stringValue(id));
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hashedHex;
    hashedHex.reserve(hashed.size() * 2);
    for (const auto byte : hashed) {
        hashedHex.push_back(kHex[(byte >> 4u) & 0x0Fu]);
        hashedHex.push_back(kHex[byte & 0x0Fu]);
    }
    const auto expected = std::string(eventPrefix) + hashedHex + "/1";
    const auto kind = requiredText(payload, "kind");
    const auto sequence = integer(payload, "sequence");
    const auto *raw = get<Bytes>(member(payload, "json"));
    if (!raw || sequence <= 0 || id.empty() || id.size() > 1024 || textMember(ext, "kind") != expected
        || !oneOf(kind, "play-event/1|org.muzaiten.queue-removal/1|org.muzaiten.radio-pick/1|org.muzaiten.forget-behavior/1"))
        fail(CoreErrorCode::Rejected, "Invalid recovery observation event");
    const auto json = native::parseJson(
        std::string_view(reinterpret_cast<const char *>(raw->data()), raw->size()));
    if (!json || !json->is_object()) fail(CoreErrorCode::Rejected, "Invalid recovery observation body");
    const std::string clean = native::dumpJson(checkpointEventBodyJson(*json));
    const ByteView cleanView(reinterpret_cast<const std::uint8_t *>(clean.data()), clean.size());
    write(db, "INSERT OR IGNORE INTO history_runtime VALUES(?1,?2,?3,?4)", sequence, id, kind, cleanView);
    Query existing(db, "SELECT event_id,kind,body FROM history_runtime WHERE sequence=?1", sequence);
    if (!existing.next() || existing.text(0) != id || existing.text(1) != kind || !std::ranges::equal(existing.bytes(2), cleanView))
        fail(CoreErrorCode::WrongOwner, "Contradictory recovery observation event");
}

auto extensions(const PortableStage &stage)
{
    return Query(stage.rows(), "SELECT body,segment FROM incoming WHERE kind=?1 ORDER BY position", RowId(Ext));
}

bool hasTable(const Database &db, std::string_view name)
{
    return Query(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1", name).next();
}

bool portableConfiguration(const Value &body)
{
    const auto name = textMember(body, "kind");
    return items(member(body, "about")).empty() || name.starts_with("org.muzaiten.recovery-")
        || name == "org.muzaiten.delivery-obligation/1";
}

template<class T>
void appendItems(std::vector<T> &existing, std::vector<T> &&more)
{
    existing.insert(existing.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
}

void mergeCatalogueBatch(const Database &db, const CatalogueSource &source, std::span<const CatalogueRecord> batch,
    CatalogueCommit *catalogue, const PortableStop &stop)
{
    if (batch.empty()) return;
    auto commit = acceptCatalogue(db, {source, batch}, stop);
    if (!catalogue || !commit.changed) return;
    catalogue->frontier = commit.frontier;
    catalogue->changed = true;
    queueBindingChanges(db, commit.invalidation);
    recordInvalidation(db, commit);
    appendItems(catalogue->invalidation.links, std::move(commit.invalidation.links));
    appendItems(catalogue->invalidation.annotations, std::move(commit.invalidation.annotations));
    appendItems(catalogue->invalidation.aliases, std::move(commit.invalidation.aliases));
    appendItems(catalogue->invalidation.holdings, std::move(commit.invalidation.holdings));
    appendItems(catalogue->changedListingInstances, std::move(commit.changedListingInstances));
}

void applyCheckpointTrust(const Database &db, const PortableStage &stage, std::string_view predecessor,
    const Database *priorCore, std::string_view priorCoreOrigin, const PortableStop &stop)
{
    const auto writer = readInstallation(db).writerOrigin;
    std::set<std::string> checkpointPredecessors{std::string(predecessor)};
    std::set<std::string> checkpointUsers;

    std::optional<Value> policy;
    RowId segment = 0;
    auto rows = extensions(stage);
    while (rows.next()) {
        checkCancelled(stop);
        auto ext = decodeRecord(rows.bytes(0));
        if (textMember(ext, "kind") != trustKind) continue;
        if (segment == rows.integer(1) || !items(member(ext, "about")).empty()
            || textMember(ext, "class") != "private" || !get<Value::Array>(member(ext, "value")))
            fail(CoreErrorCode::Rejected, "Invalid checkpoint trust policy");
        segment = rows.integer(1);
        policy = std::move(ext);
    }
    if (policy) {
        const auto &entries = items(member(*policy, "value"));
        if (entries.size() > 16384) fail(CoreErrorCode::ResourceRefused, "Checkpoint trust policy exceeds its budget");
        for (const auto &entry : entries) {
            checkCancelled(stop);
            const auto &pair = items(&entry);
            if (pair.size() != 2) fail(CoreErrorCode::Rejected, "Invalid checkpoint trust entry");
            const auto origin = asText(pair[0]);
            checkIdentity(origin, "origin");
            auto basis = asText(pair[1]);
            if (basis == "own-origin") {
                if (origin != predecessor) fail(CoreErrorCode::WrongOwner, "Checkpoint claims another own origin");
                basis = "predecessor";
            }
            if (!oneOf(basis, "predecessor|user"))
                fail(CoreErrorCode::Rejected, "Unknown checkpoint trust basis");
            if (origin == writer)
                fail(CoreErrorCode::WrongOwner, "Checkpoint claims the fresh writer origin");
            if (basis == "predecessor") checkpointPredecessors.emplace(origin);
            else checkpointUsers.emplace(origin);
        }
    }

    if (!priorCore) {
        for (const auto &origin : checkpointPredecessors)
            write(db, "INSERT OR IGNORE INTO principal_trust VALUES(?1,'predecessor')", identity(db, origin));
        for (const auto &origin : checkpointUsers)
            write(db, "INSERT OR IGNORE INTO principal_trust VALUES(?1,'user')", identity(db, origin));
        return;
    }

    std::set<std::string> priorPredecessors{std::string(priorCoreOrigin)};
    std::set<std::string> priorUsers;
    Query priorTrust(*priorCore, R"(SELECT i.public_id,t.basis FROM principal_trust t
        JOIN identity i ON i.rid=t.origin_rid ORDER BY i.public_id,t.basis)");
    while (priorTrust.next()) {
        checkCancelled(stop);
        const auto origin = priorTrust.text(0);
        const auto basis = priorTrust.text(1);
        checkIdentity(origin, "origin");
        if (origin == writer) fail(CoreErrorCode::WrongOwner, "Prior generation claims the fresh writer origin");
        if (basis == "own-origin" || basis == "predecessor") priorPredecessors.emplace(origin);
        else if (basis == "user") priorUsers.emplace(origin);
    }

    for (const auto &origin : priorPredecessors)
        write(db, "INSERT OR IGNORE INTO principal_trust VALUES(?1,'predecessor')", identity(db, origin));
    for (const auto &origin : checkpointPredecessors)
        write(db, "INSERT OR IGNORE INTO principal_trust VALUES(?1,'predecessor')", identity(db, origin));

    const bool checkpointDescendsFromPrior = checkpointPredecessors.contains(std::string(priorCoreOrigin));
    const bool priorDescendsFromCheckpoint = priorPredecessors.contains(std::string(predecessor));
    if (checkpointDescendsFromPrior && !priorDescendsFromCheckpoint) {
        for (const auto &origin : checkpointUsers)
            write(db, "INSERT OR IGNORE INTO principal_trust VALUES(?1,'user')", identity(db, origin));
    } else if (priorDescendsFromCheckpoint && !checkpointDescendsFromPrior) {
        for (const auto &origin : priorUsers)
            write(db, "INSERT OR IGNORE INTO principal_trust VALUES(?1,'user')", identity(db, origin));
    } else if (checkpointDescendsFromPrior && priorDescendsFromCheckpoint) {
        for (const auto &origin : checkpointUsers)
            write(db, "INSERT OR IGNORE INTO principal_trust VALUES(?1,'user')", identity(db, origin));
    } else {
        for (const auto &origin : priorUsers)
            write(db, "INSERT OR IGNORE INTO principal_trust VALUES(?1,'user')", identity(db, origin));
        for (const auto &origin : checkpointUsers)
            write(db, "INSERT OR IGNORE INTO principal_trust VALUES(?1,'user')", identity(db, origin));
    }
}

void mergeCoreRecordsFrom(const Database &target, const Database &priorCore, std::string_view priorCoreOrigin,
    CatalogueCommit *catalogue, const PortableStop &stop)
{
    const CatalogueSource defaultSource{Carrier::Mlb, priorCoreOrigin, {}, {}, ValueProfile::Muzaiten, true};
    const auto flushKind = [&](RecordKind kind, Query &rows) {
        std::vector<Bytes> bodies;
        std::size_t bytes = 0;
        const auto flush = [&] {
            if (bodies.empty()) return;
            std::vector<CatalogueRecord> batch;
            batch.reserve(bodies.size());
            for (const auto &raw : bodies) batch.push_back({kind, raw});
            mergeCatalogueBatch(target, defaultSource, batch, catalogue, stop);
            bodies.clear();
            bytes = 0;
        };
        while (rows.next()) {
            checkCancelled(stop);
            const auto raw = rows.bytes(0);
            if (bodies.size() == CatalogueBatch::maxRecords || raw.size() > CatalogueBatch::maxBytes - bytes)
                flush();
            bodies.emplace_back(raw.begin(), raw.end());
            bytes += raw.size();
        }
        flush();
    };

    for (const auto kind : {Artist, Work, ReleaseGroup, Release, Recording, Listing, Connection, File, Artwork,
            Collection, Member}) {
        Query rows(priorCore, "SELECT r.body FROM entity e JOIN record r USING(rid) WHERE e.kind=?1 ORDER BY e.rid",
            recordName(kind));
        flushKind(kind, rows);
    }
    {
        Query links(priorCore, "SELECT r.body FROM link l JOIN record r USING(rid) ORDER BY l.rid");
        flushKind(Link, links);
    }
    {
        Query annotations(priorCore, "SELECT r.body FROM annotation a JOIN record r USING(rid) ORDER BY a.rid");
        flushKind(Annotation, annotations);
    }
    {
        Query evidence(priorCore, "SELECT r.body FROM evidence e JOIN record r USING(rid) ORDER BY e.rid");
        flushKind(Evidence, evidence);
    }

    std::set<RowId> scopedExtRids;
    if (hasTable(priorCore, "ops_portable_scope") && hasTable(priorCore, "ops_portable_extension_source")) {
        Query scoped(priorCore, R"(SELECT e.digest,s.carrier,s.scope,e.seq,e.ext_rid,e.body,s.digest
            FROM ops_portable_extension_source e
            LEFT JOIN ops_portable_scope s USING(digest)
            ORDER BY e.digest,e.seq)");
        while (scoped.next()) {
            checkCancelled(stop);
            const auto scopeDigest = scoped.bytes(0);
            if (scoped.type(0) != SQLITE_BLOB || scopeDigest.size() != 32)
                fail(CoreErrorCode::RecoveryRequired, "Prior scoped extension has an invalid source digest");
            if (scoped.null(6) || scoped.type(1) != SQLITE_TEXT || scoped.type(2) != SQLITE_BLOB)
                fail(CoreErrorCode::RecoveryRequired, "Prior scoped extension is missing its source scope");
            if (scoped.type(3) != SQLITE_INTEGER)
                fail(CoreErrorCode::RecoveryRequired, "Prior scoped extension has an invalid sequence");
            if (scoped.type(5) != SQLITE_BLOB)
                fail(CoreErrorCode::RecoveryRequired, "Prior scoped extension has an invalid body");
            const auto raw = scoped.bytes(5);
            const auto body = decodeRecord(raw);
            if (portableConfiguration(body)) continue;
            scopedExtRids.insert(scoped.integer(4));
            const auto carrierName = scoped.text(1);
            const auto scopeBytes = scoped.bytes(2);
            const auto scopeMap = decodeRecord(scopeBytes);
            const auto format = carrier(carrierName);
            const auto seq = scoped.integer(3);
            validateRecoveryPassageFields(format, seq, scopeMap, body, CoreErrorCode::RecoveryRequired);
            write(target, "INSERT OR IGNORE INTO ops_portable_scope VALUES(?1,?2,?3)",
                scopeDigest, carrierName, scopeBytes);
            Query checkScope(target, "SELECT carrier,scope FROM ops_portable_scope WHERE digest=?1", scopeDigest);
            if (!checkScope.next() || checkScope.text(0) != carrierName
                || !std::ranges::equal(checkScope.bytes(1), scopeBytes))
                fail(CoreErrorCode::WrongOwner, "Prior scoped extension disagrees about its source scope");
            const CatalogueRecord rec{Ext, raw};
            const CatalogueSource src{format, textMember(scopeMap, "origin"), textMember(scopeMap, "generation"),
                textMember(scopeMap, "playlist"), ValueProfile::Muzaiten, true};
            mergeCatalogueBatch(target, src, std::span(&rec, 1), catalogue, stop);
            const auto id = textMember(body, "id");
            Query held = id.empty()
                ? Query(target, "SELECT rid FROM ext WHERE anonymous_digest=?1", valueDigest(body))
                : Query(target, "SELECT e.rid FROM identity i JOIN ext e USING(rid) WHERE i.public_id=?1", id);
            if (!held.next()) fail(CoreErrorCode::Storage, "Merged scoped extension holding is missing");
            write(target, "INSERT OR IGNORE INTO ops_portable_extension_source VALUES(?1,?2,?3,?4)",
                scopeDigest, seq, held.integer(0), raw);
            Query checkSrc(target, "SELECT ext_rid,body FROM ops_portable_extension_source WHERE digest=?1 AND seq=?2",
                scopeDigest, seq);
            if (!checkSrc.next() || checkSrc.integer(0) != held.integer(0)
                || !std::ranges::equal(checkSrc.bytes(1), raw))
                fail(CoreErrorCode::WrongOwner, "Prior scoped extension disagrees about its source record");
        }
    }

    {
        std::vector<Bytes> bodies;
        std::size_t bytes = 0;
        const auto flush = [&] {
            if (bodies.empty()) return;
            std::vector<CatalogueRecord> batch;
            batch.reserve(bodies.size());
            for (const auto &raw : bodies) batch.push_back({Ext, raw});
            mergeCatalogueBatch(target, defaultSource, batch, catalogue, stop);
            bodies.clear();
            bytes = 0;
        };
        Query exts(priorCore, "SELECT e.rid,r.body FROM ext e JOIN record r USING(rid) ORDER BY e.rid");
        while (exts.next()) {
            checkCancelled(stop);
            if (scopedExtRids.contains(exts.integer(0))) continue;
            const auto raw = exts.bytes(1);
            if (portableConfiguration(decodeRecord(raw))) continue;
            if (bodies.size() == CatalogueBatch::maxRecords || raw.size() > CatalogueBatch::maxBytes - bytes)
                flush();
            bodies.emplace_back(raw.begin(), raw.end());
            bytes += raw.size();
        }
        flush();
    }

    if (hasTable(priorCore, "ops_portable_inert")) {
        Query inert(priorCore, "SELECT digest,seq,carrier,body FROM ops_portable_inert WHERE kind='ext' ORDER BY digest,seq");
        while (inert.next()) {
            checkCancelled(stop);
            const auto dig = inert.bytes(0);
            const auto seq = inert.integer(1);
            const auto fmt = inert.integer(2);
            const auto bodyBytes = inert.bytes(3);
            write(target, "INSERT OR IGNORE INTO ops_portable_inert VALUES(?1,?2,?3,'ext',?4)",
                dig, seq, fmt, bodyBytes);
            Query checkInert(target, "SELECT carrier,kind,body FROM ops_portable_inert WHERE digest=?1 AND seq=?2",
                dig, seq);
            if (!checkInert.next() || checkInert.integer(0) != fmt || checkInert.text(1) != "ext"
                || !std::ranges::equal(checkInert.bytes(2), bodyBytes))
                fail(CoreErrorCode::WrongOwner, "Prior inert portable extension conflicts with restored row");
        }
    }
}

bool concreteVal(const Value *value)
{
    return value && !marked(value) && !std::holds_alternative<std::monostate>(value->data);
}

bool sameEncodedValue(const Value *left, const Value *right)
{
    return left && right ? encodeRecord(*left) == encodeRecord(*right) : left == right;
}

int historyDepthOf(const Value &header)
{
    const auto mode = textMember(header, "history");
    return mode == "full" ? 2 : mode == "orders" ? 1 : 0;
}

std::set<std::string> collectListenReferencedOccurrences(const Database &priorHistory, const Database &db,
    const std::function<void()> &checkStop)
{
    std::set<std::string> referenced;
    constexpr std::string_view occKey = "occurrence";
    const ByteView needle(reinterpret_cast<const std::uint8_t *>(occKey.data()), occKey.size());
    const auto scanListens = [&](const Database &source) {
        if (!hasTable(source, "history_record")) return;
        Query listens(source, "SELECT body FROM history_record WHERE kind='listen'");
        while (listens.next()) {
            checkStop();
            const auto raw = listens.bytes(0);
            if (std::ranges::search(raw, needle).begin() == raw.end()) continue;
            const auto body = decodeRecord(raw);
            const auto *occVal = member(body, "occurrence");
            if (!occVal || marked(occVal)) continue;
            if (const auto occId = asText(*occVal); !occId.empty())
                referenced.emplace(occId);
        }
    };
    const auto scanRecovery = [&](const Database &source) {
        if (!hasTable(source, "history_recovery_occurrence")) return;
        Query rows(source, "SELECT occurrence FROM history_recovery_occurrence");
        while (rows.next()) {
            checkStop();
            if (const auto occId = rows.text(0); !occId.empty())
                referenced.emplace(occId);
        }
    };
    scanListens(priorHistory);
    scanRecovery(priorHistory);
    // Attached History in the target database holds restored checkpoint listens.
    {
        Query listens(db, "SELECT body FROM history_record WHERE kind='listen'");
        while (listens.next()) {
            checkStop();
            const auto raw = listens.bytes(0);
            if (std::ranges::search(raw, needle).begin() == raw.end()) continue;
            const auto body = decodeRecord(raw);
            const auto *occVal = member(body, "occurrence");
            if (!occVal || marked(occVal)) continue;
            if (const auto occId = asText(*occVal); !occId.empty())
                referenced.emplace(occId);
        }
        Query rows(db, "SELECT occurrence FROM history_recovery_occurrence");
        while (rows.next()) {
            checkStop();
            if (const auto occId = rows.text(0); !occId.empty())
                referenced.emplace(occId);
        }
    }
    return referenced;
}

void validateMergedListenWitnesses(const Database &db, const std::function<void()> &checkStop)
{
    constexpr std::string_view occKey = "occurrence";
    const ByteView needle(reinterpret_cast<const std::uint8_t *>(occKey.data()), occKey.size());
    Query listens(db, R"(SELECT i.public_id,r.body FROM history_identity i
        JOIN history_record r USING(rid) WHERE r.kind='listen' ORDER BY r.rid)");
    while (listens.next()) {
        checkStop();
        const auto raw = listens.bytes(1);
        if (std::ranges::search(raw, needle).begin() == raw.end()) continue;
        const auto body = decodeRecord(raw);
        const auto *occVal = member(body, "occurrence");
        if (!occVal || marked(occVal)) continue;
        const auto occId = asText(*occVal);
        if (occId.empty()) continue;
        if (!Query(db, R"(SELECT 1 FROM identity i JOIN occurrence o ON o.occurrence_rid=i.rid
                WHERE i.public_id=?1 LIMIT 1)", occId).next())
            fail(CoreErrorCode::RecoveryRequired,
                "A listen references an occurrence absent from the checkpoint");
    }
    Query witnesses(db, "SELECT listen,occurrence FROM history_recovery_occurrence ORDER BY listen");
    while (witnesses.next()) {
        checkStop();
        const auto listenId = witnesses.text(0);
        const auto occId = witnesses.text(1);
        checkIdentity(listenId, "listen");
        checkIdentity(occId, "occurrence");
        Query listenRow(db, R"(SELECT r.body FROM history_identity i JOIN history_record r USING(rid)
            WHERE i.public_id=?1 AND r.kind='listen')", listenId);
        if (!listenRow.next())
            fail(CoreErrorCode::RecoveryRequired, "A recovery occurrence witness has no held listen");
        const auto listenBody = decodeRecord(listenRow.bytes(0));
        const auto *standard = member(listenBody, "occurrence");
        if (standard && !marked(standard) && asText(*standard) != occId)
            fail(CoreErrorCode::WrongOwner, "Prior recovery listen has contradictory occurrence witness");
        if (!Query(db, R"(SELECT 1 FROM identity i JOIN occurrence o ON o.occurrence_rid=i.rid
                WHERE i.public_id=?1 LIMIT 1)", occId).next())
            fail(CoreErrorCode::RecoveryRequired,
                "A listen references an occurrence absent from the checkpoint");
    }
}

std::optional<std::vector<std::size_t>> computeReconcileSourceMap(const Database &db, RowId playlistRow,
    Value &heldHeader, const Value *incomingSourcesVal, const std::function<void()> &checkStop)
{
    const auto *heldSourcesVal = member(heldHeader, "sources");
    if (!concreteVal(heldSourcesVal) && concreteVal(incomingSourcesVal)) {
        setMember(heldHeader, "sources", decodeRecord(encodeRecord(*incomingSourcesVal)));
        heldSourcesVal = member(heldHeader, "sources");
    }
    if (!concreteVal(incomingSourcesVal)) return std::vector<std::size_t>{};
    if (!concreteVal(heldSourcesVal)) return std::nullopt;
    const auto *heldArr = get<Value::Array>(heldSourcesVal);
    const auto *incArr = get<Value::Array>(incomingSourcesVal);
    if (!heldArr || !incArr) return std::nullopt;

    std::vector<Bytes> heldEncoded, incEncoded;
    heldEncoded.reserve(heldArr->size());
    for (const auto &entry : *heldArr) heldEncoded.push_back(encodeRecord(entry));
    incEncoded.reserve(incArr->size());
    for (const auto &entry : *incArr) incEncoded.push_back(encodeRecord(entry));

    std::vector<std::size_t> map(incEncoded.size());
    std::vector<bool> heldUsed(heldEncoded.size(), false);
    std::vector<bool> matched(incEncoded.size(), false);
    std::size_t prefixLen = 0;
    while (prefixLen < heldEncoded.size() && prefixLen < incEncoded.size()
        && heldEncoded[prefixLen] == incEncoded[prefixLen]) {
        map[prefixLen] = prefixLen;
        heldUsed[prefixLen] = true;
        matched[prefixLen] = true;
        ++prefixLen;
    }
    bool allFound = true;
    for (std::size_t j = prefixLen; j < incEncoded.size(); ++j) {
        std::optional<std::size_t> found;
        for (std::size_t i = 0; i < heldEncoded.size(); ++i) {
            if (!heldUsed[i] && heldEncoded[i] == incEncoded[j]) {
                found = i;
                break;
            }
        }
        if (found) {
            heldUsed[*found] = true;
            map[j] = *found;
            matched[j] = true;
        } else {
            allFound = false;
        }
    }
    if (allFound) return map;

    bool unmatchedOnlyHigherMultiplicity = true;
    for (std::size_t j = 0; j < incEncoded.size(); ++j) {
        if (matched[j]) continue;
        if (std::ranges::find(heldEncoded, incEncoded[j]) == heldEncoded.end()) {
            unmatchedOnlyHigherMultiplicity = false;
            break;
        }
    }
    bool canAppend = (prefixLen == heldEncoded.size()) || unmatchedOnlyHigherMultiplicity;
    if (!canAppend) {
        const auto part = partitionActiveSectionRows(db, playlistRow, heldHeader, checkStop);
        bool wireUsesSource = false;
        for (const auto &placeRow : part.wirePlaces) {
            const auto body = decodeRecord(placeRow.body);
            if (const auto *src = member(member(body, "source"), "source");
                src && !marked(src) && !std::holds_alternative<std::monostate>(src->data)) {
                wireUsesSource = true;
                break;
            }
        }
        if (!wireUsesSource) {
            for (const auto &ctrlRow : part.wireControls) {
                if (ctrlRow.kind != Version) continue;
                const auto body = decodeRecord(ctrlRow.body);
                if (!items(member(body, "sources")).empty()) {
                    wireUsesSource = true;
                    break;
                }
            }
        }
        canAppend = !wireUsesSource;
    }
    if (!canAppend) return std::nullopt;

    Value::Array mergedSources;
    mergedSources.reserve(heldArr->size() + incArr->size());
    for (const auto &encoded : heldEncoded)
        mergedSources.push_back(decodeRecord(encoded));
    for (std::size_t j = 0; j < incEncoded.size(); ++j) {
        if (matched[j]) continue;
        map[j] = mergedSources.size();
        mergedSources.push_back(decodeRecord(incEncoded[j]));
    }
    setMember(heldHeader, "sources", Value{std::move(mergedSources)});
    return map;
}

struct CanonicalControl {
    RecordKind kind = Version;
    std::string id;
    Value body;
    Bytes encoded;
};

std::optional<std::vector<CanonicalControl>> canonicalizeControls(
    const std::vector<RetiredSourceRow> &controls,
    const std::vector<std::string> &places,
    const Value *sourcesVal)
{
    const auto *srcArr = concreteVal(sourcesVal) ? get<Value::Array>(sourcesVal) : nullptr;
    std::vector<Bytes> srcEncoded;
    std::vector<std::size_t> srcRank;
    if (srcArr) {
        srcEncoded.reserve(srcArr->size());
        srcRank.reserve(srcArr->size());
        for (std::size_t i = 0; i < srcArr->size(); ++i) {
            const auto enc = encodeRecord((*srcArr)[i]);
            std::size_t r = 0;
            for (std::size_t k = 0; k < i; ++k) {
                if (srcEncoded[k] == enc) ++r;
            }
            srcEncoded.push_back(enc);
            srcRank.push_back(r);
        }
    }

    const auto resolvePlace = [&](const Value *entry, std::string &target) -> bool {
        const auto *idx = get<std::uint64_t>(entry);
        if (!idx || *idx >= places.size()) return false;
        target = places[*idx];
        return true;
    };

    std::vector<CanonicalControl> out;
    out.reserve(controls.size());
    std::vector<std::string> previousOrder;
    std::vector<CanonicalControl> traces;
    const auto flushTraces = [&] {
        if (traces.empty()) return;
        std::ranges::sort(traces, [](const CanonicalControl &a, const CanonicalControl &b) {
            const auto oa = textMember(a.body, "occurrence");
            const auto ob = textMember(b.body, "occurrence");
            if (oa != ob) return oa < ob;
            return a.encoded < b.encoded;
        });
        for (auto &entry : traces) out.push_back(std::move(entry));
        traces.clear();
    };

    for (const auto &ctrl : controls) {
        auto body = decodeRecord(ctrl.body);
        switch (ctrl.kind) {
        case Version: {
            flushTraces();
            if (auto *obs = editMember(body, "observed")) {
                auto *arr = std::get_if<Value::Array>(&obs->data);
                if (!arr) return std::nullopt;
                Value::Array resolved;
                resolved.reserve(arr->size());
                for (const auto &entry : *arr) {
                    std::string occ;
                    if (!resolvePlace(&entry, occ)) return std::nullopt;
                    resolved.push_back(stringValue(occ));
                }
                *obs = Value{std::move(resolved)};
            }
            if (auto *srcs = editMember(body, "sources")) {
                auto *arr = std::get_if<Value::Array>(&srcs->data);
                if (!arr) return std::nullopt;
                Value::Array resolved;
                resolved.reserve(arr->size());
                for (const auto &entry : *arr) {
                    const auto *idx = get<std::uint64_t>(&entry);
                    if (!idx || !srcArr || *idx >= srcArr->size()) return std::nullopt;
                    Value::Array tagged;
                    tagged.push_back(decodeRecord(srcEncoded[*idx]));
                    tagged.push_back(Value{static_cast<std::uint64_t>(srcRank[*idx])});
                    resolved.push_back(Value{std::move(tagged)});
                }
                *srcs = Value{std::move(resolved)};
            }
            break;
        }
        case Revision: {
            flushTraces();
            std::vector<std::string> resolvedOrder;
            if (auto *ord = editMember(body, "order")) {
                auto *arr = std::get_if<Value::Array>(&ord->data);
                if (!arr) return std::nullopt;
                for (const auto &segment : *arr) {
                    if (const auto *run = get<Value::Array>(&segment)) {
                        if (run->size() != 2) return std::nullopt;
                        const auto *start = get<std::uint64_t>(&(*run)[0]);
                        const auto *length = get<std::uint64_t>(&(*run)[1]);
                        if (!start || !length || *length == 0
                            || *start > previousOrder.size() || *length > previousOrder.size() - *start)
                            return std::nullopt;
                        using Diff = std::vector<std::string>::difference_type;
                        resolvedOrder.insert(resolvedOrder.end(),
                            previousOrder.begin() + static_cast<Diff>(*start),
                            previousOrder.begin() + static_cast<Diff>(*start + *length));
                    } else {
                        std::string occ;
                        if (!resolvePlace(&segment, occ)) return std::nullopt;
                        resolvedOrder.push_back(std::move(occ));
                    }
                }
                Value::Array flat;
                flat.reserve(resolvedOrder.size());
                for (const auto &occ : resolvedOrder) flat.push_back(stringValue(occ));
                *ord = Value{std::move(flat)};
            }
            previousOrder = std::move(resolvedOrder);
            for (const auto field : {"occurrence", "below"}) {
                if (auto *entry = editMember(body, field)) {
                    std::string occ;
                    if (!resolvePlace(entry, occ)) return std::nullopt;
                    *entry = stringValue(occ);
                }
            }
            break;
        }
        case Trace: {
            auto *occField = editMember(body, "occurrence");
            std::string occ;
            if (!resolvePlace(occField, occ)) return std::nullopt;
            *occField = stringValue(occ);
            auto encoded = encodeRecord(body);
            traces.push_back({Trace, ctrl.id, std::move(body), std::move(encoded)});
            continue;
        }
        case Baseline: {
            flushTraces();
            if (auto *ord = editMember(body, "order")) {
                auto *arr = std::get_if<Value::Array>(&ord->data);
                if (!arr) return std::nullopt;
                Value::Array resolved;
                resolved.reserve(arr->size());
                for (const auto &entry : *arr) {
                    std::string occ;
                    if (!resolvePlace(&entry, occ)) return std::nullopt;
                    resolved.push_back(stringValue(occ));
                }
                *ord = Value{std::move(resolved)};
            }
            break;
        }
        case Proposal: {
            flushTraces();
            if (auto *changes = editMember(body, "changes")) {
                auto *arr = std::get_if<Value::Array>(&changes->data);
                if (!arr) return std::nullopt;
                for (auto &change : *arr) {
                    for (const auto field : {"occurrence", "below"}) {
                        if (auto *entry = editMember(change, field)) {
                            std::string occ;
                            if (!resolvePlace(entry, occ)) return std::nullopt;
                            *entry = stringValue(occ);
                        }
                    }
                }
            }
            break;
        }
        case Binding:
            flushTraces();
            break;
        default:
            flushTraces();
            break;
        }
        auto encoded = encodeRecord(body);
        out.push_back({ctrl.kind, ctrl.id, std::move(body), std::move(encoded)});
    }
    flushTraces();
    return out;
}

bool revisionsRetainedInOrder(const ResolvedControls &simplerRes,
    const std::optional<std::vector<CanonicalControl>> &simplerCanon,
    const ResolvedControls &richerRes,
    const std::optional<std::vector<CanonicalControl>> &richerCanon,
    const std::set<std::string> &richerPlaceSet)
{
    if (!simplerRes.valid || !richerRes.valid || !simplerCanon || !richerCanon) return false;
    for (const auto &occId : simplerRes.referencedOccurrences) {
        if (!richerPlaceSet.contains(occId)) return false;
    }

    std::vector<const CanonicalControl *> simplerRevs, richerRevs;
    for (const auto &entry : *simplerCanon) {
        if (entry.kind != Revision || entry.id.empty()) return false;
        simplerRevs.push_back(&entry);
    }
    if (simplerRevs.empty()) return false;
    for (const auto &entry : *richerCanon) {
        if (entry.kind == Revision) richerRevs.push_back(&entry);
    }

    const auto projectRevision = [](const Value &body, const std::vector<const CanonicalControl *> &revs,
        bool projectOpening) -> std::optional<Bytes> {
        auto copy = decodeRecord(encodeRecord(body));
        if (auto *rest = editMember(copy, "restored")) {
            const auto *idx = get<std::uint64_t>(rest);
            if (!idx || *idx >= revs.size() || revs[*idx]->id.empty()) return std::nullopt;
            *rest = stringValue(revs[*idx]->id);
        }
        if (projectOpening && textMember(copy, "cause") == "first-source-version") {
            setMember(copy, "cause", stringValue("snapshot"));
            eraseMember(copy, "version");
            eraseMember(copy, "proposal");
        }
        return encodeRecord(copy);
    };

    std::size_t richerIdx = 0;
    for (std::size_t sIdx = 0; sIdx < simplerRevs.size(); ++sIdx) {
        const auto &ctrl = *simplerRevs[sIdx];
        const auto sProj = projectRevision(ctrl.body, simplerRevs, false);
        if (!sProj) return false;
        bool matched = false;
        while (richerIdx < richerRevs.size()) {
            const std::size_t rIdx = richerIdx++;
            const auto &cand = *richerRevs[rIdx];
            if (cand.id != ctrl.id) continue;
            const bool projectOpening = (sIdx == 0 && rIdx == 0 && textMember(ctrl.body, "cause") == "snapshot");
            const auto rProj = projectRevision(cand.body, richerRevs, projectOpening);
            if (rProj && *sProj == *rProj) {
                matched = true;
                break;
            }
            return false;
        }
        if (!matched) return false;
    }
    return true;
}

bool controlsSemanticallyEquivalent(const std::optional<std::vector<CanonicalControl>> &leftCanon,
    const std::optional<std::vector<CanonicalControl>> &rightCanon)
{
    if (!leftCanon || !rightCanon || leftCanon->size() != rightCanon->size()) return false;
    for (std::size_t i = 0; i < leftCanon->size(); ++i) {
        if ((*leftCanon)[i].kind != (*rightCanon)[i].kind
            || (*leftCanon)[i].id != (*rightCanon)[i].id
            || (*leftCanon)[i].encoded != (*rightCanon)[i].encoded)
            return false;
    }
    return true;
}

using AddedAtKey = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;

std::optional<std::map<AddedAtKey, Bytes>> indexAddedAt(const Value *field)
{
    std::map<AddedAtKey, Bytes> out;
    if (!field) return out;
    const auto *arr = get<Value::Array>(field);
    if (!arr) return std::nullopt;
    for (const auto &entry : *arr) {
        const auto *ep = get<std::uint64_t>(member(entry, "episode"));
        const auto *ver = get<std::uint64_t>(member(entry, "version"));
        const auto *pos = get<std::uint64_t>(member(entry, "position"));
        if (!ep || !ver || !pos) return std::nullopt;
        const auto enc = encodeRecord(entry);
        const auto [it, inserted] = out.try_emplace(AddedAtKey{*ep, *ver, *pos}, enc);
        if (!inserted && it->second != enc) return std::nullopt;
    }
    return out;
}

enum class ControlEnrichment {
    Incompatible,
    Equivalent,
    RightEnrichesLeft,
    LeftEnrichesRight,
    Mutual,
};

ControlEnrichment compareControlEnrichment(const std::optional<std::vector<CanonicalControl>> &leftCanon,
    const std::optional<std::vector<CanonicalControl>> &rightCanon)
{
    if (!leftCanon || !rightCanon || leftCanon->size() != rightCanon->size() || leftCanon->empty())
        return ControlEnrichment::Incompatible;
    bool leftExtra = false, rightExtra = false;
    for (std::size_t i = 0; i < leftCanon->size(); ++i) {
        const auto &left = (*leftCanon)[i];
        const auto &right = (*rightCanon)[i];
        if (left.kind != right.kind || left.id != right.id) return ControlEnrichment::Incompatible;
        if (left.encoded == right.encoded) continue;
        const auto *leftMap = get<Value::Map>(&left.body);
        const auto *rightMap = get<Value::Map>(&right.body);
        if (!leftMap || !rightMap) return ControlEnrichment::Incompatible;
        std::set<std::string_view> keys;
        for (const auto &[rawKey, _] : *leftMap) keys.insert(asText(rawKey));
        for (const auto &[rawKey, _] : *rightMap) keys.insert(asText(rawKey));
        for (const auto key : keys) {
            if (left.kind == Trace && key == "added_at") {
                const auto leftAdded = indexAddedAt(member(left.body, "added_at"));
                const auto rightAdded = indexAddedAt(member(right.body, "added_at"));
                if (!leftAdded || !rightAdded) return ControlEnrichment::Incompatible;
                for (const auto &[coord, enc] : *leftAdded) {
                    const auto it = rightAdded->find(coord);
                    if (it == rightAdded->end()) leftExtra = true;
                    else if (it->second != enc) return ControlEnrichment::Incompatible;
                }
                for (const auto &[coord, enc] : *rightAdded) {
                    (void)enc;
                    if (!leftAdded->contains(coord)) rightExtra = true;
                }
                continue;
            }
            const bool allowedExt = (left.kind == Trace || left.kind == Baseline || left.kind == Binding)
                && key == "extensions";
            const auto *lv = member(left.body, key);
            const auto *rv = member(right.body, key);
            if (allowedExt) {
                if (lv && rv) {
                    if (encodeRecord(*lv) != encodeRecord(*rv)) return ControlEnrichment::Incompatible;
                } else if (lv) {
                    leftExtra = true;
                } else if (rv) {
                    rightExtra = true;
                }
                continue;
            }
            if (!lv || !rv || encodeRecord(*lv) != encodeRecord(*rv))
                return ControlEnrichment::Incompatible;
        }
    }
    if (!leftExtra && !rightExtra) return ControlEnrichment::Equivalent;
    if (!leftExtra) return ControlEnrichment::RightEnrichesLeft;
    if (!rightExtra) return ControlEnrichment::LeftEnrichesRight;
    return ControlEnrichment::Mutual;
}

void upsertMergedOccurrence(const Database &db, RowId playlistRow, std::string_view playlistId,
    std::string_view occId, const Value &body)
{
    const auto occRid = identity(db, occId);
    Query owner(db, "SELECT playlist_rid FROM occurrence WHERE occurrence_rid=?1", occRid);
    if (owner.next() && owner.integer(0) != playlistRow)
        fail(CoreErrorCode::WrongOwner, "Prior playlist occurrence belongs to another playlist");
    Query ownerMap(db, "SELECT owner FROM ops_portable_occurrence_owner WHERE id=?1", occId);
    if (ownerMap.next() && ownerMap.text(0) != playlistId)
        fail(CoreErrorCode::WrongOwner, "Prior playlist occurrence belongs to another playlist");
    write(db, "INSERT OR IGNORE INTO ops_portable_occurrence_owner VALUES(?1,?2)", occId, playlistId);
    const auto refRid = [&](std::string_view field) -> std::optional<RowId> {
        const auto id = textMember(body, field);
        return id.empty() ? std::nullopt : std::optional(identity(db, id));
    };
    const auto encoded = encodeRecord(body);
    write(db, R"(INSERT INTO occurrence VALUES(?1,?2,0,NULL,?3,?4,?5,?6)
        ON CONFLICT(occurrence_rid) DO UPDATE SET recording_rid=excluded.recording_rid,
        bound_to_rid=excluded.bound_to_rid,status=excluded.status,body=excluded.body)",
        occRid, playlistRow, refRid("recording"), refRid("bound_to"), textMember(body, "status"), ByteView(encoded));
}

bool tryReconcileEqualPlaylistHistory(const Database &db, RowId existingRow, std::string_view playlistId,
    bool retired, const Value &existingHeader, const std::vector<RetiredSourceRow> &existingPlaces,
    const std::vector<RetiredSourceRow> &existingControls, const Value &priorHeader,
    const std::vector<RetiredSourceRow> &priorPlaces, const std::vector<RetiredSourceRow> &priorControls,
    const std::function<void()> &checkStop, const std::function<bool(std::string_view)> &isTargetHeld)
{
    std::vector<std::string> existingPlaceIds, priorPlaceIds;
    std::set<std::string> existingPlaceSet, priorPlaceSet;
    existingPlaceIds.reserve(existingPlaces.size());
    for (const auto &entry : existingPlaces) {
        existingPlaceIds.push_back(entry.id);
        existingPlaceSet.insert(entry.id);
    }
    priorPlaceIds.reserve(priorPlaces.size());
    for (const auto &entry : priorPlaces) {
        priorPlaceIds.push_back(entry.id);
        priorPlaceSet.insert(entry.id);
    }

    const auto existingRes = resolveControlTargets(existingControls, existingPlaceIds);
    const auto priorRes = resolveControlTargets(priorControls, priorPlaceIds);
    const auto existingCanon = canonicalizeControls(existingControls, existingPlaceIds, member(existingHeader, "sources"));
    const auto priorCanon = canonicalizeControls(priorControls, priorPlaceIds, member(priorHeader, "sources"));
    const int existingDepth = retired ? 0 : historyDepthOf(existingHeader);
    const int priorDepth = retired ? 0 : historyDepthOf(priorHeader);
    const bool sameDepth = retired || existingDepth == priorDepth;
    const auto enrichment = sameDepth
        ? compareControlEnrichment(existingCanon, priorCanon)
        : ControlEnrichment::Incompatible;
    const bool controlsEquivalent = enrichment == ControlEnrichment::Equivalent
        || (sameDepth && controlsSemanticallyEquivalent(existingCanon, priorCanon));
    const bool priorEnrichesExisting = enrichment == ControlEnrichment::RightEnrichesLeft;
    const bool existingEnrichesPrior = enrichment == ControlEnrichment::LeftEnrichesRight;
    const bool mutualEnrichment = enrichment == ControlEnrichment::Mutual;

    const auto preserveFormersOnly = [&] {
        std::vector<RetiredSourceRow> extraFormers;
        for (const auto &entry : priorPlaces) {
            if (entry.kind == Former) extraFormers.push_back(entry);
        }
        if (extraFormers.empty()) return;
        Query headerRow(db, "SELECT header FROM playlist WHERE playlist_rid=?1", existingRow);
        if (!headerRow.next())
            fail(CoreErrorCode::Storage, "Restored playlist header is missing");
        auto heldHdr = decodeRecord(headerRow.bytes(0));
        mergeRetiredHistoricalContext(db, existingRow, playlistId, heldHdr,
            member(priorHeader, "sources"), extraFormers, {}, false, checkStop);
        validatePlaylistCoordinates(db, existingRow, heldHdr, checkStop);
    };

    if (!existingControls.empty()) {
        if (controlsEquivalent || existingEnrichesPrior) {
            preserveFormersOnly();
            return true;
        }
        if (mutualEnrichment && priorCanon) {
            db.exec("SAVEPOINT reconcile_prior_history");
            try {
                std::map<std::string, const CanonicalControl *> priorTraces;
                std::vector<const CanonicalControl *> priorBaselines, priorBindings;
                for (const auto &ctrl : *priorCanon) {
                    if (ctrl.kind == Trace) {
                        const auto occId = std::string(textMember(ctrl.body, "occurrence"));
                        if (occId.empty() || !priorTraces.emplace(occId, &ctrl).second)
                            fail(CoreErrorCode::RecoveryRequired, "Duplicate trace occurrence");
                    } else if (ctrl.kind == Baseline) {
                        priorBaselines.push_back(&ctrl);
                    } else if (ctrl.kind == Binding) {
                        priorBindings.push_back(&ctrl);
                    }
                }
                std::size_t baselineIdx = 0, bindingIdx = 0;
                std::vector<RetiredSourceRow> merged;
                merged.reserve(existingControls.size());
                for (const auto &ctrl : existingControls) {
                    checkStop();
                    auto body = decodeRecord(ctrl.body);
                    if (ctrl.kind == Trace) {
                        const auto *occIdx = get<std::uint64_t>(member(body, "occurrence"));
                        if (!occIdx || *occIdx >= existingPlaceIds.size())
                            fail(CoreErrorCode::RecoveryRequired, "Trace occurrence index out of range");
                        const auto it = priorTraces.find(existingPlaceIds[*occIdx]);
                        if (it == priorTraces.end())
                            fail(CoreErrorCode::RecoveryRequired, "Matching trace is missing");
                        const auto &priorTrace = it->second->body;
                        const auto existingAdded = indexAddedAt(member(body, "added_at"));
                        const auto priorAdded = indexAddedAt(member(priorTrace, "added_at"));
                        if (!existingAdded || !priorAdded)
                            fail(CoreErrorCode::RecoveryRequired, "Invalid trace added_at entries");
                        std::map<AddedAtKey, Bytes> combined = *existingAdded;
                        for (const auto &[coord, enc] : *priorAdded)
                            combined.try_emplace(coord, enc);
                        if (!combined.empty()) {
                            Value::Array arr;
                            arr.reserve(combined.size());
                            for (const auto &[coord, enc] : combined) {
                                (void)coord;
                                arr.push_back(decodeRecord(enc));
                            }
                            setMember(body, "added_at", Value{std::move(arr)});
                        }
                        if (!member(body, "extensions")) {
                            if (const auto *ext = member(priorTrace, "extensions"))
                                setMember(body, "extensions", decodeRecord(encodeRecord(*ext)));
                        }
                    } else if (ctrl.kind == Baseline) {
                        if (baselineIdx >= priorBaselines.size())
                            fail(CoreErrorCode::RecoveryRequired, "Matching baseline is missing");
                        const auto &priorBase = priorBaselines[baselineIdx++]->body;
                        if (!member(body, "extensions")) {
                            if (const auto *ext = member(priorBase, "extensions"))
                                setMember(body, "extensions", decodeRecord(encodeRecord(*ext)));
                        }
                    } else if (ctrl.kind == Binding) {
                        if (bindingIdx >= priorBindings.size())
                            fail(CoreErrorCode::RecoveryRequired, "Matching binding is missing");
                        const auto &priorBind = priorBindings[bindingIdx++]->body;
                        if (!member(body, "extensions")) {
                            if (const auto *ext = member(priorBind, "extensions"))
                                setMember(body, "extensions", decodeRecord(encodeRecord(*ext)));
                        }
                    }
                    merged.push_back({ctrl.kind, ctrl.id, encodeRecord(body)});
                }
                write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", existingRow);
                RowId seq = 0;
                for (const auto &ctrl : merged) {
                    write(db, "INSERT INTO playlist_history VALUES(?1,?2,?3,?4,?5)", existingRow, seq++,
                        recordName(ctrl.kind),
                        ctrl.id.empty() ? std::nullopt : std::optional<std::string_view>(ctrl.id),
                        ByteView(ctrl.body));
                }
                preserveFormersOnly();
                Query hdrRow(db, "SELECT header FROM playlist WHERE playlist_rid=?1", existingRow);
                if (!hdrRow.next())
                    fail(CoreErrorCode::Storage, "Restored playlist header is missing");
                const auto heldHdr = decodeRecord(hdrRow.bytes(0));
                validatePlaylistCoordinates(db, existingRow, heldHdr, checkStop);
                if (retired) {
                    std::vector<HistoricalSectionRow> finalRows;
                    Query places(db, R"(SELECT o.current,o.place,o.body FROM occurrence o
                        JOIN identity i ON i.rid=o.occurrence_rid WHERE o.playlist_rid=?1
                        ORDER BY o.current DESC,o.place,i.public_id)", existingRow);
                    while (places.next()) {
                        checkStop();
                        const auto raw = places.bytes(2);
                        finalRows.push_back({
                            places.integer(0) != 0 ? Occurrence : Former,
                            places.null(1) ? RowId(-1) : places.integer(1),
                            {raw.begin(), raw.end()},
                        });
                    }
                    Query ctrls(db, "SELECT seq,kind,body FROM playlist_history WHERE playlist_rid=?1 ORDER BY seq",
                        existingRow);
                    while (ctrls.next()) {
                        checkStop();
                        const auto raw = ctrls.bytes(2);
                        finalRows.push_back({recordKind(ctrls.text(1)), ctrls.integer(0), {raw.begin(), raw.end()}});
                    }
                    validateArchivedSectionRows(heldHdr, true, finalRows, checkStop,
                        CoreErrorCode::RecoveryRequired, isTargetHeld);
                } else {
                    const auto part = partitionActiveSectionRows(db, existingRow, heldHdr, checkStop);
                    auto secHdr = portableBundleSection(decodeRecord(encodeRecord(heldHdr)), false);
                    std::vector<HistoricalSectionRow> wireRows;
                    wireRows.reserve(1 + part.wirePlaces.size() + part.wireControls.size());
                    wireRows.push_back({Section, 0, encodeRecord(secHdr)});
                    RowId wireSeq = 1;
                    for (const auto &placeRow : part.wirePlaces)
                        wireRows.push_back({placeRow.kind, wireSeq++, placeRow.body});
                    for (const auto &ctrlRow : part.wireControls)
                        wireRows.push_back({ctrlRow.kind, wireSeq++, ctrlRow.body});
                    validateHistoricalSection(Carrier::Mlb, playlistId, wireRows, checkStop,
                        CoreErrorCode::RecoveryRequired, isTargetHeld);
                }
                db.exec("RELEASE SAVEPOINT reconcile_prior_history");
                return true;
            } catch (const Failure &failure) {
                if (failure.error.code == CoreErrorCode::Cancelled || failure.error.code == CoreErrorCode::WrongOwner)
                    throw;
                db.exec("ROLLBACK TO SAVEPOINT reconcile_prior_history; RELEASE SAVEPOINT reconcile_prior_history");
                return false;
            } catch (const CodecError &) {
                db.exec("ROLLBACK TO SAVEPOINT reconcile_prior_history; RELEASE SAVEPOINT reconcile_prior_history");
                return false;
            }
        }
        const bool existingStrictlyRicher = (!retired
                && ((existingDepth > priorDepth && priorDepth == 1)
                    || (existingDepth == 1 && priorDepth == 1 && existingControls.size() > priorControls.size())))
            || (retired && std::ranges::all_of(priorControls, [](const auto &c) { return c.kind == Revision; })
                && (std::ranges::any_of(existingControls, [](const auto &c) { return c.kind != Revision; })
                    || existingControls.size() > priorControls.size()));
        if (existingStrictlyRicher
            && revisionsRetainedInOrder(priorRes, priorCanon, existingRes, existingCanon, existingPlaceSet)) {
            preserveFormersOnly();
            return true;
        }
    }

    if (retired) {
        const bool canUpgradeRetired = existingControls.empty() || priorEnrichesExisting
            || (std::ranges::all_of(existingControls, [](const auto &c) { return c.kind == Revision; })
                && revisionsRetainedInOrder(existingRes, existingCanon, priorRes, priorCanon, priorPlaceSet));
        if (!canUpgradeRetired) return false;
        db.exec("SAVEPOINT reconcile_prior_history");
        try {
            if (priorEnrichesExisting && !existingControls.empty())
                write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", existingRow);
            auto candidateHeader = decodeRecord(encodeRecord(existingHeader));
            mergeRetiredHistoricalContext(db, existingRow, playlistId, candidateHeader,
                member(priorHeader, "sources"), priorPlaces, priorControls, true, checkStop);
            validatePlaylistCoordinates(db, existingRow, candidateHeader, checkStop);
            std::vector<HistoricalSectionRow> finalRows;
            Query places(db, R"(SELECT o.current,o.place,o.body FROM occurrence o
                JOIN identity i ON i.rid=o.occurrence_rid WHERE o.playlist_rid=?1
                ORDER BY o.current DESC,o.place,i.public_id)", existingRow);
            while (places.next()) {
                checkStop();
                const auto raw = places.bytes(2);
                finalRows.push_back({
                    places.integer(0) != 0 ? Occurrence : Former,
                    places.null(1) ? RowId(-1) : places.integer(1),
                    {raw.begin(), raw.end()},
                });
            }
            Query controls(db, "SELECT seq,kind,body FROM playlist_history WHERE playlist_rid=?1 ORDER BY seq",
                existingRow);
            while (controls.next()) {
                checkStop();
                const auto raw = controls.bytes(2);
                finalRows.push_back({recordKind(controls.text(1)), controls.integer(0), {raw.begin(), raw.end()}});
            }
            validateArchivedSectionRows(candidateHeader, true, finalRows, checkStop,
                CoreErrorCode::RecoveryRequired, isTargetHeld);
            db.exec("RELEASE SAVEPOINT reconcile_prior_history");
            return true;
        } catch (const Failure &failure) {
            if (failure.error.code == CoreErrorCode::Cancelled || failure.error.code == CoreErrorCode::WrongOwner)
                throw;
            db.exec("ROLLBACK TO SAVEPOINT reconcile_prior_history; RELEASE SAVEPOINT reconcile_prior_history");
            return false;
        } catch (const CodecError &) {
            db.exec("ROLLBACK TO SAVEPOINT reconcile_prior_history; RELEASE SAVEPOINT reconcile_prior_history");
            return false;
        }
    }

    if (priorDepth <= 0 || !priorRes.valid) return false;
    const bool canUpgradeActive = (existingDepth == 0 && existingControls.empty())
        || priorEnrichesExisting
        || (existingDepth == 1 && (priorDepth == 2 || priorDepth == 1)
            && revisionsRetainedInOrder(existingRes, existingCanon, priorRes, priorCanon, priorPlaceSet));
    if (!canUpgradeActive) return false;

    const auto *existingOrdering = member(existingHeader, "ordering");
    if (concreteVal(existingOrdering) && !sameEncodedValue(existingOrdering, member(priorHeader, "ordering")))
        return false;

    auto candidateHeader = decodeRecord(encodeRecord(existingHeader));
    const auto sourceMap = computeReconcileSourceMap(db, existingRow, candidateHeader,
        member(priorHeader, "sources"), checkStop);
    if (!sourceMap) return false;

    db.exec("SAVEPOINT reconcile_prior_history");
    try {
        const auto ignoredConflict = [](std::string_view, const Value &) {};
        auto priorHdrCopy = decodeRecord(encodeRecord(priorHeader));
        (void)joinEntityFields(candidateHeader, priorHdrCopy, ignoredConflict,
            "format|version|draft|playlist|kind|revision|base_revision|profile|projection|history|sources|partial|losses|origin|requires");
        for (const auto field : {"history", "partial", "losses"}) {
            if (auto *value = editMember(priorHdrCopy, field))
                setMember(candidateHeader, field, std::move(*value));
            else
                eraseMember(candidateHeader, field);
        }
        setMember(candidateHeader, "profile", stringValue("private"));
        eraseMember(candidateHeader, "projection");
        checkRecordShape(Header, candidateHeader, Carrier::Mzt, ValueProfile::Muzaiten);

        for (const auto &place : priorPlaces) {
            checkStop();
            auto observation = decodeRecord(place.body);
            remapOccurrenceSource(observation, *sourceMap);
            if (place.kind == Occurrence) {
                Query curRow(db, R"(SELECT o.body FROM identity i JOIN occurrence o ON o.occurrence_rid=i.rid
                    WHERE i.public_id=?1 AND o.playlist_rid=?2 AND o.current=1)", place.id, existingRow);
                if (!curRow.next())
                    fail(CoreErrorCode::Storage, "Selected playlist occurrence is missing");
                auto heldBody = decodeRecord(curRow.bytes(0));
                if (joinEntityFields(heldBody, observation, ignoredConflict, "recording|status|display")) {
                    checkRecordShape(Occurrence, heldBody, Carrier::Mzt, ValueProfile::Muzaiten);
                    upsertMergedOccurrence(db, existingRow, playlistId, place.id, heldBody);
                }
            } else {
                checkRecordShape(Former, observation, Carrier::Mzt, ValueProfile::Muzaiten);
                if (!existingPlaceSet.contains(place.id)) {
                    upsertMergedOccurrence(db, existingRow, playlistId, place.id, observation);
                } else {
                    Query formerRow(db, R"(SELECT o.body FROM identity i JOIN occurrence o ON o.occurrence_rid=i.rid
                        WHERE i.public_id=?1 AND o.playlist_rid=?2 AND o.current=0)", place.id, existingRow);
                    if (formerRow.next()) {
                        auto heldBody = decodeRecord(formerRow.bytes(0));
                        if (joinEntityFields(heldBody, observation, ignoredConflict, "recording|status|display")) {
                            checkRecordShape(Former, heldBody, Carrier::Mzt, ValueProfile::Muzaiten);
                            upsertMergedOccurrence(db, existingRow, playlistId, place.id, heldBody);
                        }
                    }
                }
            }
        }

        std::map<std::string, std::size_t> finalIndex;
        {
            Query ordered(db, R"(SELECT i.public_id FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid
                WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,i.public_id)", existingRow);
            std::size_t idx = 0;
            while (ordered.next()) {
                checkStop();
                finalIndex.emplace(std::string(ordered.text(0)), idx++);
            }
        }
        std::vector<std::size_t> positions;
        positions.reserve(priorPlaces.size());
        for (const auto &entry : priorPlaces) {
            const auto found = finalIndex.find(entry.id);
            if (found == finalIndex.end())
                fail(CoreErrorCode::Storage, "Reconciled playlist occurrence is missing");
            positions.push_back(found->second);
        }

        write(db, "DELETE FROM playlist_history WHERE playlist_rid=?1", existingRow);
        RowId seq = 0;
        std::vector<std::pair<std::uint64_t, Bytes>> remappedTraces;
        const auto flushTraces = [&] {
            if (remappedTraces.empty()) return;
            std::ranges::sort(remappedTraces, {}, &std::pair<std::uint64_t, Bytes>::first);
            for (const auto &[occIdx, raw] : remappedTraces) {
                (void)occIdx;
                write(db, "INSERT INTO playlist_history VALUES(?1,?2,'trace',NULL,?3)",
                    existingRow, seq++, ByteView(raw));
            }
            remappedTraces.clear();
        };
        for (const auto &ctrl : priorControls) {
            checkStop();
            auto body = decodeRecord(ctrl.body);
            remapPlaylistHistoryPlaces(ctrl.kind, body, positions);
            remapPlaylistHistorySources(ctrl.kind, body, *sourceMap);
            if (!ctrl.id.empty()) (void)identity(db, ctrl.id);
            auto encoded = encodeRecord(body);
            if (ctrl.kind == Trace) {
                const auto *occIdx = get<std::uint64_t>(member(body, "occurrence"));
                if (!occIdx) fail(CoreErrorCode::Storage, "Invalid reconciled trace occurrence index");
                remappedTraces.emplace_back(*occIdx, std::move(encoded));
            } else {
                flushTraces();
                write(db, "INSERT INTO playlist_history VALUES(?1,?2,?3,?4,?5)", existingRow, seq++,
                    recordName(ctrl.kind),
                    ctrl.id.empty() ? std::nullopt : std::optional<std::string_view>(ctrl.id),
                    ByteView(encoded));
            }
        }
        flushTraces();

        const auto timestamp = get<std::uint64_t>(member(candidateHeader, "updated_at"));
        const auto time = timestamp && *timestamp <= INT64_MAX ? static_cast<RowId>(*timestamp) : 0;
        write(db, "UPDATE playlist SET header=?2,updated_at=?3 WHERE playlist_rid=?1",
            existingRow, encodeRecord(candidateHeader), time);

        validatePlaylistCoordinates(db, existingRow, candidateHeader, checkStop);
        const auto part = partitionActiveSectionRows(db, existingRow, candidateHeader, checkStop);
        auto secHdr = portableBundleSection(decodeRecord(encodeRecord(candidateHeader)), false);
        std::vector<HistoricalSectionRow> wireRows;
        wireRows.reserve(1 + part.wirePlaces.size() + part.wireControls.size());
        wireRows.push_back({Section, 0, encodeRecord(secHdr)});
        RowId wireSeq = 1;
        for (const auto &placeRow : part.wirePlaces)
            wireRows.push_back({placeRow.kind, wireSeq++, placeRow.body});
        for (const auto &ctrlRow : part.wireControls)
            wireRows.push_back({ctrlRow.kind, wireSeq++, ctrlRow.body});
        validateHistoricalSection(Carrier::Mlb, playlistId, wireRows, checkStop,
            CoreErrorCode::RecoveryRequired, isTargetHeld);

        db.exec("RELEASE SAVEPOINT reconcile_prior_history");
        return true;
    } catch (const Failure &failure) {
        if (failure.error.code == CoreErrorCode::Cancelled || failure.error.code == CoreErrorCode::WrongOwner)
            throw;
        db.exec("ROLLBACK TO SAVEPOINT reconcile_prior_history; RELEASE SAVEPOINT reconcile_prior_history");
        return false;
    } catch (const CodecError &) {
        db.exec("ROLLBACK TO SAVEPOINT reconcile_prior_history; RELEASE SAVEPOINT reconcile_prior_history");
        return false;
    }
}

void storePortableProposal(const Database &db, RowId existingRow, std::string_view playlistId,
    std::string_view kind, const Value &proposalHeader, bool retired,
    const std::vector<HistoricalSectionRow> &proposalRows,
    const std::function<void()> &checkStop, const std::function<bool(std::string_view)> &isTargetHeld)
{
    const auto proposalHeaderBytes = encodeRecord(proposalHeader);
    Sha256 hash;
    hash.add(proposalHeaderBytes);
    for (const auto &entry : proposalRows) {
        checkStop();
        if (entry.kind == Occurrence || entry.kind == Former) {
            const auto rowBody = decodeRecord(entry.body);
            const auto occId = std::string(textMember(rowBody, "id"));
            if (!occId.empty()) {
                write(db, "INSERT OR IGNORE INTO ops_portable_occurrence_owner VALUES(?1,?2)", occId, playlistId);
                Query ownerCheck(db, "SELECT owner FROM ops_portable_occurrence_owner WHERE id=?1", occId);
                if (!ownerCheck.next() || ownerCheck.text(0) != playlistId)
                    fail(CoreErrorCode::WrongOwner, "Prior proposal occurrence belongs to another playlist");
            }
        }
        hash.add(entry.body);
    }
    validatePortableProposal(Carrier::Mlb, playlistId, kind, proposalHeader, retired,
        proposalRows, checkStop, CoreErrorCode::RecoveryRequired, isTargetHeld);

    const auto proposalDigest = hash.finish();
    const RowId retiredFlag = retired ? 1 : 0;
    write(db, "INSERT OR IGNORE INTO ops_portable_proposal VALUES(?1,?2,?3,?4)",
        existingRow, ByteView(proposalDigest), ByteView(proposalHeaderBytes), retiredFlag);
    write(db, "INSERT OR IGNORE INTO ops_portable_proposal_carrier VALUES(?1,?2,?3)",
        existingRow, ByteView(proposalDigest), RowId(Carrier::Mlb));
    Query checkProp(db, R"(SELECT header,retired,carrier FROM ops_portable_proposal
        JOIN ops_portable_proposal_carrier USING(playlist_rid,digest)
        WHERE playlist_rid=?1 AND digest=?2)", existingRow, ByteView(proposalDigest));
    if (!checkProp.next() || !std::ranges::equal(checkProp.bytes(0), ByteView(proposalHeaderBytes))
        || checkProp.integer(1) != retiredFlag || checkProp.integer(2) != RowId(Carrier::Mlb))
        fail(CoreErrorCode::WrongOwner, "Prior order proposal conflicts with restored proposal header");
    for (const auto &entry : proposalRows) {
        write(db, "INSERT OR IGNORE INTO ops_portable_proposal_record VALUES(?1,?2,?3,?4,?5)",
            existingRow, ByteView(proposalDigest), entry.seq, recordName(entry.kind), ByteView(entry.body));
        Query checkRec(db, R"(SELECT kind,body FROM ops_portable_proposal_record
            WHERE playlist_rid=?1 AND digest=?2 AND seq=?3)", existingRow, ByteView(proposalDigest), entry.seq);
        if (!checkRec.next() || checkRec.text(0) != recordName(entry.kind)
            || !std::ranges::equal(checkRec.bytes(1), ByteView(entry.body)))
            fail(CoreErrorCode::WrongOwner, "Prior order proposal conflicts with restored proposal row");
    }
}

void preserveRetiredPriorControlsAsProposal(const Database &db, RowId existingRow, std::string_view playlistId,
    std::string_view kind, const Value &priorHeader, const std::vector<RetiredSourceRow> &priorPlaces,
    const std::vector<RetiredSourceRow> &priorControls,
    const std::function<void()> &checkStop, const std::function<bool(std::string_view)> &isTargetHeld)
{
    if (priorControls.empty()) return;

    std::vector<std::string> priorPlaceIds;
    std::map<std::string, Bytes> priorPlaceBodies;
    priorPlaceIds.reserve(priorPlaces.size());
    for (const auto &entry : priorPlaces) {
        priorPlaceIds.push_back(entry.id);
        priorPlaceBodies.emplace(entry.id, entry.body);
    }

    struct BuiltProposal {
        Value header;
        std::vector<HistoricalSectionRow> rows;
    };

    const auto tryBuild = [&](const std::vector<RetiredSourceRow> &controls, bool fullMode)
        -> std::optional<BuiltProposal> {
        const auto res = resolveControlTargets(controls, priorPlaceIds);
        if (!res.valid) return std::nullopt;

        std::string lastRevId;
        std::string lastOrdering;
        for (const auto &ctrl : controls) {
            if (ctrl.kind != Revision) continue;
            if (ctrl.id.empty()) return std::nullopt;
            lastRevId = ctrl.id;
            const auto body = decodeRecord(ctrl.body);
            if (textMember(body, "cause") == "ordering") {
                if (const auto ord = textMember(body, "ordering"); !ord.empty())
                    lastOrdering = std::string(ord);
            }
        }
        if (lastRevId.empty()) return std::nullopt;
        const auto revIt = res.revisionTargets.find(lastRevId);
        if (revIt == res.revisionTargets.end()) return std::nullopt;

        std::vector<RetiredSourceRow> normPlaces;
        std::set<std::string> currentSet;
        for (const auto &occId : revIt->second.order) {
            const auto bodyIt = priorPlaceBodies.find(occId);
            if (bodyIt == priorPlaceBodies.end()) return std::nullopt;
            normPlaces.push_back({Occurrence, occId, bodyIt->second});
            currentSet.insert(occId);
        }
        for (const auto &occId : res.referencedOccurrences) {
            if (currentSet.contains(occId)) continue;
            const auto bodyIt = priorPlaceBodies.find(occId);
            if (bodyIt == priorPlaceBodies.end()) return std::nullopt;
            normPlaces.push_back({Former, occId, bodyIt->second});
        }

        std::map<std::string, std::size_t> normIndex;
        for (std::size_t i = 0; i < normPlaces.size(); ++i)
            normIndex.emplace(normPlaces[i].id, i);

        std::vector<std::size_t> priorToNorm(priorPlaces.size(), std::size_t(-1));
        for (std::size_t i = 0; i < priorPlaces.size(); ++i) {
            if (const auto it = normIndex.find(priorPlaces[i].id); it != normIndex.end())
                priorToNorm[i] = it->second;
        }

        std::vector<HistoricalSectionRow> rows;
        rows.reserve(normPlaces.size() + controls.size());
        RowId seq = 0;
        for (const auto &place : normPlaces)
            rows.push_back({place.kind, seq++, place.body});

        std::vector<std::pair<std::uint64_t, Bytes>> remappedTraces;
        const auto flushTraces = [&] {
            if (remappedTraces.empty()) return;
            std::ranges::sort(remappedTraces, {}, &std::pair<std::uint64_t, Bytes>::first);
            for (auto &[occIdx, raw] : remappedTraces) {
                (void)occIdx;
                rows.push_back({Trace, seq++, std::move(raw)});
            }
            remappedTraces.clear();
        };

        try {
            for (const auto &ctrl : controls) {
                checkStop();
                auto body = decodeRecord(ctrl.body);
                remapPlaylistHistoryPlaces(ctrl.kind, body, priorToNorm);
                auto encoded = encodeRecord(body);
                if (ctrl.kind == Trace) {
                    const auto *occIdx = get<std::uint64_t>(member(body, "occurrence"));
                    if (!occIdx) return std::nullopt;
                    remappedTraces.emplace_back(*occIdx, std::move(encoded));
                } else {
                    flushTraces();
                    rows.push_back({ctrl.kind, seq++, std::move(encoded)});
                }
            }
            flushTraces();

            auto normHeader = decodeRecord(encodeRecord(priorHeader));
            eraseMember(normHeader, "retired");
            eraseMember(normHeader, "base_revision");
            setMember(normHeader, "revision", stringValue(lastRevId));
            setMember(normHeader, "history", stringValue(fullMode ? "full" : "orders"));
            setMember(normHeader, "profile", stringValue("private"));
            eraseMember(normHeader, "projection");
            if (!lastOrdering.empty())
                setMember(normHeader, "ordering", stringValue(lastOrdering));

            validatePortableProposal(Carrier::Mlb, playlistId, kind, normHeader, false,
                rows, checkStop, CoreErrorCode::RecoveryRequired, isTargetHeld);
            return BuiltProposal{std::move(normHeader), std::move(rows)};
        } catch (const Failure &failure) {
            if (failure.error.code == CoreErrorCode::Cancelled) throw;
            return std::nullopt;
        } catch (const CodecError &) {
            return std::nullopt;
        }
    };

    const bool hasFull = std::ranges::any_of(priorControls, [](const auto &c) { return c.kind != Revision; });
    if (auto built = tryBuild(priorControls, hasFull)) {
        storePortableProposal(db, existingRow, playlistId, kind, built->header, false, built->rows,
            checkStop, isTargetHeld);
        return;
    }

    if (hasFull) {
        std::vector<std::size_t> revPositions;
        for (std::size_t i = 0; i < priorControls.size(); ++i) {
            if (priorControls[i].kind == Revision) revPositions.push_back(i);
        }
        bool storedFull = false;
        for (std::size_t keepRevs = revPositions.size(); keepRevs-- > 1;) {
            std::vector<RetiredSourceRow> prefixControls;
            prefixControls.reserve(priorControls.size());
            std::size_t seenRevs = 0;
            for (const auto &ctrl : priorControls) {
                if (ctrl.kind == Revision) {
                    if (seenRevs >= keepRevs) continue;
                    ++seenRevs;
                }
                prefixControls.push_back(ctrl);
            }
            if (auto built = tryBuild(prefixControls, true)) {
                storePortableProposal(db, existingRow, playlistId, kind, built->header, false, built->rows,
                    checkStop, isTargetHeld);
                storedFull = true;
                break;
            }
        }
        std::vector<RetiredSourceRow> ordersOnly;
        for (const auto &ctrl : priorControls) {
            if (ctrl.kind != Revision) continue;
            auto body = decodeRecord(ctrl.body);
            if (ordersOnly.empty() && textMember(body, "cause") == "first-source-version") {
                setMember(body, "cause", stringValue("snapshot"));
                eraseMember(body, "version");
            }
            ordersOnly.push_back({Revision, ctrl.id, encodeRecord(body)});
        }
        bool storedOrders = false;
        if (!ordersOnly.empty()) {
            if (auto built = tryBuild(ordersOnly, false)) {
                storePortableProposal(db, existingRow, playlistId, kind, built->header, false, built->rows,
                    checkStop, isTargetHeld);
                storedOrders = true;
            }
        }
        if (storedFull || storedOrders) return;
    }

    fail(CoreErrorCode::RecoveryRequired, "Prior retired playlist history controls could not be preserved");
}

void mergePriorPlaylistsAndQueues(const Database &db, const Database &priorCore,
    const std::set<std::string> &listenReferencedOccurrences, const PortableStop &stop)
{
    if (hasTable(priorCore, "ops_portable_meaning")) {
        Query meanings(priorCore, "SELECT id,digest FROM ops_portable_meaning ORDER BY id");
        while (meanings.next()) {
            checkCancelled(stop);
            Query held(db, "SELECT digest FROM ops_portable_meaning WHERE id=?1", meanings.text(0));
            if (held.next()) {
                if (!std::ranges::equal(held.bytes(0), meanings.bytes(1)))
                    fail(CoreErrorCode::Rejected, "HISTORY-IDENTITY");
            } else {
                write(db, "INSERT INTO ops_portable_meaning VALUES(?1,?2)", meanings.text(0), meanings.bytes(1));
            }
        }
    }
    if (hasTable(priorCore, "ops_portable_occurrence_owner")) {
        Query owners(priorCore, "SELECT id,owner FROM ops_portable_occurrence_owner ORDER BY id");
        while (owners.next()) {
            checkCancelled(stop);
            Query held(db, "SELECT owner FROM ops_portable_occurrence_owner WHERE id=?1", owners.text(0));
            if (held.next()) {
                if (held.text(0) != owners.text(1))
                    fail(CoreErrorCode::WrongOwner, "Prior occurrence belongs to another playlist");
            } else {
                write(db, "INSERT INTO ops_portable_occurrence_owner VALUES(?1,?2)", owners.text(0), owners.text(1));
            }
        }
    }
    if (!hasTable(priorCore, "playlist")) return;

    const bool hasQueues = hasTable(priorCore, "ops_queue_doc");
    const bool hasQueueHints = hasTable(priorCore, "ops_queue_occurrence_hint");
    const bool hasOrder = hasTable(priorCore, "ops_portable_order");
    Query playlists(priorCore, R"(SELECT p.playlist_rid,i.public_id,p.kind,p.retired,p.current_revision,p.updated_at,p.header
        FROM playlist p JOIN identity i ON i.rid=p.playlist_rid ORDER BY p.playlist_rid)");
    while (playlists.next()) {
        checkCancelled(stop);
        const auto priorRow = playlists.integer(0);
        const auto playlistId = std::string(playlists.text(1));
        const auto kind = std::string(playlists.text(2));
        const auto retired = playlists.integer(3);
        const auto revision = std::string(playlists.text(4));
        const auto updatedAt = playlists.integer(5);
        const auto headerBytes = playlists.bytes(6);
        if (textMember(decodeRecord(headerBytes), "kind") != kind)
            fail(CoreErrorCode::RecoveryRequired, "Prior playlist document kind disagrees with its header");

        Query existing(db, R"(SELECT p.playlist_rid,p.kind,p.retired,p.current_revision FROM playlist p
            JOIN identity i ON i.rid=p.playlist_rid WHERE i.public_id=?1)", playlistId);
        if (!existing.next()) {
            const auto newRow = identity(db, playlistId);
            write(db, "INSERT INTO playlist VALUES(?1,?2,?3,?4,?5,?6)",
                newRow, kind, retired, revision, updatedAt, headerBytes);
            Query occurrences(priorCore, R"(SELECT oi.public_id,o.current,o.place,ri.public_id,bi.public_id,o.status,o.body
                FROM occurrence o JOIN identity oi ON oi.rid=o.occurrence_rid
                LEFT JOIN identity ri ON ri.rid=o.recording_rid
                LEFT JOIN identity bi ON bi.rid=o.bound_to_rid
                WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,oi.public_id)", priorRow);
            while (occurrences.next()) {
                checkCancelled(stop);
                const auto occId = occurrences.text(0);
                const auto rawOcc = occurrences.bytes(6);
                Value occBody;
                try {
                    occBody = decodeRecord(rawOcc);
                } catch (const CodecError &error) {
                    fail(CoreErrorCode::RecoveryRequired,
                        std::string("Invalid playlist occurrence body: ") + error.what());
                }
                if (occId.empty() || textMember(occBody, "id") != occId)
                    fail(CoreErrorCode::RecoveryRequired, "Playlist occurrence body disagrees with its identity");
                Query ownerCheck(db, "SELECT owner FROM ops_portable_occurrence_owner WHERE id=?1", occId);
                if (ownerCheck.next() && ownerCheck.text(0) != playlistId)
                    fail(CoreErrorCode::WrongOwner, "Prior playlist occurrence belongs to another playlist");
                write(db, "INSERT OR IGNORE INTO ops_portable_occurrence_owner VALUES(?1,?2)", occId, playlistId);
                const auto occRow = identity(db, occId);
                const auto place = occurrences.null(2) ? std::optional<RowId>{} : std::optional(occurrences.integer(2));
                const auto recRow = occurrences.null(3) ? std::optional<RowId>{} : std::optional(identity(db, occurrences.text(3)));
                const auto boundRow = occurrences.null(4) ? std::optional<RowId>{} : std::optional(identity(db, occurrences.text(4)));
                write(db, "INSERT INTO occurrence VALUES(?1,?2,?3,?4,?5,?6,?7,?8)",
                    occRow, newRow, occurrences.integer(1), place, recRow, boundRow,
                    occurrences.text(5), rawOcc);
                if (hasQueueHints) {
                    Query hint(priorCore, R"(SELECT h.body FROM ops_queue_occurrence_hint h
                        JOIN identity i ON i.rid=h.occurrence_rid WHERE i.public_id=?1)", occId);
                    if (hint.next()) {
                        write(db, R"(INSERT INTO ops_queue_occurrence_hint VALUES(?1,?2)
                            ON CONFLICT(occurrence_rid) DO UPDATE SET body=excluded.body)",
                            occRow, hint.bytes(0));
                    }
                }
            }
            Query history(priorCore, R"(SELECT seq,kind,record_id,body FROM playlist_history
                WHERE playlist_rid=?1 ORDER BY seq)", priorRow);
            while (history.next()) {
                checkCancelled(stop);
                std::optional<std::string_view> recId;
                if (!history.null(2)) {
                    recId = history.text(2);
                    (void)identity(db, *recId);
                }
                write(db, "INSERT INTO playlist_history VALUES(?1,?2,?3,?4,?5)",
                    newRow, history.integer(0), history.text(1), recId, history.bytes(3));
            }
            if (hasOrder) {
                Query order(priorCore, "SELECT revision,segment FROM ops_portable_order WHERE playlist_rid=?1", priorRow);
                if (order.next()) {
                    write(db, "INSERT OR IGNORE INTO ops_portable_order VALUES(?1,?2,?3)",
                        newRow, order.bytes(0), order.bytes(1));
                }
            }
            if (hasQueues) {
                Query queue(priorCore, R"(SELECT role,retired,queue_key,name,current_index,play_next_index,
                    source_kind,source_playlist,source_name,saved_at,ring_seq,radio_session
                    FROM ops_queue_doc WHERE playlist_rid=?1)", priorRow);
                if (queue.next()) {
                    auto role = std::string(queue.text(0));
                    const auto qRetired = queue.integer(1);
                    auto qKey = std::string(queue.text(2));
                    auto qName = std::string(queue.text(3));
                    auto curIdx = queue.integer(4);
                    auto nextIdx = queue.integer(5);
                    if (role == "current" && !qRetired
                        && Query(db, "SELECT 1 FROM ops_queue_doc WHERE role='current' AND retired=0").next()) {
                        role = "saved";
                        curIdx = -1;
                        nextIdx = -1;
                    }
                    if (!qRetired) {
                        if (Query(db, "SELECT 1 FROM ops_queue_doc WHERE retired=0 AND queue_key=?1", qKey).next())
                            qKey += ":" + playlistId;
                        if (role == "saved"
                            && Query(db, "SELECT 1 FROM ops_queue_doc WHERE role='saved' AND retired=0 AND name=?1", qName).next())
                            qName = (qName.empty() ? std::string("Previous queue") : qName) + " (" + playlistId + ")";
                    }
                    std::optional<std::string_view> srcPlaylist;
                    if (!queue.null(7)) {
                        srcPlaylist = queue.text(7);
                        (void)identity(db, *srcPlaylist);
                    }
                    write(db, "INSERT INTO ops_queue_doc VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13)",
                        newRow, role, qRetired, qKey, qName, curIdx, nextIdx, queue.text(6),
                        srcPlaylist, queue.text(8), queue.integer(9), queue.integer(10), queue.text(11));
                }
            }
            continue;
        }

        const auto existingRow = existing.integer(0);
        if (existing.text(1) != kind)
            fail(CoreErrorCode::WrongOwner, "Prior playlist has a conflicting document kind");
        std::vector<std::string> priorOrder, currentOrder;
        {
            Query rows(priorCore, R"(SELECT oi.public_id FROM occurrence o JOIN identity oi ON oi.rid=o.occurrence_rid
                WHERE o.playlist_rid=?1 AND o.current=1 ORDER BY o.place)", priorRow);
            while (rows.next()) priorOrder.emplace_back(rows.text(0));
        }
        {
            Query rows(db, R"(SELECT oi.public_id FROM occurrence o JOIN identity oi ON oi.rid=o.occurrence_rid
                WHERE o.playlist_rid=?1 AND o.current=1 ORDER BY o.place)", existingRow);
            while (rows.next()) currentOrder.emplace_back(rows.text(0));
        }
        const auto checkStop = [&] { checkCancelled(stop); };
        const auto isTargetHeld = [&](std::string_view target) { return restoredTargetHeld(db, target); };
        const auto preservePriorFormers = [&](const Value &priorHdr, const std::vector<RetiredSourceRow> &formers) {
            if (formers.empty()) return;
            Query existingHeaderRow(db, "SELECT header FROM playlist WHERE playlist_rid=?1", existingRow);
            if (!existingHeaderRow.next())
                fail(CoreErrorCode::Storage, "Restored playlist header is missing");
            auto existingHeader = decodeRecord(existingHeaderRow.bytes(0));
            mergeRetiredHistoricalContext(db, existingRow, playlistId, existingHeader,
                member(priorHdr, "sources"), formers, {}, false, checkStop);
            validatePlaylistCoordinates(db, existingRow, existingHeader, checkStop);
        };

        Query existingHeaderRow(db, "SELECT header FROM playlist WHERE playlist_rid=?1", existingRow);
        if (!existingHeaderRow.next())
            fail(CoreErrorCode::Storage, "Restored playlist header is missing");
        const auto existingHeader = decodeRecord(existingHeaderRow.bytes(0));
        const auto priorHeader = decodeRecord(headerBytes);
        const auto *existingRev = member(existingHeader, "revision");
        const auto *priorRev = member(priorHeader, "revision");
        const bool sameRevision = existingRev && priorRev && encodeRecord(*existingRev) == encodeRecord(*priorRev);

        const auto loadPlaces = [&](const Database &source, RowId plRow) {
            std::vector<RetiredSourceRow> places;
            Query rows(source, R"(SELECT o.current,oi.public_id,o.body FROM occurrence o
                JOIN identity oi ON oi.rid=o.occurrence_rid
                WHERE o.playlist_rid=?1 ORDER BY o.current DESC,o.place,oi.public_id)", plRow);
            while (rows.next()) {
                checkStop();
                const auto occId = std::string(rows.text(1));
                const auto raw = rows.bytes(2);
                Value occBody;
                try {
                    occBody = decodeRecord(raw);
                } catch (const CodecError &error) {
                    fail(CoreErrorCode::RecoveryRequired,
                        std::string("Invalid playlist occurrence body: ") + error.what());
                }
                if (occId.empty() || textMember(occBody, "id") != occId)
                    fail(CoreErrorCode::RecoveryRequired, "Playlist occurrence body disagrees with its identity");
                places.push_back({rows.integer(0) != 0 ? Occurrence : Former,
                    occId, {raw.begin(), raw.end()}});
            }
            return places;
        };
        const auto loadControls = [&](const Database &source, RowId plRow) {
            std::vector<RetiredSourceRow> ctrls;
            Query rows(source, "SELECT kind,coalesce(record_id,''),body FROM playlist_history WHERE playlist_rid=?1 ORDER BY seq",
                plRow);
            while (rows.next()) {
                checkStop();
                const auto raw = rows.bytes(2);
                ctrls.push_back({recordKind(rows.text(0)), std::string(rows.text(1)), {raw.begin(), raw.end()}});
            }
            return ctrls;
        };

        std::vector<RetiredSourceRow> priorPlacesCache, priorControlsCache;
        bool loadedPriorHistory = false;
        const auto ensurePriorLoaded = [&] {
            if (loadedPriorHistory) return;
            priorPlacesCache = loadPlaces(priorCore, priorRow);
            priorControlsCache = loadControls(priorCore, priorRow);
            loadedPriorHistory = true;
        };

        if (existing.integer(2) == retired && sameRevision && priorOrder == currentOrder) {
            ensurePriorLoaded();
            if (priorControlsCache.empty()) {
                std::vector<RetiredSourceRow> extraFormers;
                for (const auto &entry : priorPlacesCache) {
                    if (entry.kind == Former) extraFormers.push_back(entry);
                }
                if (!extraFormers.empty())
                    preservePriorFormers(priorHeader, extraFormers);
                continue;
            }
            const auto existingPlaces = loadPlaces(db, existingRow);
            const auto existingControls = loadControls(db, existingRow);
            if (tryReconcileEqualPlaylistHistory(db, existingRow, playlistId, retired != 0,
                    existingHeader, existingPlaces, existingControls, priorHeader,
                    priorPlacesCache, priorControlsCache, checkStop, isTargetHeld))
                continue;
        }

        // Preserve divergent or incompatible prior order as a valid portable
        // proposal, keeping unreferenced private formers and listen-referenced
        // prior places separately on the held playlist so retained extensions
        // and listens stay closed without violating wire rules.
        Value proposalHeader = decodeRecord(headerBytes);
        if (retired != 0) eraseMember(proposalHeader, "history");
        std::vector<HistoricalSectionRow> proposalRows;
        std::vector<RetiredSourceRow> preservedFormers;
        if (retired == 0) {
            const auto part = partitionActiveSectionRows(priorCore, priorRow, proposalHeader, checkStop);
            RowId seq = 0;
            for (const auto &placeRow : part.wirePlaces) {
                checkStop();
                if (listenReferencedOccurrences.contains(placeRow.id))
                    preservedFormers.push_back({Former, placeRow.id, placeRow.body});
                proposalRows.push_back({placeRow.kind, seq++, placeRow.body});
            }
            for (const auto &ctrlRow : part.wireControls) {
                checkStop();
                proposalRows.push_back({ctrlRow.kind, seq++, ctrlRow.body});
            }
            for (const auto &formerRow : part.archivedFormers) {
                checkStop();
                preservedFormers.push_back({Former, formerRow.id, formerRow.body});
            }
        } else {
            ensurePriorLoaded();
            for (const auto &entry : priorPlacesCache) {
                checkStop();
                preservedFormers.push_back({Former, entry.id, entry.body});
            }
        }
        preservePriorFormers(proposalHeader, preservedFormers);
        storePortableProposal(db, existingRow, playlistId, kind, proposalHeader, retired != 0,
            proposalRows, checkStop, isTargetHeld);
        if (retired != 0 && !priorControlsCache.empty()) {
            preserveRetiredPriorControlsAsProposal(db, existingRow, playlistId, kind, priorHeader,
                priorPlacesCache, priorControlsCache, checkStop, isTargetHeld);
        }
    }

    if (hasTable(priorCore, "ops_portable_proposal") && hasTable(priorCore, "ops_portable_proposal_record")) {
        if (Query(priorCore, R"(SELECT 1 FROM ops_portable_proposal_record r
                WHERE NOT EXISTS(SELECT 1 FROM ops_portable_proposal p
                    WHERE p.playlist_rid=r.playlist_rid AND p.digest=r.digest) LIMIT 1)").next())
            fail(CoreErrorCode::RecoveryRequired, "Prior order proposal record has no proposal header");
        const bool hasCarrier = hasTable(priorCore, "ops_portable_proposal_carrier");
        const bool hasSegment = hasTable(priorCore, "ops_portable_proposal_segment");
        Query proposals(priorCore, R"(SELECT p.playlist_rid,i.public_id,p.digest,p.header,p.retired
            FROM ops_portable_proposal p LEFT JOIN identity i ON i.rid=p.playlist_rid ORDER BY p.playlist_rid,p.digest)");
        while (proposals.next()) {
            checkCancelled(stop);
            if (proposals.null(1))
                fail(CoreErrorCode::RecoveryRequired, "Prior order proposal has no playlist identity");
            const auto priorRow = proposals.integer(0);
            const auto playlistId = std::string(proposals.text(1));
            const auto propDigest = proposals.bytes(2);
            if (proposals.type(2) != SQLITE_BLOB || propDigest.size() != 32)
                fail(CoreErrorCode::RecoveryRequired, "Prior order proposal has an invalid digest");
            const auto targetRow = identity(db, playlistId);
            Query targetPl(db, "SELECT kind FROM playlist WHERE playlist_rid=?1", targetRow);
            if (!targetPl.next()) continue;
            const auto propHeaderBytes = proposals.bytes(3);
            const auto propHeader = decodeRecord(propHeaderBytes);
            if (textMember(propHeader, "kind") != targetPl.text(0))
                fail(CoreErrorCode::WrongOwner, "Prior order proposal has a conflicting document kind");
            const auto propRetired = proposals.integer(4);
            Carrier propCarrier = Carrier::Mlb;
            if (hasCarrier) {
                Query c(priorCore, "SELECT carrier FROM ops_portable_proposal_carrier WHERE playlist_rid=?1 AND digest=?2",
                    priorRow, propDigest);
                if (c.next()) {
                    if (c.type(0) != SQLITE_INTEGER)
                        fail(CoreErrorCode::RecoveryRequired, "Prior order proposal has an invalid source carrier");
                    propCarrier = strictCarrierValue(c.integer(0), false, CoreErrorCode::RecoveryRequired);
                }
            }
            write(db, "INSERT OR IGNORE INTO ops_portable_proposal VALUES(?1,?2,?3,?4)",
                targetRow, propDigest, propHeaderBytes, propRetired);
            write(db, "INSERT OR IGNORE INTO ops_portable_proposal_carrier VALUES(?1,?2,?3)",
                targetRow, propDigest, RowId(propCarrier));
            Query checkProp(db, R"(SELECT header,retired,carrier FROM ops_portable_proposal
                JOIN ops_portable_proposal_carrier USING(playlist_rid,digest)
                WHERE playlist_rid=?1 AND digest=?2)", targetRow, propDigest);
            if (!checkProp.next() || !std::ranges::equal(checkProp.bytes(0), propHeaderBytes)
                || checkProp.integer(1) != propRetired || checkProp.integer(2) != RowId(propCarrier))
                fail(CoreErrorCode::WrongOwner, "Prior order proposal conflicts with restored proposal header");
            if (hasSegment) {
                Query s(priorCore, "SELECT segment FROM ops_portable_proposal_segment WHERE playlist_rid=?1 AND digest=?2",
                    priorRow, propDigest);
                if (s.next()) {
                    const auto seg = s.bytes(0);
                    if (s.type(0) != SQLITE_BLOB || seg.size() != 32)
                        fail(CoreErrorCode::RecoveryRequired, "Prior order proposal has an invalid segment digest");
                    write(db, "INSERT OR IGNORE INTO ops_portable_proposal_segment VALUES(?1,?2,?3)",
                        targetRow, propDigest, seg);
                    Query checkSeg(db, "SELECT segment FROM ops_portable_proposal_segment WHERE playlist_rid=?1 AND digest=?2",
                        targetRow, propDigest);
                    if (!checkSeg.next() || !std::ranges::equal(checkSeg.bytes(0), seg))
                        fail(CoreErrorCode::WrongOwner, "Prior order proposal conflicts with restored proposal segment");
                }
            }
            Query recs(priorCore, R"(SELECT seq,kind,body FROM ops_portable_proposal_record
                WHERE playlist_rid=?1 AND digest=?2 ORDER BY seq)", priorRow, propDigest);
            while (recs.next()) {
                checkCancelled(stop);
                const auto seq = recs.integer(0);
                const auto recKindName = recs.text(1);
                const auto recKind = recordKind(recKindName);
                const auto raw = recs.bytes(2);
                if (recKind == Occurrence || recKind == Former) {
                    const auto recBody = decodeRecord(raw);
                    const auto occId = std::string(textMember(recBody, "id"));
                    if (!occId.empty()) {
                        write(db, "INSERT OR IGNORE INTO ops_portable_occurrence_owner VALUES(?1,?2)", occId, playlistId);
                        Query ownerCheck(db, "SELECT owner FROM ops_portable_occurrence_owner WHERE id=?1", occId);
                        if (!ownerCheck.next() || ownerCheck.text(0) != playlistId)
                            fail(CoreErrorCode::WrongOwner, "Prior proposal occurrence belongs to another playlist");
                    }
                }
                write(db, "INSERT OR IGNORE INTO ops_portable_proposal_record VALUES(?1,?2,?3,?4,?5)",
                    targetRow, propDigest, seq, recKindName, raw);
                Query checkRec(db, R"(SELECT kind,body FROM ops_portable_proposal_record
                    WHERE playlist_rid=?1 AND digest=?2 AND seq=?3)", targetRow, propDigest, seq);
                if (!checkRec.next() || checkRec.text(0) != recKindName
                    || !std::ranges::equal(checkRec.bytes(1), raw))
                    fail(CoreErrorCode::WrongOwner, "Prior order proposal conflicts with restored proposal row");
            }
        }
    }
}

bool isStageHistoryOwner(const PortableStage &stage, std::string owner, GraphBudget &budget)
{
    std::set<std::string> seen;
    while (oneOf(prefix(owner), "link|annotation|evidence")) {
        budget.step();
        if (!seen.insert(owner).second)
            fail(CoreErrorCode::Unrouted, "Cyclic portable assertion ownership");
        Query row(stage.rows(), "SELECT owner FROM incoming WHERE id=?1 ORDER BY position DESC LIMIT 1", owner);
        if (!row.next()) return false;
        owner = row.text(0);
    }
    return oneOf(prefix(owner), "listen|history");
}

void populatePreviewCoreFromStage(const Database &target, const PortableStage &stage, const PortableStop &stop)
{
    GraphBudget graph(stop, 4'000'000);
    for (const auto kind : {Artist, Work, ReleaseGroup, Release, Recording, Listing, Connection, File, Artwork, Mark,
            Collection, Member, Link, Annotation, Evidence, Ext}) {
        Query rows(stage.rows(), R"(SELECT s.segment,s.owner,s.body,h.body FROM incoming s
            JOIN incoming h ON h.segment=s.segment AND h.kind=?1
            WHERE s.kind=?2 ORDER BY s.position)", RowId(Header), RowId(kind));
        std::vector<Bytes> bodies;
        std::size_t bytes = 0;
        RowId segment = 0;
        Value header;
        const auto flush = [&] {
            if (bodies.empty()) return;
            std::vector<CatalogueRecord> batch;
            batch.reserve(bodies.size());
            for (const auto &raw : bodies) batch.push_back({kind, raw});
            const auto format = stage.carrier();
            (void)acceptCatalogue(target, {{format, textMember(header, "origin"), textMember(header, "generation"),
                format == Carrier::Mzt ? textMember(header, "playlist") : std::string_view{},
                ValueProfile::Muzaiten, true}, batch}, stop);
            bodies.clear();
            bytes = 0;
        };
        while (rows.next()) {
            checkCancelled(stop);
            if ((kind == Link || kind == Annotation || kind == Evidence)
                && isStageHistoryOwner(stage, std::string(rows.text(1)), graph))
                continue;
            const auto raw = rows.bytes(2);
            if (kind == Ext && portableConfiguration(decodeRecord(raw))) continue;
            if (rows.integer(0) != segment || bodies.size() == CatalogueBatch::maxRecords
                || raw.size() > CatalogueBatch::maxBytes - bytes)
                flush();
            if (segment != rows.integer(0)) {
                segment = rows.integer(0);
                header = decodeRecord(rows.bytes(3));
            }
            bodies.emplace_back(raw.begin(), raw.end());
            bytes += raw.size();
        }
        flush();
    }
}

void admitAcceptedSameListenerLink(const Database &db, std::string_view a, std::string_view b,
    CatalogueCommit *catalogue, const PortableStop &stop)
{
    checkIdentity(a, "listener");
    checkIdentity(b, "listener");
    if (a == b) return;
    GraphBudget budget(stop);
    if (std::ranges::binary_search(readCanonical(db, AliasRelation::SameListener, a, GraphTrust{}, budget).members, b))
        return;
    const auto first = std::min(a, b);
    const auto second = std::max(a, b);
    std::vector<std::string> parents;
    if (const auto key = exactLinkKey(db, {std::string(first), "same-listener", EntityTarget{std::string(second)}})) {
        for (auto &head : storedHeads(db, {Link, *key}, budget))
            parents.push_back(std::move(head.id));
    }
    std::ranges::sort(parents);
    Value::Array supersedes;
    supersedes.reserve(parents.size());
    for (const auto &parent : parents) supersedes.push_back(stringValue(parent));

    auto body = object();
    setMember(body, "id", stringValue(TypeId::mint("link").format()));
    setMember(body, "at", Value{static_cast<std::uint64_t>(std::max<std::int64_t>(1,
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()))});
    setMember(body, "origin", stringValue(readInstallation(db).writerOrigin));
    setMember(body, "relation", stringValue("same-listener"));
    setMember(body, "from", stringValue(first));
    setMember(body, "to", stringValue(second));
    setMember(body, "state", stringValue("accepted"));
    setMember(body, "supersedes", Value{std::move(supersedes)});
    const auto raw = encodeRecord(body);
    const CatalogueRecord rec{Link, raw};
    mergeCatalogueBatch(db, {Carrier::Mlb, {}, {}, {}, ValueProfile::Muzaiten, true},
        std::span(&rec, 1), catalogue, stop);
}

std::optional<unsigned> headRatingScore(const AnnotationHead &head)
{
    if (head.state == PersonalState::Set && head.value) {
        if (const auto *n = get<std::uint64_t>(&*head.value)) return static_cast<unsigned>(*n);
    }
    return std::nullopt;
}

std::optional<Preference> headPreferenceValue(const AnnotationHead &head)
{
    if (head.state == PersonalState::Set && head.value) {
        const auto text = asText(*head.value);
        if (text == "like") return Preference::Like;
        if (text == "dislike") return Preference::Dislike;
    }
    return std::nullopt;
}

bool allLogicalRatingsEqual(const AnnotationView &view, unsigned expected)
{
    if (view.logical.empty()) return false;
    std::map<std::string_view, const AnnotationHead *> byId;
    for (const auto &head : view.heads) byId.emplace(head.id, &head);
    for (const auto &group : view.logical) {
        const auto *rep = byId.at(group.representative);
        if (rep->state != PersonalState::Set || headRatingScore(*rep) != expected) return false;
    }
    return true;
}

bool allLogicalPreferencesEqual(const AnnotationView &view, PersonalState state, std::optional<Preference> pref)
{
    if (view.logical.empty()) return false;
    std::map<std::string_view, const AnnotationHead *> byId;
    for (const auto &head : view.heads) byId.emplace(head.id, &head);
    for (const auto &group : view.logical) {
        const auto *rep = byId.at(group.representative);
        if (rep->state != state || headPreferenceValue(*rep) != pref) return false;
    }
    return true;
}

void validateRestoredProposals(const Database &db, const std::function<void()> &checkStop,
    const std::function<bool(std::string_view)> &isTargetHeld)
{
    Query proposals(db, R"(SELECT p.playlist_rid,i.public_id,p.digest,p.header,p.retired,c.carrier,pl.kind
        FROM ops_portable_proposal p LEFT JOIN identity i ON i.rid=p.playlist_rid
        LEFT JOIN playlist pl ON pl.playlist_rid=p.playlist_rid
        LEFT JOIN ops_portable_proposal_carrier c USING(playlist_rid,digest)
        ORDER BY p.playlist_rid,p.digest)");
    while (proposals.next()) {
        checkStop();
        if (proposals.null(1) || proposals.null(6))
            fail(CoreErrorCode::RecoveryRequired, "Restored order proposal has no held playlist");
        if (proposals.null(5))
            fail(CoreErrorCode::RecoveryRequired, "Restored order proposal has no source carrier");
        const auto playlistRow = proposals.integer(0);
        const auto playlistId = std::string(proposals.text(1));
        const auto propDigest = proposals.bytes(2);
        const auto headerBody = decodeRecord(proposals.bytes(3));
        const bool retired = proposals.integer(4) != 0;
        const auto propCarrier = static_cast<Carrier>(proposals.integer(5));
        const auto plKind = std::string(proposals.text(6));

        std::vector<HistoricalSectionRow> ordered;
        Query rows(db, R"(SELECT seq,kind,body FROM ops_portable_proposal_record
            WHERE playlist_rid=?1 AND digest=?2 ORDER BY seq)", playlistRow, propDigest);
        while (rows.next()) {
            checkStop();
            const auto raw = rows.bytes(2);
            ordered.push_back({recordKind(rows.text(1)), rows.integer(0), {raw.begin(), raw.end()}});
        }
        validatePortableProposal(propCarrier, playlistId, plKind, headerBody, retired, ordered,
            checkStop, CoreErrorCode::RecoveryRequired, isTargetHeld);
    }
}

void validateRestoredPassageClosure(const Database &db, const std::function<void()> &checkStop,
    const Database *priorCoreForHistorical = nullptr)
{
    const auto inertExtById = loadInertExtensionsById(db, checkStop);
    std::set<std::string> neededSectionTargets;
    std::set<std::pair<Carrier, std::string>> visitedExt;
    std::set<std::pair<Carrier, std::string>> visitedInertExt;

    std::function<void(Carrier, const Value &)> checkExtBody = [&](Carrier passageCarrier, const Value &extBody) {
        for (const auto &targetVal : items(member(extBody, "about"))) {
            checkStop();
            const auto target = std::string(asText(targetVal));
            const auto kind = prefix(target);
            if (!carrierRequiresTarget(passageCarrier, kind)) continue;
            if (oneOf(kind, "occurrence|version|revision|proposal|episode")) {
                neededSectionTargets.insert(target);
                continue;
            }
            if (kind == "ext") {
                bool found = false;
                Query extRow(db, R"(SELECT r.body FROM identity i JOIN record r USING(rid)
                    WHERE i.public_id=?1 AND r.kind='ext')", target);
                if (extRow.next()) {
                    found = true;
                    if (visitedExt.emplace(passageCarrier, target).second)
                        checkExtBody(passageCarrier, decodeRecord(extRow.bytes(0)));
                }
                const auto inertIt = inertExtById.find(target);
                if (inertIt != inertExtById.end() && !inertIt->second.empty()) {
                    found = true;
                    if (visitedInertExt.emplace(passageCarrier, target).second) {
                        for (const auto &inertEntry : inertIt->second) {
                            checkStop();
                            Value inertBody;
                            (void)validateInertExtensionRecord(inertEntry, target, inertBody,
                                CoreErrorCode::RecoveryRequired);
                            checkExtBody(passageCarrier, inertBody);
                        }
                    }
                }
                if (!found) {
                    fail(CoreErrorCode::RecoveryRequired,
                        "Cannot restore checkpoint. An extension targets an extension absent from the checkpoint");
                }
                continue;
            }
            if (kind == "playlist") {
                if (!Query(db, R"(SELECT 1 FROM identity i JOIN playlist p ON p.playlist_rid=i.rid
                        WHERE i.public_id=?1)", target).next())
                    fail(CoreErrorCode::RecoveryRequired,
                        "Cannot restore checkpoint. An extension targets a playlist absent from the checkpoint");
                continue;
            }
            if (kind == "track") {
                if (!Query(db, R"(SELECT 1 FROM identity i JOIN track t ON t.track_rid=i.rid
                        WHERE i.public_id=?1)", target).next())
                    fail(CoreErrorCode::RecoveryRequired,
                        "Cannot restore checkpoint. An extension targets a track absent from the checkpoint");
                continue;
            }
            const bool heldInCore = Query(db, R"(SELECT 1 FROM identity i JOIN record r USING(rid)
                WHERE i.public_id=?1 AND r.kind=?2)", target, kind).next();
            const bool heldInHistory = !heldInCore && Query(db, R"(SELECT 1 FROM history_identity i
                JOIN history_record r USING(rid) WHERE i.public_id=?1 AND r.kind=?2)", target, kind).next();
            if (!heldInCore && !heldInHistory)
                fail(CoreErrorCode::RecoveryRequired,
                    "Cannot restore checkpoint. An extension targets a record absent from the checkpoint");
        }
    };

    {
        Query passages(db, R"(SELECT s.carrier,p.body FROM ops_portable_extension_source p
            LEFT JOIN ops_portable_scope s USING(digest) ORDER BY p.digest,p.seq)");
        while (passages.next()) {
            checkStop();
            if (passages.null(0))
                fail(CoreErrorCode::RecoveryRequired, "Restored scoped passage is missing its source scope");
            const auto passageCarrier = carrier(passages.text(0));
            const auto body = decodeRecord(passages.bytes(1));
            if (const auto id = textMember(body, "id"); !id.empty())
                visitedExt.emplace(passageCarrier, std::string(id));
            checkExtBody(passageCarrier, body);
        }
    }

    if (neededSectionTargets.empty()) return;

    std::set<std::string> coveredTargets;
    {
        Query occs(db, "SELECT i.public_id FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid");
        while (occs.next()) {
            checkStop();
            coveredTargets.emplace(occs.text(0));
        }
        Query hist(db, "SELECT kind,coalesce(record_id,''),body FROM playlist_history");
        while (hist.next()) {
            checkStop();
            if (!hist.text(1).empty()) coveredTargets.emplace(hist.text(1));
            if (recordKind(hist.text(0)) == Trace) {
                const auto body = decodeRecord(hist.bytes(2));
                for (const auto &episode : items(member(body, "episodes"))) {
                    if (const auto epId = textMember(episode, "id"); !epId.empty())
                        coveredTargets.emplace(epId);
                }
            }
        }
        Query props(db, "SELECT kind,body FROM ops_portable_proposal_record");
        while (props.next()) {
            checkStop();
            const auto recKind = recordKind(props.text(0));
            const auto body = decodeRecord(props.bytes(1));
            if (recKind == Occurrence || recKind == Former || recKind == Version
                || recKind == Revision || recKind == Proposal) {
                if (const auto recId = textMember(body, "id"); !recId.empty())
                    coveredTargets.emplace(recId);
            } else if (recKind == Trace) {
                for (const auto &episode : items(member(body, "episodes"))) {
                    if (const auto epId = textMember(episode, "id"); !epId.empty())
                        coveredTargets.emplace(epId);
                }
            }
        }
    }

    std::set<std::string> uncovered;
    for (const auto &target : neededSectionTargets) {
        if (!coveredTargets.contains(target)) uncovered.insert(target);
    }
    if (uncovered.empty()) return;

    const auto historical = collectProtectedHistoricalSections(db, uncovered, checkStop);
    for (const auto &sec : historical) {
        for (const auto &recId : sec.definedIds) uncovered.erase(recId);
    }
    if (!uncovered.empty() && priorCoreForHistorical && hasTable(*priorCoreForHistorical, "ops_portable_inert")) {
        const auto priorSections = collectProtectedHistoricalSections(*priorCoreForHistorical, uncovered, checkStop);
        for (const auto &sec : priorSections) {
            checkStop();
            if (!validLowerHexDigest(sec.digestHex))
                fail(CoreErrorCode::RecoveryRequired, "Invalid prior historical section digest");
            const auto rawDigest = decodeLowerHex32(sec.digestHex);
            if (!rawDigest)
                fail(CoreErrorCode::RecoveryRequired, "Invalid prior historical section digest");
            const auto digView = view(*rawDigest);
            Query heldPl(db, R"(SELECT p.kind FROM playlist p JOIN identity i ON i.rid=p.playlist_rid
                WHERE i.public_id=?1)", sec.playlistId);
            if (!heldPl.next()) continue;
            if (sec.rows.empty() || textMember(decodeRecord(sec.rows.front().body), "kind") != heldPl.text(0))
                fail(CoreErrorCode::WrongOwner, "Prior historical section disagrees with playlist kind");
            for (const auto &row : sec.rows) {
                checkStop();
                if (row.kind == Occurrence || row.kind == Former) {
                    const auto rowBody = decodeRecord(row.body);
                    const auto occId = std::string(textMember(rowBody, "id"));
                    if (!occId.empty()) {
                        write(db, "INSERT OR IGNORE INTO ops_portable_occurrence_owner VALUES(?1,?2)",
                            occId, sec.playlistId);
                        Query ownerCheck(db, "SELECT owner FROM ops_portable_occurrence_owner WHERE id=?1", occId);
                        if (!ownerCheck.next() || ownerCheck.text(0) != sec.playlistId)
                            fail(CoreErrorCode::WrongOwner, "Prior historical occurrence belongs to another playlist");
                    }
                }
                write(db, "INSERT OR IGNORE INTO ops_portable_inert VALUES(?1,?2,?3,?4,?5)",
                    digView, row.seq, RowId(sec.carrier), recordName(row.kind), ByteView(row.body));
                Query checkInert(db, "SELECT carrier,kind,body FROM ops_portable_inert WHERE digest=?1 AND seq=?2",
                    digView, row.seq);
                if (!checkInert.next() || checkInert.integer(0) != RowId(sec.carrier)
                    || checkInert.text(1) != recordName(row.kind)
                    || !std::ranges::equal(checkInert.bytes(2), ByteView(row.body)))
                    fail(CoreErrorCode::WrongOwner, "Prior historical section row conflicts with restored row");
            }
        }
        const auto mergedHistorical = collectProtectedHistoricalSections(db, uncovered, checkStop);
        for (const auto &sec : mergedHistorical) {
            for (const auto &recId : sec.definedIds) uncovered.erase(recId);
        }
    }
    if (!uncovered.empty()) {
        fail(CoreErrorCode::RecoveryRequired,
            "Cannot restore checkpoint. An extension targets a section record absent from the checkpoint");
    }
}

std::string findHeldAliasIn(const Database &db, const AliasGroup &group)
{
    for (const auto &member : group.members) {
        if (Query(db, R"(SELECT 1 FROM identity i JOIN entity e USING(rid) WHERE i.public_id=?1
            UNION ALL SELECT 1 FROM identity i JOIN track t ON t.track_rid=i.rid WHERE i.public_id=?1)", member).next())
            return member;
    }
    return {};
}

}

void restoreCheckpointIdentity(const Database &db, const PortableStage &stage, const OwnCheckpoint &choice, const PortableStop &stop)
{
    (void)identity(db, choice.listener);
    write(db, "UPDATE core_meta SET listener_id=?1 WHERE singleton=1", choice.listener);
    write(db, "UPDATE history_meta SET listener_id=?1 WHERE singleton=1", choice.listener);
    applyCheckpointTrust(db, stage, choice.predecessor,
        choice.prior ? choice.prior->core : nullptr,
        choice.prior ? choice.prior->coreOrigin : std::string_view{}, stop);
}

void restoreCheckpointRecords(const Database &db, const PortableStage &stage, const OwnCheckpoint &choice,
    CatalogueCommit &catalogue, PortableImportOutcome &outcome, const PortableStop &stop)
{
    bool changedHistory = false;
    auto archiveState = restoreSectionArchives(db, stage, stop);
    {
        std::map<std::pair<RowId, Bytes>, std::optional<Bytes>> seenProposalHeaderSegments;
        auto rows = extensions(stage);
        while (rows.next()) {
            checkCancelled(stop);
            const auto ext = decodeRecord(rows.bytes(0));
            if (textMember(ext, "kind") == proposalKind)
                restoreProposal(db, ext, mapMember(ext, "value"), true, &seenProposalHeaderSegments);
        }
    }
    finalizeActiveArchivedFormers(db, archiveState.activePreArchivePlaces, stop);
    restoreRetiredAncestors(db, stage, archiveState.manifests, stop);
    restoreQueues(db, stop);
    std::map<std::pair<Bytes, std::string>, RestoredHistoricalSection> restoredHistoricalSections;
    std::map<std::pair<Bytes, RowId>, std::string> historicalRowOwner;
    std::map<std::string, RowId> restoredHints;
    auto rows = extensions(stage);
    while (rows.next()) {
        checkCancelled(stop);
        const auto ext = decodeRecord(rows.bytes(0));
        const auto kind = textMember(ext, "kind");
        if (kind == occurrenceKind) {
            restoreOccurrence(db, ext);
            changedHistory = true;
        } else if (kind == passageKind) {
            if (owner(ext, "origin") != choice.predecessor)
                fail(CoreErrorCode::WrongOwner, "Recovery passage has another checkpoint origin");
            restorePassage(db, ext, mapMember(ext, "value"), catalogue, stop);
        } else if (kind == proposalKind) {
            restoreProposal(db, ext, mapMember(ext, "value"), false);
        } else if (kind == historicalSectionKind) {
            restoreHistoricalSection(db, ext, mapMember(ext, "value"), restoredHistoricalSections, historicalRowOwner);
        } else if (kind == inertExtKind) {
            if (owner(ext, "origin") != choice.predecessor)
                fail(CoreErrorCode::WrongOwner, "Recovery inert extension has another checkpoint origin");
            if (textMember(ext, "class") != "private")
                fail(CoreErrorCode::Rejected, "Invalid recovery inert extension class");
            restoreInertExtension(db, mapMember(ext, "value"));
        } else if (kind == queueHintsKind) {
            restoreQueueHints(db, ext, rows.integer(1), restoredHints);
        } else if (kind.starts_with(eventPrefix)) {
            restoreEvent(db, ext, mapMember(ext, "value"));
            changedHistory = true;
        }
    }
    const auto checkStop = [&] { checkCancelled(stop); };
    const auto isRestoredTargetHeld = [&](std::string_view target) { return restoredTargetHeld(db, target); };
    for (const auto &[key, sec] : restoredHistoricalSections) {
        checkStop();
        std::vector<HistoricalSectionRow> ordered;
        ordered.reserve(sec.rowsBySeq.size());
        for (const auto &[seq, row] : sec.rowsBySeq) ordered.push_back(row);
        validateHistoricalSection(sec.carrier, key.second, ordered, checkStop,
            CoreErrorCode::RecoveryRequired, isRestoredTargetHeld);
    }
    validateRestoredProposals(db, checkStop, isRestoredTargetHeld);
    validateRestoredPassageClosure(db, checkStop);
    outcome.historyFrontier = historyFrontier(db, changedHistory || outcome.historyFrontier == 0);
    catalogue.changed = true;
    catalogue.frontier = commitFrontier(db, true);
}

void mergePriorGeneration(const Database &db, const OwnCheckpoint &choice,
    CatalogueCommit &catalogue, PortableImportOutcome &outcome, const PortableStop &stop)
{
    if (!choice.prior || !choice.prior->core || !choice.prior->history) return;
    const auto &priorCore = *choice.prior->core;
    const auto &priorHistory = *choice.prior->history;
    const auto checkStop = [&] { checkCancelled(stop); };

    mergeCoreRecordsFrom(db, priorCore, choice.prior->coreOrigin, &catalogue, stop);
    const auto listenReferencedOccurrences = collectListenReferencedOccurrences(priorHistory, db, checkStop);
    mergePriorPlaylistsAndQueues(db, priorCore, listenReferencedOccurrences, stop);

    bool historyChanged = false;
    for (const auto kind : {History, Listen, Link, Annotation, Evidence}) {
        Query rows(priorHistory, "SELECT body FROM history_record WHERE kind=?1 ORDER BY rid", recordName(kind));
        std::vector<Bytes> bodies;
        std::size_t bytes = 0;
        const auto flush = [&] {
            if (bodies.empty()) return;
            std::vector<HistoryRecord> batch;
            batch.reserve(bodies.size());
            for (const auto &raw : bodies) batch.push_back({kind, raw});
            const auto commit = admitHistory(db, {Carrier::Mlb, batch, ValueProfile::Muzaiten, true}, stop);
            outcome.historyFrontier = commit.frontier;
            historyChanged |= commit.changed;
            bodies.clear();
            bytes = 0;
        };
        while (rows.next()) {
            checkCancelled(stop);
            const auto raw = rows.bytes(0);
            if (bodies.size() == CatalogueBatch::maxRecords || raw.size() > CatalogueBatch::maxBytes - bytes)
                flush();
            bodies.emplace_back(raw.begin(), raw.end());
            bytes += raw.size();
        }
        flush();
    }

    if (hasTable(priorHistory, "history_recovery_occurrence")) {
        Query occurrences(priorHistory, "SELECT listen,occurrence FROM history_recovery_occurrence ORDER BY listen");
        while (occurrences.next()) {
            checkCancelled(stop);
            const auto listenId = occurrences.text(0);
            const auto occId = occurrences.text(1);
            checkIdentity(listenId, "listen");
            checkIdentity(occId, "occurrence");
            Query listenRow(db, R"(SELECT r.body FROM history_identity i JOIN history_record r USING(rid)
                WHERE i.public_id=?1 AND r.kind='listen')", listenId);
            if (!listenRow.next())
                fail(CoreErrorCode::RecoveryRequired, "Prior recovery occurrence witness has no held listen");
            const auto listenBody = decodeRecord(listenRow.bytes(0));
            const auto *standard = member(listenBody, "occurrence");
            if (standard && !marked(standard) && asText(*standard) != occId)
                fail(CoreErrorCode::WrongOwner, "Prior recovery listen has contradictory occurrence witness");
            if (!Query(db, R"(SELECT 1 FROM identity i JOIN occurrence o ON o.occurrence_rid=i.rid
                WHERE i.public_id=?1)", occId).next())
                fail(CoreErrorCode::RecoveryRequired,
                    "A listen references an occurrence absent from the checkpoint");
            write(db, "INSERT OR IGNORE INTO history_recovery_occurrence VALUES(?1,?2)", listenId, occId);
            Query check(db, "SELECT occurrence FROM history_recovery_occurrence WHERE listen=?1", listenId);
            if (!check.next() || check.text(0) != occId)
                fail(CoreErrorCode::WrongOwner, "Prior recovery listen has contradictory occurrence witness");
            historyChanged = true;
        }
    }

    if (hasTable(priorHistory, "history_runtime")) {
        Query events(priorHistory, "SELECT event_id,kind,body FROM history_runtime ORDER BY sequence");
        while (events.next()) {
            checkCancelled(stop);
            const auto eventId = events.text(0);
            const auto eventKind = events.text(1);
            Query existing(db, "SELECT kind FROM history_runtime WHERE event_id=?1", eventId);
            if (existing.next()) {
                if (existing.text(0) != eventKind)
                    fail(CoreErrorCode::WrongOwner, "Prior runtime observation event conflicts with restored event");
                continue;
            }
            const auto nextSeq = pragma(db, "SELECT COALESCE(max(sequence),0)+1 FROM history_runtime");
            write(db, "INSERT INTO history_runtime VALUES(?1,?2,?3,?4)", nextSeq, eventId, eventKind, events.bytes(2));
            historyChanged = true;
        }
    }

    // Admission lists every merged listen as imported. The installation that stays
    // in use still recorded these itself and holds their track snapshots.
    if (hasTable(priorHistory, "history_timeline")) {
        Query own(priorHistory, "SELECT public_id FROM history_timeline WHERE locally_recorded=1 ORDER BY rid");
        while (own.next()) {
            checkCancelled(stop);
            write(db, R"(UPDATE history_timeline SET locally_recorded=1
                WHERE locally_recorded=0 AND rid=(SELECT rid FROM history_identity WHERE public_id=?1))", own.text(0));
            if (sqlite3_changes(db.get())) historyChanged = true;
        }
    }

    const auto isRestoredTargetHeld = [&](std::string_view target) { return restoredTargetHeld(db, target); };
    validateRestoredProposals(db, checkStop, isRestoredTargetHeld);
    validateRestoredPassageClosure(db, checkStop, &priorCore);
    validateMergedListenWitnesses(db, checkStop);

    outcome.historyFrontier = historyFrontier(db, historyChanged || outcome.historyFrontier == 0);
    catalogue.changed = true;
    catalogue.frontier = commitFrontier(db, true);
}

void reconcileListener(const Database &db, const OwnCheckpoint &choice,
    CatalogueCommit &catalogue, const PortableStop &stop)
{
    if (!choice.prior || choice.prior->reconciliation != ListenerReconciliation::Link
        || choice.prior->reconciledListener.empty())
        return;
    admitAcceptedSameListenerLink(db, choice.listener, choice.prior->reconciledListener, &catalogue, stop);
    GraphBudget budget(stop);
    const auto group = readCanonical(db, AliasRelation::SameListener, choice.listener, GraphTrust{}, budget);
    if (!std::ranges::binary_search(group.members, choice.prior->reconciledListener))
        fail(CoreErrorCode::RecoveryRequired, "Confirmed listener reconciliation did not become active");
}

CheckpointRestorePreview evaluateRestorePreview(const Database &priorCore, const Database &priorHistory,
    const CoreInstallation &priorMeta, const PortableStage &stage, const CheckpointRecoveryPoint &selection,
    std::string_view explicitListener, const PortableStop &stop)
{
    CheckpointRestorePreview preview;
    preview.genreCuration = selectCheckpointGenreSettings(stage, &priorCore, stop).disposition;
    preview.priorGeneration = priorMeta.localGeneration;
    preview.localListener = priorMeta.listener;
    preview.source = selection.manifest.lineage;
    preview.point = selection.manifest.segments.back();
    preview.pointKind = selection.kind;
    preview.unrecoveredSuffix = selection.unrecoveredSuffix;

    if (!selection.manifest.localListener.empty()) {
        preview.sourceListenerKnown = true;
        preview.sourceListener = selection.manifest.localListener;
        if (!explicitListener.empty() && explicitListener != selection.manifest.localListener)
            fail(CoreErrorCode::WrongOwner, "Explicit listener differs from the verified checkpoint listener");
        preview.selectedSourceListener = selection.manifest.localListener;
    } else if (!explicitListener.empty()) {
        checkIdentity(explicitListener, "listener");
        preview.selectedSourceListener = std::string(explicitListener);
    }

    Database previewSrc;
    Database previewMerged;
    const auto tempGen = GenerationId::mint().text();
    const auto srcTempOrigin = TypeId::mint("origin").format();
    const auto mergedTempOrigin = TypeId::mint("origin").format();
    initializeCoreSchema(previewSrc, tempGen, preview.selectedSourceListener.value_or(priorMeta.listener), srcTempOrigin, true);
    initializeCoreSchema(previewMerged, tempGen, priorMeta.listener, mergedTempOrigin, true);

    applyCheckpointTrust(previewSrc, stage, selection.manifest.lineage.coreOrigin, nullptr, {}, stop);
    populatePreviewCoreFromStage(previewSrc, stage, stop);

    applyCheckpointTrust(previewMerged, stage, selection.manifest.lineage.coreOrigin,
        &priorCore, priorMeta.writerOrigin, stop);
    populatePreviewCoreFromStage(previewMerged, stage, stop);
    mergeCoreRecordsFrom(previewMerged, priorCore, priorMeta.writerOrigin, nullptr, stop);

    GraphBudget budget(stop);
    const auto priorLocalGroup = readCanonical(priorCore, AliasRelation::SameListener, priorMeta.listener, GraphTrust{}, budget);
    const auto mergedLocalGroupBefore = readCanonical(previewMerged, AliasRelation::SameListener, priorMeta.listener, GraphTrust{}, budget);
    if (preview.selectedSourceListener) {
        preview.alreadyLinked = (*preview.selectedSourceListener == priorMeta.listener)
            || std::ranges::binary_search(mergedLocalGroupBefore.members, *preview.selectedSourceListener);
    }
    preview.linkEligible = preview.selectedSourceListener.has_value() && !preview.alreadyLinked;
    preview.requiresReconciliationChoice = !preview.alreadyLinked;

    // Count unique prior, source, and merged listens via indexed SQLite queries so
    // memory stays bounded by listener/history counts rather than total listen volume.
    struct SqlProgressGuard {
        const Database &db;
        const PortableStop &stop;
        SqlProgressGuard(const Database &database, const PortableStop &cancelled) : db(database), stop(cancelled)
        {
            if (!stop) return;
            sqlite3_progress_handler(db.get(), 4096, [](void *raw) {
                const auto *fn = static_cast<const PortableStop *>(raw);
                return (*fn)() ? 1 : 0;
            }, const_cast<PortableStop *>(&stop));
        }
        ~SqlProgressGuard()
        {
            if (stop) sqlite3_progress_handler(db.get(), 0, nullptr, nullptr);
        }
        SqlProgressGuard(const SqlProgressGuard &) = delete;
        SqlProgressGuard &operator=(const SqlProgressGuard &) = delete;
    };

    std::map<std::string, std::uint64_t> priorListensByListener, srcListensByListener;
    preview.priorListens = 0;
    {
        SqlProgressGuard priorGuard(priorHistory, stop);
        Query counts(priorHistory, R"(SELECT g.cnt,h.listener_id
            FROM (SELECT history_rid,count(*) AS cnt FROM history_listen GROUP BY history_rid) g
            LEFT JOIN history_lineage h ON h.rid=g.history_rid)");
        while (counts.next()) {
            checkCancelled(stop);
            const auto count = static_cast<std::uint64_t>(std::max<RowId>(0, counts.integer(0)));
            preview.priorListens += count;
            if (!counts.null(1) && !counts.text(1).empty())
                priorListensByListener[std::string(counts.text(1))] += count;
        }
    }

    std::map<std::string, std::string> stageHistoryListener;
    preview.sourceListens = 0;
    std::uint64_t sourceOnlyListens = 0;
    {
        SqlProgressGuard stageGuard(stage.rows(), stop);
        SqlProgressGuard priorGuard(priorHistory, stop);
        Query histories(stage.rows(), "SELECT id,body FROM incoming WHERE kind=?1 ORDER BY position", RowId(History));
        while (histories.next()) {
            checkCancelled(stop);
            const auto body = decodeRecord(histories.bytes(1));
            const auto listener = textMember(body, "listener");
            if (!listener.empty()) stageHistoryListener[std::string(histories.text(0))] = std::string(listener);
        }
        Query priorHasListen(priorHistory, R"(SELECT 1 FROM history_identity i
            JOIN history_listen l ON l.rid=i.rid WHERE i.public_id=?1 LIMIT 1)");
        Query listens(stage.rows(), R"(SELECT i.id,i.body FROM incoming i WHERE i.kind=?1
            AND NOT EXISTS (SELECT 1 FROM incoming prev INDEXED BY incoming_identity
                WHERE prev.id=i.id AND prev.kind=?1 AND prev.position<i.position)
            ORDER BY i.position)", RowId(Listen));
        while (listens.next()) {
            checkCancelled(stop);
            ++preview.sourceListens;
            const auto id = listens.text(0);
            const auto body = decodeRecord(listens.bytes(1));
            const auto historyId = std::string(textMember(body, "history"));
            if (const auto found = stageHistoryListener.find(historyId); found != stageHistoryListener.end())
                ++srcListensByListener[found->second];
            priorHasListen.reset();
            priorHasListen.bindText(1, id);
            if (!priorHasListen.next()) ++sourceOnlyListens;
            priorHasListen.reset();
        }
    }
    preview.mergedListens = preview.priorListens + sourceOnlyListens;

    const auto summarizeListeners = [&](const Database &db, const std::map<std::string, std::uint64_t> &listenCounts,
        const std::set<std::string> &extraIds, const std::function<std::string(const std::string &)> &roleOf) {
        std::map<std::string, std::set<std::string>> ratingSubjects, prefSubjects;
        std::set<std::string> all = extraIds;
        for (const auto &[listener, count] : listenCounts) all.insert(listener);
        Query keys(db, R"(SELECT DISTINCT l.public_id,s.public_id,k.kind FROM annotation_key k
            JOIN annotation_head h USING(k) JOIN identity l ON l.rid=k.listener_rid
            JOIN identity s ON s.rid=k.subject_rid WHERE k.kind IN ('rating/1','preference/1'))");
        while (keys.next()) {
            checkCancelled(stop);
            const auto listener = std::string(keys.text(0));
            const auto subject = std::string(keys.text(1));
            all.insert(listener);
            if (keys.text(2) == "rating/1") ratingSubjects[listener].insert(subject);
            else prefSubjects[listener].insert(subject);
        }
        std::vector<RestoreListenerSummary> result;
        for (const auto &listener : all) {
            const auto listenIt = listenCounts.find(listener);
            result.push_back({listener, roleOf(listener),
                ratingSubjects[listener].size(), prefSubjects[listener].size(),
                listenIt == listenCounts.end() ? 0 : listenIt->second});
        }
        return result;
    };

    std::set<std::string> localExtras{priorMeta.listener};
    {
        Query lineages(priorHistory, "SELECT DISTINCT listener_id FROM history_lineage");
        while (lineages.next()) localExtras.emplace(lineages.text(0));
    }
    preview.localListeners = summarizeListeners(priorCore, priorListensByListener, localExtras, [&](const std::string &id) {
        return std::ranges::binary_search(priorLocalGroup.members, id) ? std::string("local") : std::string("foreign");
    });

    std::set<std::string> srcExtras;
    if (preview.sourceListener) srcExtras.insert(*preview.sourceListener);
    for (const auto &[histId, listener] : stageHistoryListener) srcExtras.insert(listener);
    std::optional<AliasGroup> srcLocalGroup;
    if (preview.sourceListenerKnown && preview.sourceListener)
        srcLocalGroup = readCanonical(previewSrc, AliasRelation::SameListener, *preview.sourceListener, GraphTrust{}, budget);
    preview.sourceListeners = summarizeListeners(previewSrc, srcListensByListener, srcExtras, [&](const std::string &id) {
        if (!preview.sourceListenerKnown) return std::string("unknown");
        return srcLocalGroup && std::ranges::binary_search(srcLocalGroup->members, id)
            ? std::string("source_local") : std::string("foreign");
    });

    if (preview.linkEligible && preview.selectedSourceListener)
        admitAcceptedSameListenerLink(previewMerged, priorMeta.listener, *preview.selectedSourceListener, nullptr, stop);

    // Collect every canonical subject with trusted rating/1 or preference/1 in previewMerged.
    std::map<std::string, AliasGroup> canonicalSubjects;
    {
        Query subjects(previewMerged, R"(SELECT DISTINCT s.public_id FROM annotation_key k
            JOIN annotation_head h USING(k) JOIN identity s ON s.rid=k.subject_rid
            WHERE k.kind IN ('rating/1','preference/1') ORDER BY s.public_id)");
        while (subjects.next()) {
            checkCancelled(stop);
            auto group = readCanonical(previewMerged, AliasRelation::SameAs, subjects.text(0), GraphTrust{}, budget);
            canonicalSubjects.try_emplace(group.canonical, std::move(group));
        }
    }

    CoreView priorView(priorCore, {{}, stop});
    CoreView srcView(previewSrc, {{}, stop});
    CoreView mergedView(previewMerged, {{}, stop});

    std::set<std::tuple<std::string, std::string, std::string, std::string>> seenForeign;
    const auto collectForeign = [&](const std::vector<ForeignAnnotation> &entries, std::string_view canonicalSubject,
        std::string_view kind) {
        for (const auto &entry : entries) {
            const auto key = std::tuple(entry.canonicalListener, std::string(canonicalSubject),
                std::string(kind), entry.head.id);
            if (!seenForeign.insert(key).second) continue;
            const bool inPrior = Query(priorCore, "SELECT 1 FROM identity i JOIN annotation a USING(rid) WHERE i.public_id=?1",
                entry.head.id).next();
            const bool inSrc = Query(previewSrc, "SELECT 1 FROM identity i JOIN annotation a USING(rid) WHERE i.public_id=?1",
                entry.head.id).next();
            const std::string origin = (inPrior && inSrc) ? "both" : inPrior ? "local_store" : "source_checkpoint";
            RestoreForeignAnnotationPreview item{
                entry.head.key.listener, std::string(canonicalSubject), std::string(kind),
                entry.head.state, std::nullopt, std::nullopt, origin};
            if (kind == "rating/1") item.score = headRatingScore(entry.head);
            else item.preference = headPreferenceValue(entry.head);
            preview.foreignAnnotations.push_back(std::move(item));
        }
    };

    for (const auto &[canonicalSubject, subjectGroup] : canonicalSubjects) {
        checkCancelled(stop);
        const auto priorSubject = findHeldAliasIn(priorCore, subjectGroup);
        const auto srcSubject = findHeldAliasIn(previewSrc, subjectGroup);
        const auto linkedPersonal = mergedView.personal(priorMeta.listener, canonicalSubject, {});

        std::optional<PersonalView> priorPersonal;
        if (!priorSubject.empty())
            priorPersonal = priorView.personal(priorMeta.listener, priorSubject, {});
        std::optional<PersonalView> srcPersonal;
        if (preview.selectedSourceListener && !srcSubject.empty())
            srcPersonal = srcView.personal(*preview.selectedSourceListener, srcSubject, {});

        const bool hasLocalRating = priorPersonal && priorPersonal->active.state != PersonalState::Unobserved;
        const bool hasSrcRating = srcPersonal && srcPersonal->active.state != PersonalState::Unobserved;
        const bool hasLinkedRating = linkedPersonal.active.state != PersonalState::Unobserved;
        if (hasLocalRating || hasSrcRating || hasLinkedRating) {
            RestoreRatingPreview row;
            row.subject = canonicalSubject;
            if (hasLocalRating) {
                row.localState = priorPersonal->active.state;
                row.localScore = priorPersonal->active.score;
            }
            if (hasSrcRating) {
                row.sourceState = srcPersonal->active.state;
                row.sourceScore = srcPersonal->active.score;
            }
            row.linkedActiveState = linkedPersonal.active.state;
            row.linkedActiveScore = linkedPersonal.active.score;
            row.linkedReason = linkedPersonal.active.reason;
            row.linkedConflict = linkedPersonal.ratings.conflict();
            row.linkedCompetingHeads = linkedPersonal.ratings.logical.size();
            if (hasLocalRating && hasSrcRating && row.localState == PersonalState::Set
                && row.sourceState == PersonalState::Set && row.localScore && row.localScore == row.sourceScore
                && allLogicalRatingsEqual(linkedPersonal.ratings, *row.localScore)) {
                row.equalScore = true;
            }
            if (hasLocalRating && !hasSrcRating) row.outcome = "local_only";
            else if (!hasLocalRating && hasSrcRating) row.outcome = "source_only";
            else if (row.equalScore) row.outcome = "equal";
            else if (row.linkedConflict) row.outcome = "conflict";
            else row.outcome = "resolved";
            preview.ratings.push_back(std::move(row));
        }

        const bool hasLocalPref = priorPersonal && priorPersonal->preference.state != PersonalState::Unobserved;
        const bool hasSrcPref = srcPersonal && srcPersonal->preference.state != PersonalState::Unobserved;
        const bool hasLinkedPref = linkedPersonal.preference.state != PersonalState::Unobserved;
        if (hasLocalPref || hasSrcPref || hasLinkedPref) {
            RestorePreferencePreview row;
            row.subject = canonicalSubject;
            if (hasLocalPref) {
                row.localState = priorPersonal->preference.state;
                row.localValue = priorPersonal->preference.value;
            }
            if (hasSrcPref) {
                row.sourceState = srcPersonal->preference.state;
                row.sourceValue = srcPersonal->preference.value;
            }
            row.linkedState = linkedPersonal.preference.state;
            row.linkedValue = linkedPersonal.preference.value;
            row.linkedConflict = linkedPersonal.preference.group.conflict();
            row.linkedCompetingHeads = linkedPersonal.preference.group.logical.size();
            const bool equalPref = hasLocalPref && hasSrcPref && row.localState == row.sourceState
                && row.localValue == row.sourceValue
                && allLogicalPreferencesEqual(linkedPersonal.preference.group, row.localState, row.localValue);
            if (hasLocalPref && !hasSrcPref) row.outcome = "local_only";
            else if (!hasLocalPref && hasSrcPref) row.outcome = "source_only";
            else if (equalPref) row.outcome = "equal";
            else if (row.linkedConflict) row.outcome = "conflict";
            else row.outcome = "resolved";
            preview.preferences.push_back(std::move(row));
        }

        collectForeign(linkedPersonal.ratings.foreign, canonicalSubject, "rating/1");
        collectForeign(linkedPersonal.preference.group.foreign, canonicalSubject, "preference/1");
    }

    return preview;
}

}
