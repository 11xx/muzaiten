#include "domain/FileCapturesSql.h"

#include "core/MetadataBlob.h"
#include "core/ScanReadWitness.h"
#include "domain/CoreViewsInternal.h"
#include "domain/FilePlacementsSql.h"
#include "domain/LegacyConstants.h"
#include "domain/binding/BindingWriter.h"
#include "domain/binding/FileContentProof.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "scanner/FileTagObservation.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <map>
#include <set>
#include <span>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;

struct LocatedFile {
    RowId rid;
    std::string path;
};

void checkEpoch(const Database &db, const FileScanToken &scan)
{
    if (!Query(db, R"(SELECT 1 FROM ops_file_root r JOIN core_meta m ON m.singleton=1
        WHERE r.root=?1 AND r.epoch=?2 AND m.local_generation=?3)", scan.root, scan.epoch, scan.generation).next())
        fail(CoreErrorCode::StaleRevision, "File scan is obsolete");
}

LocatedFile locate(const Database &db, const FileCaptureTarget &target)
{
    checkScanPath(target.relativePath, false);
    checkEpoch(db, target.scan);
    const auto placement = readFilePlacement(db, target.scan.root, target.relativePath);
    if (!placement || !placement->present || !placement->pending || placement->handle != target.handle
        || placement->signature != target.signature)
        fail(CoreErrorCode::StaleRevision, "File capture placement is obsolete");

    Query root(db, "SELECT absolute_path FROM ops_file_root WHERE root=?1", target.scan.root);
    if (!root.next()) fail(CoreErrorCode::Storage, "Missing Core file root");
    std::string path(root.text(0));
    if (path != "/") path += '/';
    path += target.relativePath;
    return {*identityRow(db, target.handle.file), std::move(path)};
}

std::string mint(const Database &db, std::string_view kind)
{
    auto id = TypeId::mint(kind).format();
    if (identityRow(db, id)) fail(CoreErrorCode::Rejected, "WRITE-ID-COLLISION");
    return id;
}

RowId settle(const Database &db, RowId file, RowId version)
{
    if (version == std::numeric_limits<RowId>::max())
        fail(CoreErrorCode::ResourceRefused, "File placement version exhausted");
    write(db, "UPDATE ops_file_placement SET version=?2,pending=0 WHERE file_rid=?1", file, version + 1);
    return version + 1;
}

ByteView bytes(const std::vector<std::uint8_t> &array)
{
    return {array.data(), array.size()};
}

Value reference(std::string_view id)
{
    auto result = object();
    setMember(result, "id", stringValue(id));
    return result;
}

struct EditionSlot {
    std::string edition, track, recording;
};

struct TrackSlotLayout {
    std::string release;
    scanner::FileReleasePosition position;
};

std::optional<TrackSlotLayout> heldTrackSlot(const Database &db, std::string_view trackId)
{
    Query row(db, R"(SELECT e.public_id,b.body FROM identity t
        JOIN track owned ON owned.track_rid=t.rid
        JOIN identity e ON e.rid=owned.release_rid
        JOIN record b ON b.rid=e.rid
        WHERE t.public_id=?1)", trackId);
    if (!row.next()) return {};
    std::string releaseId(row.text(0));
    const auto edition = decodeRecord(row.bytes(1));
    std::optional<scanner::FileReleasePosition> found;
    unsigned matching = 0;
    for (const auto &medium : items(member(edition, "media"))) {
        const auto *mediumNumber = get<std::uint64_t>(member(medium, "position"));
        if (!mediumNumber || *mediumNumber == 0 || *mediumNumber > std::numeric_limits<unsigned>::max())
            continue;
        for (const auto &track : items(member(medium, "tracks"))) {
            const auto *trackNumber = get<std::uint64_t>(member(track, "position"));
            if (!trackNumber || *trackNumber == 0 || *trackNumber > std::numeric_limits<unsigned>::max())
                continue;
            if (textMember(track, "id") != trackId) continue;
            found = scanner::FileReleasePosition{
                static_cast<unsigned>(*mediumNumber), static_cast<unsigned>(*trackNumber)};
            ++matching;
        }
    }
    if (matching != 1 || !found) return {};
    return TrackSlotLayout{std::move(releaseId), *found};
}

bool hasCaptureProvenLink(const Database &db, RowId writerOriginRid, RowId fromRid, std::string_view relation,
    std::string_view toTerm, RowId captureEvidenceRid, std::uint64_t captureAt)
{
    Query links(db, R"(SELECT l.rid,l.origin_rid,r.body
        FROM link_key k
        JOIN link l ON l.k=k.k AND l.state='accepted'
        JOIN record r ON r.rid=l.rid
        WHERE k.from_rid=?1 AND k.relation=?2 AND k.to_term=?3)",
        fromRid, relation, toTerm);
    while (links.next()) {
        if (links.integer(0) < captureEvidenceRid) return true;
        if (links.integer(1) != writerOriginRid) continue;
        const auto body = decodeRecord(links.bytes(2));
        if (member(body, "rule")) continue;
        const auto *linkAt = get<std::uint64_t>(member(body, "at"));
        if (linkAt && *linkAt == captureAt) return true;
    }
    return false;
}

bool soleAcceptedPlaysRecording(const Database &db, RowId trackRid, std::string_view recording)
{
    return Query(db, R"(SELECT 1 FROM link_key play
        WHERE play.from_rid=?1 AND play.relation='plays-recording'
          AND play.to_term=?2 AND play.state=3
          AND NOT EXISTS (
              SELECT 1 FROM link_key other_play
              WHERE other_play.from_rid=?1 AND other_play.relation='plays-recording'
                AND other_play.state IN (3,4) AND other_play.to_term<>?2
          )
        LIMIT 1)", trackRid, recording).next();
}

using DiscardedEvidenceRanges = std::vector<std::pair<std::string, std::string>>;

DiscardedEvidenceRanges loadDiscardedEvidence(const Value &assignments)
{
    DiscardedEvidenceRanges result;
    const auto *saved = get<Value::Array>(member(assignments, "discardedEvidence"));
    if (!saved) return result;
    for (const auto &entry : *saved) {
        const auto *bounds = get<Value::Array>(&entry);
        if (!bounds || bounds->size() != 2) continue;
        const auto afterId = asText((*bounds)[0]);
        const auto beforeId = asText((*bounds)[1]);
        if (!afterId.empty() && !beforeId.empty())
            result.emplace_back(std::string(afterId), std::string(beforeId));
    }
    return result;
}

std::vector<std::pair<RowId, RowId>> loadDiscardedEvidenceRids(const Database &db, RowId file)
{
    Query row(db, "SELECT assignments FROM ops_file_capture WHERE file_rid=?1", file);
    if (!row.next()) return {};
    const auto saved = loadDiscardedEvidence(decodeRecord(row.bytes(0)));
    std::vector<std::pair<RowId, RowId>> resolved;
    resolved.reserve(saved.size());
    for (const auto &[afterId, beforeId] : saved) {
        const auto afterRid = identityRow(db, afterId);
        const auto beforeRid = identityRow(db, beforeId);
        if (afterRid && beforeRid && *afterRid < *beforeRid)
            resolved.emplace_back(*afterRid, *beforeRid);
    }
    return resolved;
}

void storeDiscardedEvidence(const Database &db, Value &assignments,
    const DiscardedEvidenceRanges &discardedEvidence)
{
    struct Entry {
        RowId afterRid;
        RowId beforeRid;
        std::string afterId;
        std::string beforeId;
    };
    std::vector<Entry> entries;
    entries.reserve(discardedEvidence.size());
    for (const auto &[afterId, beforeId] : discardedEvidence) {
        const auto afterRid = identityRow(db, afterId);
        const auto beforeRid = identityRow(db, beforeId);
        if (!afterRid || !beforeRid || *afterRid >= *beforeRid) continue;
        entries.push_back({*afterRid, *beforeRid, afterId, beforeId});
    }
    std::ranges::sort(entries, [](const Entry &a, const Entry &b) {
        if (a.afterRid != b.afterRid) return a.afterRid < b.afterRid;
        return a.beforeRid > b.beforeRid;
    });
    Value::Array active;
    std::optional<RowId> maxBefore;
    for (const auto &entry : entries) {
        if (maxBefore && entry.beforeRid <= *maxBefore) continue;
        maxBefore = entry.beforeRid;
        Value::Array bounds;
        bounds.push_back(stringValue(entry.afterId));
        bounds.push_back(stringValue(entry.beforeId));
        active.push_back(Value{std::move(bounds)});
    }
    if (!active.empty())
        setMember(assignments, "discardedEvidence", Value{std::move(active)});
    else
        eraseMember(assignments, "discardedEvidence");
}

std::map<std::string, WitnessedTrackSlot, std::less<>> witnessedSlots(const Database &db, RowId file,
    std::string_view recording, std::optional<RowId> maxCaptureEvidenceRid = {})
{
    std::map<std::string, std::optional<WitnessedTrackSlot>, std::less<>> byKey;
    const auto writerOriginRid = identityRow(db, readInstallation(db).writerOrigin);
    if (!writerOriginRid) return {};
    const auto discardedRanges = loadDiscardedEvidenceRids(db, file);
    const auto fileId = publicId(db, file);
    Query captures(db, R"(SELECT e.rid,r.body FROM identity rec
        JOIN evidence e ON e.subject_rid=rec.rid AND e.kind='private-metadata/1' AND e.origin_rid=?2
        JOIN record r ON r.rid=e.rid
        WHERE rec.public_id=?1 AND (?3 IS NULL OR e.rid<=?3)
        ORDER BY e.rid)", recording, *writerOriginRid, maxCaptureEvidenceRid);
    while (captures.next()) {
        const auto captureRid = captures.integer(0);
        if (std::ranges::any_of(discardedRanges, [&](const auto &range) {
                return captureRid > range.first && captureRid < range.second;
            }))
            continue;
        const auto body = decodeRecord(captures.bytes(1));
        const auto *value = member(body, "value");
        const auto *source = member(value, "source");
        if (!source || textMember(*source, "file") != fileId) continue;
        const auto *fileTags = member(member(value, "extensions"), "org.muzaiten.file-tags");
        if (!fileTags || textMember(*fileTags, "track_structure") != "observed-position") continue;
        const auto *observedAt = get<std::uint64_t>(member(body, "at"));
        if (!observedAt) continue;

        std::optional<RowId> trackRid;
        std::optional<std::string> trackId;
        std::optional<std::string> releaseId;
        bool ambiguousCapture = false;
        Query siblings(db, R"(SELECT e.subject_rid,s.public_id,r.body FROM evidence e
            JOIN identity s ON s.rid=e.subject_rid JOIN record r ON r.rid=e.rid
            WHERE e.origin_rid=?1 AND e.rid<?2 AND e.kind='private-metadata/1'
            ORDER BY e.rid DESC LIMIT 16)", *writerOriginRid, captureRid);
        while (siblings.next()) {
            const auto siblingBody = decodeRecord(siblings.bytes(2));
            const auto *at = get<std::uint64_t>(member(siblingBody, "at"));
            const auto *siblingSource = member(member(siblingBody, "value"), "source");
            if (!at || *at != *observedAt || !siblingSource || textMember(*siblingSource, "file") != fileId)
                break;
            const auto subjectId = siblings.text(1);
            const auto kind = prefix(subjectId);
            if (kind == "track") {
                if (trackId) { ambiguousCapture = true; break; }
                trackRid = siblings.integer(0);
                trackId.emplace(subjectId);
            } else if (kind == "release") {
                if (releaseId) { ambiguousCapture = true; break; }
                releaseId.emplace(subjectId);
            }
        }
        if (ambiguousCapture || !trackRid || !trackId || !releaseId) continue;
        const auto heldSlot = heldTrackSlot(db, *trackId);
        if (!heldSlot || heldSlot->release != *releaseId) continue;
        const bool anchored = Query(db, R"(SELECT 1 FROM ops_file_slot_assertion
                WHERE file_rid=?1 AND track_rid=?2
            UNION ALL SELECT 1 FROM link_key
                WHERE from_rid=?1 AND relation='file-of' AND to_rid=?2 AND state=3
            LIMIT 1)", file, *trackRid).next();
        if (!anchored) continue;
        if (!hasCaptureProvenLink(db, *writerOriginRid, file, "file-of", *trackId, captureRid, *observedAt)
            || !hasCaptureProvenLink(db, *writerOriginRid, *trackRid, "plays-recording", recording,
                captureRid, *observedAt))
            continue;
        if (!soleAcceptedPlaysRecording(db, *trackRid, recording)) continue;
        const auto key = "/" + std::to_string(heldSlot->position.medium)
            + "/" + std::to_string(heldSlot->position.track);
        WitnessedTrackSlot slot{heldSlot->release, *trackId};
        auto [it, inserted] = byKey.try_emplace(key, std::move(slot));
        if (!inserted && it->second
            && (it->second->track != *trackId || it->second->release != heldSlot->release))
            it->second.reset();
    }
    std::map<std::string, WitnessedTrackSlot, std::less<>> result;
    for (auto &[key, slot] : byKey) {
        if (slot) result.emplace(key, std::move(*slot));
    }
    return result;
}

std::optional<EditionSlot> exactSlot(const Database &db, RowId file, std::string_view path,
    const scanner::FileReleasePosition &position)
{
    // The held file and two accepted edges provide a specific witness.
    // Position, names and external codes alone cannot select an edition.
    Query slot(db, R"(SELECT f.body,e.public_id,t.public_id,r.public_id,b.body FROM record f
        JOIN link_key k ON k.from_rid=f.rid AND k.relation='file-of' AND k.state=3
        JOIN track owned ON owned.track_rid=k.to_rid
        JOIN identity e ON e.rid=owned.release_rid JOIN record b ON b.rid=e.rid
        JOIN identity t ON t.rid=owned.track_rid
        JOIN link_key play ON play.from_rid=t.rid AND play.relation='plays-recording' AND play.state=3
        JOIN identity r ON r.rid=play.to_rid JOIN entity held ON held.rid=r.rid
        WHERE f.rid=?1 LIMIT 2)", file);
    if (!slot.next()) return {};
    const auto heldFile = decodeRecord(slot.bytes(0));
    if (textMember(heldFile, "locator") != path) return {};
    EditionSlot result{std::string(slot.text(1)), std::string(slot.text(2)), std::string(slot.text(3))};
    const auto edition = decodeRecord(slot.bytes(4));
    if (slot.next()) return {};
    unsigned matching = 0;
    for (const auto &medium : items(member(edition, "media"))) {
        const auto *number = get<std::uint64_t>(member(medium, "position"));
        if (!number || *number != position.medium) continue;
        for (const auto &track : items(member(medium, "tracks"))) {
            const auto *trackNumber = get<std::uint64_t>(member(track, "position"));
            if (!trackNumber || *trackNumber != position.track) continue;
            if (textMember(track, "id") != result.track) return {};
            ++matching;
        }
    }
    return matching == 1 ? std::optional(std::move(result)) : std::nullopt;
}

bool accepted(const Database &db, std::string_view from, std::string_view relation, std::string_view to)
{
    return Query(db, R"(SELECT 1 FROM identity i CROSS JOIN link_key k
        WHERE i.public_id=?1 AND k.from_rid=i.rid AND k.relation=?2 AND k.to_term=?3 AND k.state=3)",
        from, relation, to).next();
}

std::string appendBinding(const Database &db, AdmitCatalogue &batch, const scanner::FileObservationIds &ids,
    std::string_view from, std::string_view relation, std::string_view to, std::string_view state,
    std::string_view parent = {})
{
    auto revision = mint(db, "link");
    auto link = reference(revision);
    for (const auto &[key, value] : {std::pair{"origin", std::string_view(ids.origin)},
             {"from", from}, {"relation", relation}, {"to", to}, {"state", state}})
        setMember(link, key, stringValue(value));
    setMember(link, "at", Value{static_cast<std::uint64_t>(ids.at)});
    Value::Array parents;
    if (!parent.empty()) parents.push_back(stringValue(parent));
    setMember(link, "supersedes", Value{std::move(parents)});
    batch.records.push_back({RecordKind::Link, encodeRecord(link)});
    return revision;
}

void bindSource(const Database &db, AdmitCatalogue &batch, const scanner::FileObservationIds &ids,
    std::string_view from, std::string_view relation, std::string_view to)
{
    if (accepted(db, from, relation, to)) return;
    if (Query(db, R"(SELECT 1 FROM identity i JOIN link_key k ON k.from_rid=i.rid
        JOIN link_head h ON h.k=k.k
        WHERE i.public_id=?1 AND k.relation=?2 AND k.to_term=?3 LIMIT 1)",
        from, relation, to).next())
        return;
    appendBinding(db, batch, ids, from, relation, to, "accepted");
}

using RetractedRecordings = std::map<std::string, std::string, std::less<>>;

RetractedRecordings loadRetractedRecordings(const Value &assignments)
{
    RetractedRecordings result;
    const auto *saved = get<Value::Map>(member(assignments, "retractedRecordings"));
    if (!saved) return result;
    for (const auto &[recording, revision] : *saved) {
        const auto recId = asText(recording);
        const auto revId = asText(revision);
        if (!recId.empty() && !revId.empty())
            result.emplace(std::string(recId), std::string(revId));
    }
    return result;
}

bool isOwnedRecordingRetraction(const Database &db, std::string_view recording, std::string_view headId,
    const RetractedRecordings &retractedRecordings)
{
    const auto found = retractedRecordings.find(recording);
    if (found == retractedRecordings.end() || found->second != headId) return false;
    return !Query(db, R"(SELECT 1 FROM identity i JOIN ops_binding_revision b ON b.revision=i.rid
        WHERE i.public_id=?1)", headId).next();
}

void storeRetractedRecordings(const Database &db, RowId file, Value &assignments,
    const RetractedRecordings &retractedRecordings)
{
    auto active = object();
    bool hasEntries = false;
    for (const auto &[recording, revision] : retractedRecordings) {
        if (!Query(db, R"(SELECT 1 FROM link_key k
                JOIN link_head h ON h.k=k.k JOIN link l ON l.rid=h.rid JOIN identity i ON i.rid=l.rid
                WHERE k.from_rid=?1 AND k.relation='file-of' AND k.to_term=?2
                  AND i.public_id=?3 AND l.state='retracted')", file, recording, revision).next())
            continue;
        setMember(active, recording, stringValue(revision));
        hasEntries = true;
    }
    if (hasEntries)
        setMember(assignments, "retractedRecordings", std::move(active));
    else
        eraseMember(assignments, "retractedRecordings");
}

std::string observeRecording(const Database &db, AdmitCatalogue &batch, RowId file,
    const scanner::FileObservationIds &ids, std::string_view recording, bool allowScannerReattach,
    const RetractedRecordings &retractedRecordings)
{
    if (accepted(db, ids.file, "file-of", recording)) return {};
    Query recorded(db, R"(SELECT i.public_id,l.state,o.revision_rid IS NOT NULL
        FROM link_key k
        JOIN link_head h ON h.k=k.k JOIN link l ON l.rid=h.rid JOIN identity i ON i.rid=l.rid
        LEFT JOIN ops_binding_scan_recording o ON o.file_rid=k.from_rid AND o.revision_rid=l.rid
        WHERE k.from_rid=?1 AND k.relation='file-of' AND k.to_term=?2 LIMIT 2)", file, recording);
    std::string parent;
    if (recorded.next()) {
        const auto headId = recorded.text(0);
        const bool owned = recorded.integer(2) != 0
            || (allowScannerReattach && isOwnedRecordingRetraction(db, recording, headId, retractedRecordings));
        if (!owned || recorded.text(1) != "retracted") return {};
        parent = std::string(headId);
        if (recorded.next()) return {};
    }
    return appendBinding(db, batch, ids, ids.file, "file-of", recording, "accepted", parent);
}

std::string retractRecording(const Database &db, AdmitCatalogue &batch, RowId file,
    const scanner::FileObservationIds &ids, std::string_view recording)
{
    // Retract only an uncontested scanner-owned acceptance whose projected key is Accepted.
    Query owned(db, R"(SELECT i.public_id FROM ops_binding_scan_recording o
        JOIN link l ON l.rid=o.revision_rid JOIN link_key k ON k.k=l.k
            AND k.from_rid=o.file_rid AND k.relation='file-of' AND k.to_term=?2
        JOIN identity i ON i.rid=l.rid JOIN link_head h ON h.k=l.k AND h.rid=l.rid
        WHERE o.file_rid=?1 AND k.state=3 AND l.state='accepted'
        AND NOT EXISTS (SELECT 1 FROM link_head other WHERE other.k=l.k AND other.rid<>l.rid))",
        file, recording);
    if (owned.next())
        return appendBinding(db, batch, ids, ids.file, "file-of", recording, "retracted", owned.text(0));
    return {};
}

void keepRecordingRevision(const Database &db, RowId file, std::string_view revision)
{
    if (!revision.empty())
        write(db, R"(INSERT INTO ops_binding_scan_recording VALUES(?1,?2)
            ON CONFLICT(file_rid) DO UPDATE SET revision_rid=excluded.revision_rid)", file, *identityRow(db, revision));
}

using SlotRevisions = std::vector<std::pair<std::string, std::string>>;

struct DeferredSlot {
    std::string scanner;
    std::vector<std::string> blockers;
    bool operator==(const DeferredSlot &) const = default;
};

using DeferredSlots = std::map<std::string, DeferredSlot, std::less<>>;

DeferredSlots loadDeferredSlots(const Value &assignments)
{
    DeferredSlots result;
    const auto *saved = get<Value::Map>(member(assignments, "deferredSlots"));
    if (!saved) return result;
    for (const auto &[track, entry] : *saved) {
        const auto trackId = asText(track);
        const auto scannerId = textMember(entry, "scanner");
        if (trackId.empty() || scannerId.empty()) continue;
        std::vector<std::string> blockers;
        for (const auto &item : items(member(entry, "blockers"))) {
            const auto blockerId = asText(item);
            if (!blockerId.empty()) blockers.emplace_back(blockerId);
        }
        std::ranges::sort(blockers);
        blockers.erase(std::ranges::unique(blockers).begin(), blockers.end());
        if (!blockers.empty())
            result.emplace(std::string(trackId), DeferredSlot{std::string(scannerId), std::move(blockers)});
    }
    return result;
}

void storeDeferredSlots(const Database &db, RowId file, Value &assignments, const DeferredSlots &deferredSlots)
{
    auto active = object();
    bool hasEntries = false;
    for (const auto &[track, entry] : deferredSlots) {
        if (entry.scanner.empty() || entry.blockers.empty()) continue;
        if (!Query(db, R"(SELECT 1 FROM ops_file_slot_assertion o
                JOIN link l ON l.rid=o.revision_rid JOIN link_key k ON k.k=l.k
                    AND k.from_rid=o.file_rid AND k.to_rid=o.track_rid AND k.relation='file-of'
                JOIN identity i ON i.rid=l.rid JOIN link_head h ON h.k=l.k AND h.rid=l.rid
                WHERE o.file_rid=?1 AND k.to_term=?2 AND i.public_id=?3 AND l.state='accepted')",
                file, track, entry.scanner).next())
            continue;
        auto item = object();
        setMember(item, "scanner", stringValue(entry.scanner));
        Value::Array blockers;
        blockers.reserve(entry.blockers.size());
        for (const auto &blocker : entry.blockers) blockers.push_back(stringValue(blocker));
        setMember(item, "blockers", Value{std::move(blockers)});
        setMember(active, track, std::move(item));
        hasEntries = true;
    }
    if (hasEntries)
        setMember(assignments, "deferredSlots", std::move(active));
    else
        eraseMember(assignments, "deferredSlots");
}

bool canResolveDeferredSlot(const Database &db, RowId key, RowId scannerRid,
    const std::vector<std::string> &blockers,
    const std::vector<std::tuple<RowId, std::string, std::string>> &concurrentHeads)
{
    if (blockers.empty() || concurrentHeads.empty()) return false;
    for (const auto &[rid, id, state] : concurrentHeads) {
        if (state != "retracted") return false;
    }

    std::map<RowId, std::vector<RowId>> parentsByChild;
    Query edges(db, "SELECT child,parent FROM link_parent WHERE k=?1 AND disposition=1", key);
    while (edges.next())
        parentsByChild[edges.integer(0)].push_back(edges.integer(1));

    std::map<RowId, std::string> stateByRid;
    Query revisions(db, "SELECT rid,state FROM link WHERE k=?1", key);
    while (revisions.next())
        stateByRid.emplace(revisions.integer(0), std::string(revisions.text(1)));

    const auto ancestorsOf = [&](RowId start, bool includeStart) {
        std::set<RowId> visited;
        std::vector<RowId> stack;
        if (includeStart) visited.insert(start);
        stack.push_back(start);
        while (!stack.empty()) {
            const auto current = stack.back();
            stack.pop_back();
            const auto found = parentsByChild.find(current);
            if (found == parentsByChild.end()) continue;
            for (const RowId parent : found->second) {
                if (visited.insert(parent).second) stack.push_back(parent);
            }
        }
        return visited;
    };

    const auto scannerAncestors = ancestorsOf(scannerRid, true);

    std::set<RowId> blockerRids;
    for (const auto &blockerId : blockers) {
        const auto rid = identityRow(db, blockerId);
        if (!rid) continue;
        const auto state = stateByRid.find(*rid);
        if (state == stateByRid.end() || state->second != "accepted") continue;
        if (scannerAncestors.contains(*rid)) continue;
        blockerRids.insert(*rid);
    }
    if (blockerRids.empty()) return false;

    for (const auto &[otherRid, otherId, otherState] : concurrentHeads) {
        const auto otherAncestors = ancestorsOf(otherRid, true);
        for (const RowId ancestor : otherAncestors) {
            if (scannerAncestors.contains(ancestor)) return false;
        }
        bool reachesBlocker = false;
        std::set<RowId> lineageVisited;
        std::vector<RowId> stack;
        stack.push_back(otherRid);
        while (!stack.empty() && !reachesBlocker) {
            const auto node = stack.back();
            stack.pop_back();
            const auto found = parentsByChild.find(node);
            if (found == parentsByChild.end()) continue;
            for (const RowId parent : found->second) {
                const auto state = stateByRid.find(parent);
                if (state == stateByRid.end()
                    || (state->second != "accepted" && state->second != "retracted"))
                    continue;
                if (blockerRids.contains(parent)) {
                    reachesBlocker = true;
                    break;
                }
                if (lineageVisited.insert(parent).second) stack.push_back(parent);
            }
        }
        if (!reachesBlocker) return false;
    }
    return true;
}

SlotRevisions observeSlot(const Database &db, AdmitCatalogue &batch, RowId file,
    const scanner::FileObservationIds &ids, std::string_view current,
    bool allowResolvedDeferral, DeferredSlots &deferredSlots)
{
    SlotRevisions revisions;
    if (!current.empty()) deferredSlots.erase(std::string(current));
    // Retract an obsolete scanner-owned slot only when the key is Accepted with no
    // concurrent heads, or when settling a slot previously deferred by competing
    // independent accepted support that was explicitly withdrawn while no rating journal is open.
    Query obsolete(db, R"(SELECT k.k,k.to_term,l.rid,i.public_id,k.state
        FROM ops_file_slot_assertion o
        JOIN link l ON l.rid=o.revision_rid JOIN link_key k ON k.k=l.k
            AND k.from_rid=o.file_rid AND k.to_rid=o.track_rid AND k.relation='file-of'
        JOIN identity i ON i.rid=l.rid JOIN link_head h ON h.k=l.k AND h.rid=l.rid
        WHERE o.file_rid=?1 AND k.to_term<>?2 AND l.state='accepted')",
        file, current);
    std::optional<bool> hasOpenJournal;
    const auto openJournal = [&] {
        if (!hasOpenJournal) {
            hasOpenJournal = Query(db, R"(SELECT 1 FROM ops_rating_intent ri
                JOIN ops_rating_publication rp ON rp.intent=ri.intent
                WHERE ri.file_rid=?1 AND rp.settled=0 LIMIT 1)", file).next();
        }
        return *hasOpenJournal;
    };
    while (obsolete.next()) {
        const auto key = obsolete.integer(0);
        const std::string old(obsolete.text(1));
        const auto scannerRid = obsolete.integer(2);
        const std::string scannerId(obsolete.text(3));
        const auto keyState = obsolete.integer(4);

        std::vector<std::tuple<RowId, std::string, std::string>> concurrent;
        Query others(db, R"(SELECT other.rid,i.public_id,support.state
            FROM link_head other JOIN link support ON support.rid=other.rid
            JOIN identity i ON i.rid=other.rid
            WHERE other.k=?1 AND other.rid<>?2)", key, scannerRid);
        while (others.next())
            concurrent.emplace_back(others.integer(0), std::string(others.text(1)), std::string(others.text(2)));

        if (keyState == static_cast<RowId>(LinkState::Accepted) && concurrent.empty()) {
            deferredSlots.erase(old);
            revisions.emplace_back(old, appendBinding(db, batch, ids, ids.file, "file-of", old,
                "retracted", scannerId));
            continue;
        }
        if (allowResolvedDeferral && keyState == static_cast<RowId>(LinkState::Accepted) && !concurrent.empty()
            && std::ranges::all_of(concurrent, [](const auto &head) { return std::get<2>(head) == "accepted"; })) {
            std::vector<std::string> blockers;
            blockers.reserve(concurrent.size());
            for (const auto &head : concurrent) blockers.push_back(std::get<1>(head));
            std::ranges::sort(blockers);
            deferredSlots[old] = DeferredSlot{scannerId, std::move(blockers)};
            continue;
        }
        if (allowResolvedDeferral && !concurrent.empty() && !openJournal()) {
            const auto deferred = deferredSlots.find(old);
            if (deferred != deferredSlots.end() && deferred->second.scanner == scannerId
                && canResolveDeferredSlot(db, key, scannerRid, deferred->second.blockers, concurrent)) {
                deferredSlots.erase(deferred);
                revisions.emplace_back(old, appendBinding(db, batch, ids, ids.file, "file-of", old,
                    "retracted", scannerId));
            }
        }
    }

    if (current.empty() || accepted(db, ids.file, "file-of", current)) return revisions;
    Query existing(db, R"(SELECT i.public_id,l.state,o.revision_rid IS NOT NULL FROM link_key k
        JOIN link_head h ON h.k=k.k JOIN link l ON l.rid=h.rid JOIN identity i ON i.rid=l.rid
        LEFT JOIN ops_file_slot_assertion o ON o.file_rid=k.from_rid AND o.track_rid=k.to_rid AND o.revision_rid=l.rid
        WHERE k.from_rid=?1 AND k.relation='file-of' AND k.to_term=?2 LIMIT 2)", file, current);
    std::string parent;
    if (existing.next()) {
        if (!existing.integer(2) || existing.text(1) != "retracted") return revisions;
        parent = existing.text(0);
        if (existing.next()) return revisions;
    }
    revisions.emplace_back(current, appendBinding(db, batch, ids, ids.file, "file-of", current, "accepted", parent));
    return revisions;
}

void keepSlotRevisions(const Database &db, RowId file, const SlotRevisions &revisions)
{
    for (const auto &[track, revision] : revisions) {
        write(db, R"(INSERT INTO ops_file_slot_assertion VALUES(?1,?2,?3)
            ON CONFLICT(file_rid,track_rid) DO UPDATE SET revision_rid=excluded.revision_rid)",
            file, *identityRow(db, track), *identityRow(db, revision));
    }
}

std::optional<scanner::FileSubjectIds> subject(const Database &db, Value &assignments,
    std::string_view key, std::string_view kind, bool observed)
{
    if (!observed) return {};
    auto id = std::string(textMember(assignments, key));
    if (id.empty()) {
        id = mint(db, kind);
        setMember(assignments, key, stringValue(id));
    }
    return scanner::FileSubjectIds{std::move(id), mint(db, "evidence")};
}

Value capturedFields(const Database &db, const Value &references, std::string_view subject, std::string_view file)
{
    const auto id = textMember(references, subject);
    if (id.empty()) return {};
    Query row(db, R"(SELECT r.body FROM identity i JOIN record r ON r.rid=i.rid
        WHERE i.public_id=?1 AND r.kind='evidence')", id);
    if (!row.next()) return {};
    auto evidence = decodeRecord(row.bytes(0));
    auto *value = editMember(evidence, "value");
    const auto *source = member(value, "source");
    if (textMember(evidence, "subject") != subject || textMember(evidence, "kind") != "private-metadata/1"
        || !source || textMember(*source, "file") != file)
        return {};
    if (auto *fields = editMember(*value, "fields")) return std::move(*fields);
    return {};
}

std::optional<std::string> recordingMbid(const Value &fields)
{
    std::optional<std::string> result;
    for (const auto &identifier : items(member(fields, "identifiers"))) {
        auto normalized = normalizeIdentifier(asText(identifier), true);
        if (!normalized || !normalized->starts_with("musicbrainz-recording:")) continue;
        if (result && *result != *normalized) return {};
        result = std::move(normalized);
    }
    return result;
}

Value streamParameters(const FileTagCapture &tags)
{
    auto fields = object();
    setMember(fields, "codec_hint", stringValue(tags.codec));
    for (const auto &[key, number] : {std::pair{"sample_rate_hz", tags.sampleRate},
             {"channels", tags.channels}, {"bit_depth", tags.bitDepth}}) {
        if (number > 0) setMember(fields, key, Value{static_cast<std::uint64_t>(number)});
    }
    return fields;
}

bool differentStreams(const Value &first, const Value &second)
{
    const auto firstCodec = textMember(first, "codec_hint"), secondCodec = textMember(second, "codec_hint");
    if (!firstCodec.empty() && !secondCodec.empty() && firstCodec != secondCodec) return true;
    for (const auto *key : {"sample_rate_hz", "channels", "bit_depth"}) {
        const auto *a = get<std::uint64_t>(member(first, key));
        const auto *b = get<std::uint64_t>(member(second, key));
        if (a && b && *a && *b && *a != *b) return true;
    }
    return false;
}

bool replacement(const Database &db, RowId file, const Query &old, const CompleteFileCapture &command,
    const Value &recording, const Value &comparison, const Value &stream, bool sameArchive, bool otherSlot)
{
    Query proof(db, R"(SELECT whole,pcm,rate,frames,file_device,file_inode FROM ops_binding_content
        WHERE file_rid=?1)", file);
    const bool hasPriorProof = proof.next();
    const bool hasWhole = hasPriorProof && !proof.null(0) && command.content && command.content->whole()
        && proof.text(0) == command.content->whole()->sha256;
    const bool comparePcm = hasPriorProof && !proof.null(1) && command.content && command.content->pcm();
    const bool samePcm = comparePcm && proof.text(1) == command.content->pcm()->sha256
        && proof.integer(2) == command.content->pcm()->sampleRate
        && static_cast<std::uint64_t>(proof.integer(3)) == command.content->pcm()->frames;
    if (comparePcm && !samePcm) return true;
    bool sameAudioProof = false;
    if (command.content && command.content->audio()
        && Query(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_binding_audio_proof'").next()) {
        Query priorAudio(db, R"(SELECT audio_basis,audio_digest,rate,frames,channels,bit_depth
            FROM ops_binding_audio_proof WHERE file_rid=?1)", file);
        if (priorAudio.next()) {
            const auto &nowAudio = *command.content->audio();
            const bool matchedAudio = priorAudio.text(0) == binding::audioBasisName(nowAudio.basis)
                && priorAudio.text(1) == nowAudio.sha256
                && priorAudio.integer(2) == nowAudio.sampleRate
                && static_cast<std::uint64_t>(priorAudio.integer(3)) == nowAudio.frames
                && priorAudio.integer(4) == nowAudio.channels
                && priorAudio.integer(5) == nowAudio.bitDepth;
            if (!matchedAudio) return true;
            sameAudioProof = true;
        }
    }
    const bool sameAudio = samePcm || sameAudioProof;

    const auto *duration = get<std::uint64_t>(member(comparison, "duration"));
    const auto measured = static_cast<std::uint64_t>(command.tags.duration);
    if (duration && *duration && measured && std::max(*duration, measured) - std::min(*duration, measured) > 50)
        return true;
    if (const auto *prior = member(comparison, "stream")) {
        if (differentStreams(*prior, stream)) return true;
    } else {
        Query legacy(db, "SELECT body FROM record WHERE rid=?1", file);
        if (legacy.next()) {
            const auto body = decodeRecord(legacy.bytes(0));
            const auto *format = member(body, "format");
            if (const auto *audio = member(format, "org.muzaiten.scanner-audio"); audio && differentStreams(*audio, stream))
                return true;
        }
    }

    const bool retired = retiredScannerBinding(db, command.target.handle.file);
    if (sameArchive) {
        const bool described = !textMember(recording, "title").empty() || recordingMbid(recording).has_value();
        return retired && !hasWhole && !(sameAudio && described);
    }
    const auto prior = capturedFields(db, decodeRecord(old.bytes(8)), old.text(1), command.target.handle.file);
    const auto oldMbid = recordingMbid(prior), newMbid = recordingMbid(recording);
    if (oldMbid && newMbid && oldMbid != newMbid) return true;
    const auto oldTitle = textMember(prior, "title"), newTitle = textMember(recording, "title");
    const bool sameMbid = oldMbid && oldMbid == newMbid;
    if (retired)
        return !hasWhole && !(sameAudio && (sameMbid || (!oldTitle.empty() && oldTitle == newTitle)));
    const bool replacedInode = hasPriorProof && !proof.null(4) && !proof.null(5)
        && (!muzaiten::fs_identity::deviceStringsMatchPersisted(proof.text(4), std::to_string(command.witness.device))
            || proof.text(5) != std::to_string(command.witness.inode));
    // The audio of a retitled FLAC file proves the song, except for silence and
    // for a file that now names another place on the release.
    const bool sameSong = samePcm || (sameAudioProof && !otherSlot
        && !binding::FileContentProof::mayBeSilentFlac(*command.content->audio(), command.target.signature.size));
    return replacedInode && !hasWhole && !sameSong && !sameMbid
        && (oldTitle != newTitle || (oldMbid && !newMbid));
}

// Whether the file is the one whose content was stored, or a rewritten copy with
// the same content. Asked before the new content takes the place of the stored one.
bool sameStoredContent(const Database &db, RowId file, const CompleteFileCapture &command)
{
    Query proof(db, "SELECT whole,pcm,rate,frames,file_device,file_inode FROM ops_binding_content WHERE file_rid=?1", file);
    if (!proof.next()) return false;
    if (!proof.null(4) && !proof.null(5)
        && muzaiten::fs_identity::deviceStringsMatchPersisted(proof.text(4), std::to_string(command.witness.device))
        && proof.text(5) == std::to_string(command.witness.inode))
        return true;
    if (!command.content) return false;
    const auto &[whole, pcm, audio] = std::tie(command.content->whole(), command.content->pcm(), command.content->audio());
    if (whole && !proof.null(0) && proof.text(0) == whole->sha256) return true;
    if (pcm && !proof.null(1) && proof.text(1) == pcm->sha256 && proof.integer(2) == pcm->sampleRate
        && static_cast<std::uint64_t>(proof.integer(3)) == pcm->frames)
        return true;
    if (!audio || !Query(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_binding_audio_proof'").next())
        return false;
    return Query(db, R"(SELECT 1 FROM ops_binding_audio_proof WHERE file_rid=?1 AND audio_basis=?2 AND audio_digest=?3
            AND rate=?4 AND frames=?5 AND channels=?6 AND bit_depth=?7)", file, binding::audioBasisName(audio->basis),
        audio->sha256, RowId(audio->sampleRate), static_cast<RowId>(audio->frames), RowId(audio->channels),
        RowId(audio->bitDepth)).next();
}

// A carried capture has no content proof. Its file is the recorded one while
// path, size and modification time agree. After an edit or a move, the stated
// recording and then the audio decide.
bool carriedReplacement(const Database &db, const Query &old, const CompleteFileCapture &command,
    std::string_view path, const Value &recording, const Value &comparison, const Value &stream)
{
    Query row(db, "SELECT r.body FROM identity i JOIN record r ON r.rid=i.rid WHERE i.public_id=?1", old.text(3));
    const auto tags = row.next() ? carriedTags(decodeRecord(row.bytes(0))) : std::nullopt;
    if (tags && tags->path == path && tags->size == command.tags.size && tags->modified == command.tags.modified)
        return false;
    if (const auto prepared = tags ? scanner::prepareFileObservation(*tags)
            : std::unexpected(scanner::FileObservationError{scanner::FileObservationError::NotCompleted})) {
        const auto before = recordingMbid(prepared->recordingFields()), now = recordingMbid(recording);
        if (before && now) return *before != *now;
    }
    const auto *duration = get<std::uint64_t>(member(comparison, "duration"));
    const auto measured = static_cast<std::uint64_t>(command.tags.duration);
    if (duration && *duration && measured && std::max(*duration, measured) - std::min(*duration, measured) > 50)
        return true;
    const auto *prior = member(comparison, "stream");
    return prior && differentStreams(*prior, stream);
}

Value::Array legacyCredits(const Database &db, const Value &references, std::string_view subject, std::string_view file)
{
    const auto fields = capturedFields(db, references, subject, file);
    const auto &prior = items(member(fields, "credits"));
    if (prior.size() > 64) return {};
    Value::Array witnesses;
    for (const auto &credit : prior) {
        const auto name = textMember(credit, "name");
        const auto artist = textMember(credit, "artist");
        if (name.empty() || prefix(artist) != "artist") return {};
        auto witness = reference(artist);
        setMember(witness, "name", stringValue(name));
        if (const auto *join = member(credit, "join")) setMember(witness, "join", stringValue(asText(*join)));
        if (prior.size() == 1) {
            const auto artistFields = capturedFields(db, references, artist, file);
            const auto &codes = items(member(artistFields, "identifiers"));
            if (codes.size() == 1) setMember(witness, "code", stringValue(asText(codes.front())));
        }
        witnesses.push_back(std::move(witness));
    }
    return witnesses;
}

std::string_view releaseSubject(const Value &references)
{
    const auto *map = get<Value::Map>(&references);
    if (!map) return {};
    for (const auto &[subject, evidence] : *map)
        if (prefix(asText(subject)) == "release") return asText(subject);
    return {};
}

constexpr std::string_view restoredFileRule = "org.muzaiten.restored-file/1";

// What the library kept about a path in a recovery point, for the recording
// that listeners rated, played and listed.
struct RestoredFile {
    RowId rid{};
    std::string file, recording, evidence;
    Value observed;
    // The evidence of this file for its recording, edition and credited artists.
    Value references = object();
};

// The latest private observation of a subject through one file. Only writers
// that this library descends from are asked.
std::pair<std::string, Value> latestObservation(const Database &db, std::string_view subject, std::string_view file)
{
    std::pair<std::string, Value> latest{{}, object()};
    std::uint64_t latestAt = 0;
    Query rows(db, R"(SELECT i.public_id,r.body FROM identity s JOIN evidence e ON e.subject_rid=s.rid
        JOIN identity i ON i.rid=e.rid JOIN record r ON r.rid=e.rid
        WHERE s.public_id=?1 AND e.kind='private-metadata/1' AND EXISTS(SELECT 1 FROM principal_trust t
            WHERE t.origin_rid=e.origin_rid AND t.basis='predecessor'))", subject);
    while (rows.next()) {
        auto body = decodeRecord(rows.bytes(1));
        const auto *at = get<std::uint64_t>(member(body, "at"));
        const auto *source = member(member(body, "value"), "source");
        if (!at || !source || textMember(*source, "file") != file || (!latest.first.empty() && *at < latestAt)) continue;
        auto *value = editMember(body, "value");
        auto *fields = editMember(*value, "fields");
        if (!fields) continue;
        latestAt = *at;
        latest = {std::string(rows.text(0)), std::move(*fields)};
    }
    return latest;
}

// The same path alone does not prove the same song. Without a checksum the
// length has to agree and the tags have to name the same recording. A song
// without a title has to have its stored size and stream.
bool sameSong(const RestoredFile &prior, const Value &fields, const FileTagCapture &tags,
    const Value &recording, const Value &stream)
{
    const auto *duration = get<std::uint64_t>(member(fields, "duration_ms"));
    const auto measured = static_cast<std::uint64_t>(tags.duration);
    if (!duration || std::max(*duration, measured) - std::min(*duration, measured) > 50) return false;
    const auto oldMbid = recordingMbid(fields), newMbid = recordingMbid(recording);
    if (oldMbid && newMbid) return oldMbid == newMbid;
    const auto oldTitle = textMember(fields, "title"), newTitle = textMember(recording, "title");
    if (!oldTitle.empty() || !newTitle.empty()) return oldTitle == newTitle;
    const auto *size = get<std::uint64_t>(member(prior.observed, "size"));
    const auto *audio = member(member(prior.observed, "format"), "org.muzaiten.scanner-audio");
    return !oldMbid && !newMbid && size && *size == static_cast<std::uint64_t>(tags.size)
        && audio && !differentStreams(*audio, stream);
}

// Finds the recordings that a restored library knows for the file at a path.
std::vector<RestoredFile> restoredFiles(const Database &db, std::string_view path, const FileTagCapture &tags,
    const Value &recording, const Value &stream)
{
    std::vector<RestoredFile> result;
    for (auto &kept : unplacedFilesAt(db, path)) {
        std::vector<std::string> targets;
        Query bound(db, R"(SELECT to_term FROM link_key WHERE from_rid=?1 AND relation='file-of' AND state=3
            AND to_term GLOB 'recording_*' LIMIT 2)", kept.rid);
        while (bound.next()) targets.emplace_back(bound.text(0));
        if (targets.size() == 1) {
            RestoredFile prior{kept.rid, std::move(kept.file), std::move(targets.front()), {}, std::move(kept.body)};
            auto [evidence, fields] = latestObservation(db, prior.recording, prior.file);
            if (!evidence.empty() && sameSong(prior, fields, tags, recording, stream)) {
                setMember(prior.references, prior.recording, stringValue(evidence));
                prior.evidence = std::move(evidence);
                result.push_back(std::move(prior));
                continue;
            }
        }
        keepUnplacedFile(db, kept.rid);
    }
    return result;
}

// Completes the references of a restored file so that its credits keep their artists.
void recallCredits(const Database &db, RestoredFile &prior, std::string_view release)
{
    const auto recall = [&](std::string_view subject) {
        if (subject.empty()) return object();
        auto [evidence, fields] = latestObservation(db, subject, prior.file);
        if (!evidence.empty()) setMember(prior.references, subject, stringValue(evidence));
        return std::move(fields);
    };
    for (const auto &fields : {recall(prior.recording), recall(release)}) {
        const auto &credits = items(member(fields, "credits"));
        // Only a single credit carries a code of its own.
        if (credits.size() == 1) recall(textMember(credits.front(), "artist"));
    }
}

// The scanned file takes the place of the restored records of its path.
void replaceRestoredFiles(const Database &db, AdmitCatalogue &batch, const scanner::FileObservationIds &ids,
    std::span<const RestoredFile> restored, std::string_view recording, std::string_view evidence,
    std::vector<std::string> &changedLocalFiles)
{
    for (const auto &prior : restored) {
        appendAdHocSameAsLink(db, batch, ids.origin, ids.at, prior.recording, recording, restoredFileRule,
            prior.evidence, evidence);
        retractFileBindings(db, batch, ids.origin, ids.at, prior.rid, prior.file);
        forgetUnplacedFile(db, prior.rid);
        changedLocalFiles.push_back(prior.file);
    }
}

auto credits(const Database &db, Value &assignments, std::string_view role,
    const scanner::PreparedFileObservation::CreditList &list, const Value &previous,
    std::string_view subject, std::string_view file)
{
    std::vector<std::optional<scanner::FileArtistIds>> result;
    if (list.unusableNames || list.credits.empty()) return result;
    if (list.credits.size() > 64) fail(CoreErrorCode::ResourceRefused, "File credit list exceeds the slot limit");
    const auto *saved = member(assignments, role);
    const auto legacy = saved ? Value::Array{} : legacyCredits(db, previous, subject, file);
    const auto &prior = saved ? items(saved) : legacy;
    std::vector<std::string> names;
    names.reserve(list.credits.size());
    for (const auto &credit : list.credits) names.push_back(credit.name);
    const bool exactList = std::ranges::equal(list.credits, prior, [](const auto &credit, const auto &witness) {
        const auto *join = get<std::string>(member(witness, "join"));
        return credit.name == textMember(witness, "name")
            && (credit.join ? join && *credit.join == *join : !join);
    });
    const auto currentCode = list.statedIdentifier.value_or("");
    const auto sameCode = [&](const auto &witness) { return textMember(witness, "code") == currentCode; };
    const Value *coded = !currentCode.empty() && std::ranges::count_if(prior, sameCode) == 1
        ? &*std::ranges::find_if(prior, sameCode) : nullptr;
    Value::Array witnesses;
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto &name = names[i];
        const auto matchName = [&](const auto &witness) { return textMember(witness, "name") == name; };
        const Value *named = nullptr;
        // Identical anonymous lists can retain their own duplicate slots.
        // Reordering or editing duplicates provides no unique assignment.
        if (exactList)
            named = &prior[i];
        else if (std::ranges::count(names, name) == 1 && std::ranges::count_if(prior, matchName) == 1)
            named = &*std::ranges::find_if(prior, matchName);
        const Value *match = named && coded && named != coded ? nullptr : named ? named : coded;
        auto code = match ? std::string(textMember(*match, "code")) : std::string();
        if (!currentCode.empty() && !code.empty() && code != currentCode) match = nullptr;
        if (!currentCode.empty()) code = currentCode;
        auto id = match ? std::string(textMember(*match, "id")) : mint(db, "artist");
        auto witness = reference(id);
        setMember(witness, "name", stringValue(name));
        if (const auto &join = list.credits[i].join)
            setMember(witness, "join", stringValue(*join));
        if (!code.empty()) setMember(witness, "code", stringValue(code));
        witnesses.push_back(std::move(witness));
        result.emplace_back(scanner::FileArtistIds{std::move(id),
            list.statedIdentifier ? mint(db, "evidence") : std::string()});
    }
    if (member(assignments, std::string(role) + '0')) {
        for (unsigned i = 0; i < 64; ++i) eraseMember(assignments, std::string(role) + std::to_string(i));
    }
    setMember(assignments, role, Value{std::move(witnesses)});
    return result;
}

}

std::map<std::string, WitnessedTrackSlot, std::less<>> witnessedFileTrackSlots(const Database &db,
    RowId file, std::string_view recording, std::optional<RowId> maxCaptureEvidenceRid)
{
    return witnessedSlots(db, file, recording, maxCaptureEvidenceRid);
}

void verifyFileRead(const Database &db, const CompleteFileCapture &command, bool verifyStoredRoot)
{
    Query root(db, "SELECT absolute_path FROM ops_file_root WHERE root=?1", command.target.scan.root);
    if (!root.next()) fail(CoreErrorCode::StaleRevision, "File read root vanished");
    std::string path(root.text(0));
    if (path != "/") path += '/';
    path += command.target.relativePath;
    if (command.witness.signature != command.target.signature || scanPathWitness(path) != command.witness)
        fail(CoreErrorCode::StaleRevision, "Media changed after tag read");
    if (command.content && command.rootIdentity && *command.rootIdentity != command.content->root())
        fail(CoreErrorCode::Rejected, "File root identity disagrees with content proof");
    if (command.content && !command.content->verifyLocation(root.text(0), command.target.relativePath))
        fail(CoreErrorCode::StaleRevision, "Media scan root or locator changed after content proof");
    if (!command.content && command.rootIdentity
        && !verifyAnchoredLocation(root.text(0), command.target.relativePath,
            std::to_string(command.rootIdentity->device), std::to_string(command.rootIdentity->inode), command.witness))
        fail(CoreErrorCode::StaleRevision, "Media scan root or locator changed after capture");
    if (!command.content && !command.rootIdentity && verifyStoredRoot) {
        Query stored(db, R"(SELECT w.root_device,w.root_inode FROM identity i
            JOIN ops_file_placement p ON p.file_rid=i.rid
            JOIN ops_binding_content w ON w.file_rid=p.file_rid AND w.version=p.version
            WHERE i.public_id=?1 AND p.pending=0 AND w.root_device IS NOT NULL AND w.root_inode IS NOT NULL)",
            command.target.handle.file);
        if (stored.next() && !verifyAnchoredLocation(root.text(0), command.target.relativePath,
                stored.text(0), stored.text(1), command.witness, /*allowPersistedAnonymousRoot=*/true))
            fail(CoreErrorCode::StaleRevision, "Media scan root or locator changed after capture");
    }
}

FileCaptureAdmission admitFileCapture(const Database &db, const CompleteFileCapture &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit, CaptureRecordingPolicy recordingPolicy,
    const CaptureReconcileTarget *reconcile)
{
    if (recordingPolicy == CaptureRecordingPolicy::Reconcile && (!reconcile || reconcile->recording.empty()))
        fail(CoreErrorCode::Rejected, "Capture reconciliation requires its authorized recording");
    commit.changedReleases.emplace();
    const auto &target = command.target;
    const auto file = locate(db, target);
    verifyFileRead(db, command);
    const auto &tags = command.tags;
    if (tags.path != file.path
        || tags.size != target.signature.size || tags.modified != target.signature.mtimeSeconds || tags.archive.empty() || tags.duration < 0)
        fail(CoreErrorCode::Rejected, "Capture does not describe the selected file");
    const auto prepared = scanner::prepareFileObservation(tags);
    if (!prepared) fail(CoreErrorCode::Rejected, "Invalid completed file observation");

    Query old(db, R"(SELECT assignments,recording,track,evidence,archive,archive_size,comparable,observed_at,subject_evidence
        FROM ops_file_capture WHERE file_rid=?1)", file.rid);
    const bool held = old.next();
    const auto priorComparison = held ? decodeRecord(old.bytes(6)) : object();
    auto stream = streamParameters(tags);
    const bool carried = held && old.integer(7) == carriedCapture;
    const bool sameArchive = held && !carried && std::ranges::equal(old.bytes(4), bytes(tags.archive))
        && old.integer(5) == tags.archiveSize;
    const auto oldTrack = held && !old.null(2) ? std::optional<std::string_view>(old.text(2)) : std::nullopt;
    const bool reconciling = recordingPolicy == CaptureRecordingPolicy::Reconcile;
    const auto targetTrack = reconciling && reconcile->track
        ? std::optional<std::string_view>(*reconcile->track) : std::nullopt;
    const auto oldEvidenceRid = held ? identityRow(db, old.text(3)) : std::nullopt;
    const bool postAuthCapture = reconciling && reconcile->evidenceRid
        && (!oldEvidenceRid || *oldEvidenceRid > *reconcile->evidenceRid);
    const bool reconcileDiffers = reconciling
        && (!held || old.text(1) != reconcile->recording || oldTrack != targetTrack || postAuthCapture);
    auto oldAssigned = held ? decodeRecord(old.bytes(0)) : object();
    const auto &place = prepared->releasePosition();
    const bool otherSlot = oldTrack && place && textMember(oldAssigned,
        "track/" + std::to_string(place->medium) + "/" + std::to_string(place->track)) != *oldTrack;
    const bool detached = held && (reconcileDiffers
        || (recordingPolicy == CaptureRecordingPolicy::Automatic
            && (carried
                ? carriedReplacement(db, old, command, file.path, prepared->recordingFields(), priorComparison, stream)
                : replacement(db, file.rid, old, command, prepared->recordingFields(), priorComparison, stream, sameArchive,
                    otherSlot))));
    const bool retained = held && !detached;
    // A move belongs to the content it was proven with. Once other content has
    // taken the place of that, the same content seen again proves nothing.
    const bool sameContent = retained && recordingPolicy == CaptureRecordingPolicy::Automatic
        && sameStoredContent(db, file.rid, command);
    const bool keepsMoves = sameContent && bindingMovesHold(db, file.rid, old.text(3));
    // Without a digest the next capture could not tell that the content is another one.
    if (retained && recordingPolicy == CaptureRecordingPolicy::Automatic && !sameContent
        && !(command.content && (command.content->whole() || command.content->audio())))
        dropBindingMoves(db, file.rid, old.text(3));
    auto oldAssignments = std::move(oldAssigned);
    auto retractedRecordings = loadRetractedRecordings(oldAssignments);
    auto discardedEvidence = loadDiscardedEvidence(oldAssignments);
    auto assignments = retained ? std::move(oldAssignments) : object();
    auto deferredSlots = retained ? loadDeferredSlots(assignments) : DeferredSlots{};
    auto comparable = object();
    setMember(comparable, "duration", Value{static_cast<std::uint64_t>(tags.duration)});
    setMember(comparable, "stream", std::move(stream));
    const auto comparison = encodeRecord(comparable);
    auto restored = restoredFiles(db, file.path, tags, prepared->recordingFields(), *member(comparable, "stream"));
    const auto installation = readInstallation(db);
    std::int64_t at = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    if (held) at = std::max(at, static_cast<std::int64_t>(old.integer(7)) + 1);
    scanner::FileObservationIds ids;
    ids.file = target.handle.file;
    ids.origin = installation.writerOrigin;
    ids.at = at;
    const auto &signature = target.signature;
    const auto version = settle(db, file.rid, target.handle.version);
    write(db, "DELETE FROM ops_file_failure WHERE file_rid=?1", file.rid);
    write(db, "DELETE FROM ops_binding_failed WHERE file_rid=?1", file.rid);
    wakeBindingRoot(db, target.scan.root);
    const auto *priorDuration = get<std::uint64_t>(member(priorComparison, "duration"));
    if (retained && sameArchive && priorDuration && *priorDuration == static_cast<std::uint64_t>(tags.duration)) {
        commit.frontier = installation.frontier;
        AdmitCatalogue batch;
        batch.origin = ids.origin;
        const auto recording = observeRecording(db, batch, file.rid, ids, old.text(1), reconciling, retractedRecordings);
        SlotRevisions observedSlots;
        if (!old.null(2) && (prepared->releasePosition() || reconciling))
            observedSlots = observeSlot(db, batch, file.rid, ids, old.text(2), !reconciling, deferredSlots);
        std::vector<std::string> retiredAdHoc;
        if (const auto retired = retireAdHocFileAtPath(db, batch, ids.origin, ids.at, file.path, retiredAdHoc)) {
            binding::AdHocContentProof currentProof;
            if (command.content) {
                if (command.content->whole()) currentProof.whole = command.content->whole()->sha256;
                currentProof.audio = command.content->audio();
            } else if (const auto observedProof = binding::readAdHocContentProof(file.path, command.witness)) {
                currentProof = *observedProof;
            }
            if (scanWitnessMatchesPersisted(retired->witness, command.witness)
                || adHocContentMatches(*retired, currentProof, tags.duration, file.path)) {
                appendAdHocSameAsLink(db, batch, ids.origin, ids.at, retired->recording, old.text(1),
                    binding::adHocPromotionRule, retired->evidence, old.text(3));
            }
        }
        replaceRestoredFiles(db, batch, ids, restored, old.text(1), old.text(3), retiredAdHoc);
        if (!batch.records.empty()) {
            commit = acceptBatch(db, batch, cancelled);
            keepRecordingRevision(db, file.rid, recording);
            keepSlotRevisions(db, file.rid, observedSlots);
        }
        for (auto &id : retiredAdHoc) commit.changedLocalFiles.push_back(std::move(id));
        storeDeferredSlots(db, file.rid, assignments, deferredSlots);
        storeDiscardedEvidence(db, assignments, discardedEvidence);
        const auto updatedAssignments = encodeRecord(assignments);
        if (updatedAssignments.size() > 256 * 1024)
            fail(CoreErrorCode::ResourceRefused, "File assignments exceed the byte limit");
        write(db, R"(UPDATE ops_file_capture SET version=?2,byte_size=?3,mtime_seconds=?4,mtime_nanoseconds=?5,
            assignments=?6,comparable=?7 WHERE file_rid=?1)", file.rid, version, signature.size, signature.mtimeSeconds,
            *signature.mtimeNanoseconds, ByteView(updatedAssignments), ByteView(comparison));
        if (Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_file_summary'").next()) {
            Query bumpSummary(db, "UPDATE ops_file_summary SET version=?2 WHERE file_rid=?1", file.rid, version);
            bumpSummary.next();
            if (bumpSummary.changes() == 0) {
                upsertFileSummary(db, file.rid, version, file.path, tags.duration,
                    bytes(tags.archive), tags.archiveSize);
            }
        }
        saveBindingContent(db, file.rid, version, command);
        if (keepsMoves) advanceBindingMoves(db, file.rid, old.text(3), old.text(3));
        queueBindingFile(db, target.handle.file);
        commit.changedLocalFiles.push_back(target.handle.file);
        return {{target.handle.file, version}, std::string(old.text(1)), std::string(old.text(3))};
    }

    const RestoredFile *recalled = nullptr;
    const auto &position = prepared->releasePosition();
    const auto slotKey = position ? "/" + std::to_string(position->medium) + "/" + std::to_string(position->track) : "";
    if (reconcileDiffers) {
        setMember(assignments, "recording", stringValue(reconcile->recording));
        if (reconcile->release)
            setMember(assignments, "release" + slotKey, stringValue(*reconcile->release));
        if (reconcile->track && position) {
            setMember(assignments, "track" + slotKey, stringValue(*reconcile->track));
            if (!member(assignments, "release" + slotKey)) {
                Query owner(db, R"(SELECT r.public_id FROM identity t JOIN track tr ON tr.track_rid=t.rid
                    JOIN identity r ON r.rid=tr.release_rid WHERE t.public_id=?1)", *reconcile->track);
                if (owner.next())
                    setMember(assignments, "release" + slotKey, stringValue(owner.text(0)));
            }
        }
        if (reconcile->releaseGroup)
            setMember(assignments, "group", stringValue(*reconcile->releaseGroup));
        if (reconcile->work)
            setMember(assignments, "work", stringValue(*reconcile->work));
    } else {
        const auto exact = !held && position ? exactSlot(db, file.rid, file.path, *position) : std::nullopt;
        if (exact) {
            setMember(assignments, "recording", stringValue(exact->recording));
            setMember(assignments, "release" + slotKey, stringValue(exact->edition));
            setMember(assignments, "track" + slotKey, stringValue(exact->track));
        } else if (!held && !restored.empty()) {
            auto &prior = restored.front();
            setMember(assignments, "recording", stringValue(prior.recording));
            auto slot = position ? exactSlot(db, prior.rid, file.path, *position) : std::nullopt;
            if (slot && slot->recording != prior.recording) slot.reset();
            if (slot) {
                setMember(assignments, "release" + slotKey, stringValue(slot->edition));
                setMember(assignments, "track" + slotKey, stringValue(slot->track));
            }
            recallCredits(db, prior, slot ? std::string_view(slot->edition) : std::string_view());
            recalled = &prior;
        }
    }
    if (reconciling) {
        // Recover every unambiguously witnessed position-to-track and
        // position-to-release assignment recorded up to the authorized capture
        // (excluding intervening captures discarded by reconciliation) so
        // restoring a previously observed disc or track position after
        // reconciliation reuses its original identities without importing
        // discarded post-authorization captures.
        for (const auto &[heldKey, slot] : witnessedSlots(db, file.rid, reconcile->recording, reconcile->evidenceRid)) {
            if (reconcileDiffers || !member(assignments, "release" + heldKey))
                setMember(assignments, "release" + heldKey, stringValue(slot.release));
            if (reconcileDiffers || !member(assignments, "track" + heldKey))
                setMember(assignments, "track" + heldKey, stringValue(slot.track));
        }
        if (reconcile->track) {
            if (const auto heldSlot = heldTrackSlot(db, *reconcile->track)) {
                const auto heldKey = "/" + std::to_string(heldSlot->position.medium)
                    + "/" + std::to_string(heldSlot->position.track);
                if (reconcileDiffers || !member(assignments, "release" + heldKey))
                    setMember(assignments, "release" + heldKey, stringValue(heldSlot->release));
                if (reconcileDiffers || !member(assignments, "track" + heldKey))
                    setMember(assignments, "track" + heldKey, stringValue(*reconcile->track));
            }
        }
    }
    ids.recording = *subject(db, assignments, "recording", "recording", true);
    ids.release = subject(db, assignments, "release" + slotKey, "release", prepared->releaseFields().has_value());
    ids.releaseTrack = subject(db, assignments, "track" + slotKey, "track", prepared->trackFields().has_value());
    ids.releaseGroup = subject(db, assignments, "group", "release_group", prepared->releaseGroupFields().has_value());
    ids.work = subject(db, assignments, "work", "work", prepared->workFields().has_value());
    const auto previous = retained ? decodeRecord(old.bytes(8))
        : reconcileDiffers ? decodeRecord(encodeRecord(reconcile->subjectEvidence))
        : recalled ? decodeRecord(encodeRecord(recalled->references))
        : object();
    const std::string_view previousFile = recalled ? recalled->file : ids.file;
    ids.performers = credits(db, assignments, "performer", prepared->performers(), previous,
        ids.recording.subject, previousFile);
    if (ids.release)
        ids.albumArtists = credits(db, assignments, "albumArtist", prepared->albumArtists(), previous,
            releaseSubject(previous), previousFile);

    auto batch = prepared->materialize(ids);
    if (!batch) fail(CoreErrorCode::Rejected, "Unable to materialize checked file capture");
    if ((ids.releaseTrack && Query(db, R"(SELECT 1 FROM identity i JOIN track t ON t.track_rid=i.rid
            WHERE i.public_id=?1)", ids.releaseTrack->subject).next())
        || (ids.release && Query(db, R"(SELECT 1 FROM identity i JOIN track t ON t.release_rid=i.rid
            WHERE i.public_id=?1 LIMIT 1)", ids.release->subject).next())) {
        // Held track ownership establishes the layout. A fragment cannot
        // supply a competing release body or append to an existing edition.
        std::erase_if(batch->records, [](const auto &record) { return record.kind == RecordKind::Release; });
    }
    const bool changedRecording = detached && old.text(1) != ids.recording.subject;
    const auto retractedRecordingRevision = changedRecording
        ? retractRecording(db, *batch, file.rid, ids, old.text(1))
        : std::string{};
    const auto recordingRevision = observeRecording(db, *batch, file.rid, ids, ids.recording.subject,
        reconciling, retractedRecordings);
    const std::string_view desiredSlot = ids.releaseTrack
        ? std::string_view(ids.releaseTrack->subject)
        : (reconciling && reconcile->track ? std::string_view(*reconcile->track) : std::string_view{});
    SlotRevisions slotRevisions;
    if (detached || !desiredSlot.empty())
        slotRevisions = observeSlot(db, *batch, file.rid, ids, desiredSlot, retained && !reconciling, deferredSlots);
    if (ids.releaseTrack)
        bindSource(db, *batch, ids, ids.releaseTrack->subject, "plays-recording", ids.recording.subject);
    std::vector<std::string> retiredAdHoc;
    if (const auto retired = retireAdHocFileAtPath(db, *batch, ids.origin, ids.at, file.path, retiredAdHoc)) {
        binding::AdHocContentProof currentProof;
        if (command.content) {
            if (command.content->whole()) currentProof.whole = command.content->whole()->sha256;
            currentProof.audio = command.content->audio();
        } else if (const auto observedProof = binding::readAdHocContentProof(file.path, command.witness)) {
            currentProof = *observedProof;
        }
        if (scanWitnessMatchesPersisted(retired->witness, command.witness)
            || adHocContentMatches(*retired, currentProof, tags.duration, file.path)) {
            appendAdHocSameAsLink(db, *batch, ids.origin, ids.at, retired->recording, ids.recording.subject,
                binding::adHocPromotionRule, retired->evidence, ids.recording.evidence);
        }
    }
    replaceRestoredFiles(db, *batch, ids, restored, ids.recording.subject, ids.recording.evidence, retiredAdHoc);
    auto evidenceBySubject = object();
    for (const auto &record : batch->records) {
        if (record.kind == RecordKind::Evidence) {
            const auto body = decodeRecord(record.body);
            setMember(evidenceBySubject, textMember(body, "subject"), stringValue(textMember(body, "id")));
        }
    }
    commit = acceptBatch(db, *batch, cancelled);
    for (auto &id : retiredAdHoc) commit.changedLocalFiles.push_back(std::move(id));
    if (!retractedRecordingRevision.empty())
        retractedRecordings[std::string(old.text(1))] = retractedRecordingRevision;
    if (!recordingRevision.empty()) {
        retractedRecordings.erase(ids.recording.subject);
        keepRecordingRevision(db, file.rid, recordingRevision);
    } else if (changedRecording) {
        write(db, "DELETE FROM ops_binding_scan_recording WHERE file_rid=?1", file.rid);
    }
    storeRetractedRecordings(db, file.rid, assignments, retractedRecordings);
    keepSlotRevisions(db, file.rid, slotRevisions);
    storeDeferredSlots(db, file.rid, assignments, deferredSlots);
    if (postAuthCapture && reconcile && reconcile->evidenceRid) {
        if (const auto authEvidenceId = publicId(db, *reconcile->evidenceRid); !authEvidenceId.empty())
            discardedEvidence.emplace_back(authEvidenceId, ids.recording.evidence);
    }
    storeDiscardedEvidence(db, assignments, discardedEvidence);
    // Missing or ambiguous position metadata does not retract an accepted
    // binding. A new witnessed position supplies the next local slot.
    auto slot = !desiredSlot.empty() ? std::optional<std::string>(desiredSlot) : std::nullopt;
    if (!slot && retained && !old.null(2)) slot = std::string(old.text(2));
    const auto assigned = encodeRecord(assignments);
    if (assigned.size() > 256 * 1024) fail(CoreErrorCode::ResourceRefused, "File assignments exceed the byte limit");
    const auto references = encodeRecord(evidenceBySubject);
    write(db, R"(INSERT INTO ops_file_capture VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14)
        ON CONFLICT(file_rid) DO UPDATE SET version=excluded.version,byte_size=excluded.byte_size,
        mtime_seconds=excluded.mtime_seconds,mtime_nanoseconds=excluded.mtime_nanoseconds,
        recording=excluded.recording,track=excluded.track,assignments=excluded.assignments,evidence=excluded.evidence,
        archive=excluded.archive,archive_size=excluded.archive_size,comparable=excluded.comparable,
        subject_evidence=excluded.subject_evidence,observed_at=excluded.observed_at)",
        file.rid, version, signature.size, signature.mtimeSeconds, *signature.mtimeNanoseconds,
        ids.recording.subject, slot, ByteView(assigned), ids.recording.evidence,
        bytes(tags.archive), tags.archiveSize, ByteView(comparison), ByteView(references), ids.at);
    upsertFileSummary(db, file.rid, version, file.path, tags.duration,
        bytes(tags.archive), tags.archiveSize);
    saveBindingContent(db, file.rid, version, command);
    if (keepsMoves) advanceBindingMoves(db, file.rid, old.text(3), ids.recording.evidence);
    indexBindingCapture(db, file.rid);
    commit.changedLocalFiles.push_back(target.handle.file);
    return {{target.handle.file, version}, ids.recording.subject, ids.recording.evidence};
}

void deferFileCapture(const Database &db, const DeferFileCapture &command)
{
    const auto &target = command.target;
    const auto file = locate(db, target);
    const auto version = settle(db, file.rid, target.handle.version);
    // A failed read says nothing against a carried file that equals its record.
    if (Query(db, R"(SELECT 1 FROM ops_file_capture c JOIN ops_file_placement p ON p.file_rid=c.file_rid
            WHERE c.file_rid=?1 AND c.observed_at=0 AND c.byte_size=p.byte_size AND c.mtime_seconds=p.mtime_seconds)",
            file.rid).next())
        return;
    write(db, R"(INSERT INTO ops_file_failure VALUES(?1,?2)
        ON CONFLICT(file_rid) DO UPDATE SET version=excluded.version)", file.rid, version);
    write(db, "INSERT OR IGNORE INTO ops_binding_failed VALUES(?1,?2)", file.rid, target.scan.root);
}

std::optional<RowId> finishFileScan(const Database &db, const FinishFileScan &command)
{
    checkEpoch(db, command.scan);
    if (command.availability != ScanRootAvailability::Unobserved
        && command.succeeded != (command.availability == ScanRootAvailability::Available))
        fail(CoreErrorCode::Rejected, "Inconsistent scan root availability");
    recordBindingWalk(db, command);
    write(db, R"(INSERT INTO ops_file_scan_result VALUES(?1,?2,?3,?4)
        ON CONFLICT(root) DO UPDATE SET epoch=excluded.epoch,at=excluded.at,succeeded=excluded.succeeded)",
        command.scan.root, command.scan.epoch,
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count(),
        RowId(command.succeeded));
    switch (command.availability) {
    case ScanRootAvailability::Unobserved:
        return {};
    case ScanRootAvailability::Available:
        write(db, "DELETE FROM ops_file_root_unavailable WHERE root=?1", command.scan.root);
        break;
    case ScanRootAvailability::Unavailable:
        // Carried files are compared with their storage on use, so they serve
        // again as soon as the folder is back.
        write(db, R"(INSERT OR IGNORE INTO ops_file_root_unavailable SELECT ?1 WHERE NOT EXISTS (
            SELECT 1 FROM ops_file_placement p JOIN ops_file_capture c ON c.file_rid=p.file_rid
            WHERE p.root=?1 AND p.present=1 AND c.observed_at=0))", command.scan.root);
        break;
    default:
        fail(CoreErrorCode::Rejected, "Invalid scan root availability");
    }
    return sqlite3_changes(db.get()) ? std::optional(command.scan.root) : std::nullopt;
}

namespace {

struct LegacyFile {
    RowId file = 0, binding = 0;
    std::string fileId, recording, root, relative;
    FileTagCapture tags;
};

// The outermost enabled root that contains the path. The scan of all folders
// walks that one and none inside it.
std::string_view enabledRoot(std::span<const std::string> roots, std::string_view path)
{
    std::string_view best;
    for (const auto &root : roots)
        if ((best.empty() || root.size() < best.size()) && path.starts_with(root == "/" ? root : root + '/')) best = root;
    return best;
}

struct PlacedFile {
    RowId file;
    bool carried;
};

// The placement of an absolute path under any root.
std::optional<PlacedFile> placedAt(const Database &db, std::string_view path)
{
    for (auto slash = path.rfind('/'); slash != path.npos; slash = slash ? path.rfind('/', slash - 1) : path.npos) {
        Query row(db, R"(SELECT p.file_rid,c.observed_at IS 0 FROM ops_file_root r JOIN ops_file_placement p ON p.root=r.root
            LEFT JOIN ops_file_capture c ON c.file_rid=p.file_rid WHERE r.absolute_path=?1 AND p.relative_path=?2)",
            path.substr(0, slash ? slash : 1), path.substr(slash + 1));
        if (row.next()) return PlacedFile{row.integer(0), row.integer(1) != 0};
    }
    return {};
}

std::optional<LegacyFile> legacyFile(const Database &db, std::span<const std::string> roots, const Value &evidence)
{
    const auto *columns = member(member(evidence, "value"), "columns");
    const auto path = columns ? textMember(*columns, "path") : std::string_view{};
    const auto root = enabledRoot(roots, path);
    if (root.empty() || path.size() > maxScanPathBytes || placedAt(db, path)) return {};
    auto tags = carriedTags(evidence);
    if (!tags) return {};
    LegacyFile result;
    result.root = root;
    result.relative = tags->path.substr(root.size() + (root == "/" ? 0 : 1));
    result.recording = textMember(evidence, "subject");
    checkScanPath(result.relative, false);
    const auto recording = identityRow(db, result.recording);
    if (!recording) return {};
    // An undisputed adoption leaves one accepted head on the file and recording.
    Query held(db, R"(SELECT k.from_rid,i.public_id,h.rid,l.state FROM link_key k
        JOIN ops_file_locator at ON at.file_rid=k.from_rid AND at.native_path=?2
        JOIN identity i ON i.rid=k.from_rid
        JOIN link_head h ON h.k=k.k JOIN link l ON l.rid=h.rid
        WHERE k.to_rid=?1 AND k.relation='file-of' AND k.state=3 AND k.negative=0
          AND NOT EXISTS (SELECT 1 FROM ops_file_placement p WHERE p.file_rid=k.from_rid)
          AND NOT EXISTS (SELECT 1 FROM ops_binding_restore b WHERE b.file_rid=k.from_rid)
          AND NOT EXISTS (SELECT 1 FROM ops_adhoc_file a WHERE a.native_path=?2) LIMIT 2)", *recording, tags->path);
    if (!held.next() || held.text(3) != "accepted") return {};
    result.file = held.integer(0);
    result.fileId = held.text(1);
    result.binding = held.integer(2);
    if (held.next()) return {};
    if (Query(db, R"(SELECT 1 FROM link_key WHERE from_rid=?1 AND relation='file-of' AND to_rid<>?2
            AND state IN (3,4))", result.file, *recording).next())
        return {};
    result.tags = std::move(*tags);
    return result;
}

RowId placeRoot(const Database &db, const std::string &root)
{
    if (const auto held = findFileRoot(db, root)) return held->root;
    write(db, "INSERT INTO ops_file_root(absolute_path,epoch) VALUES(?1,1)", root);
    return db.inserted();
}

void placeLegacyFile(const Database &db, const LegacyFile &file, std::string_view evidence)
{
    const auto &tags = file.tags;
    write(db, R"(INSERT INTO ops_file_placement(root,relative_path,file_rid,version,
        byte_size,mtime_seconds,mtime_nanoseconds,present,pending) VALUES(?1,?2,?3,1,?4,?5,NULL,1,0))",
        placeRoot(db, file.root), file.relative, file.file, tags.size, tags.modified);
    auto assignments = object();
    setMember(assignments, "recording", stringValue(file.recording));
    auto comparable = object();
    setMember(comparable, "duration", Value{static_cast<std::uint64_t>(tags.duration)});
    setMember(comparable, "stream", streamParameters(tags));
    auto subjects = object();
    setMember(subjects, file.recording, stringValue(evidence));
    const auto assigned = encodeRecord(assignments), comparison = encodeRecord(comparable),
        references = encodeRecord(subjects);
    write(db, "INSERT INTO ops_file_capture VALUES(?1,1,?2,?3,0,?4,NULL,?5,?6,?7,?8,?9,?10,?11)",
        file.file, tags.size, tags.modified, file.recording, ByteView(assigned), evidence,
        bytes(tags.archive), tags.archiveSize, ByteView(comparison), ByteView(references), carriedCapture);
    upsertFileSummary(db, file.file, 1, tags.path, tags.duration, bytes(tags.archive), tags.archiveSize);
    // A scan that finds another song in this file withdraws the adopted link.
    keepRecordingRevision(db, file.file, publicId(db, file.binding));
}

}

std::optional<FileTagCapture> carriedTags(const Value &evidence)
{
    const auto *value = member(evidence, "value");
    const auto *columns = value && textMember(*value, "table") == "library.tracks" ? member(*value, "columns") : nullptr;
    if (!columns) return {};
    const auto number = [&](std::string_view key) -> std::int64_t {
        const auto *item = get<std::uint64_t>(member(*columns, key));
        return item && *item <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
            ? static_cast<std::int64_t>(*item) : 0;
    };
    const auto small = [&](std::string_view key) {
        return static_cast<int>(std::min<std::int64_t>(number(key), std::numeric_limits<int>::max()));
    };
    FileTagCapture tags;
    tags.path = textMember(*columns, "path");
    tags.codec = textMember(*columns, "codec");
    tags.size = number("file_size");
    tags.duration = number("duration_ms");
    tags.bitrate = small("bitrate_kbps");
    tags.sampleRate = small("sample_rate_hz");
    tags.channels = small("channels");
    tags.bitDepth = small("bit_depth");
    const auto *modified = get<std::uint64_t>(member(*columns, "file_mtime"));
    if (!modified || *modified > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
        || !tags.path.starts_with('/') || tags.size <= 0 || number("metadata_scanned") != 1
        || number("missing") != 0 || !textMember(*columns, "scan_error").empty())
        return {};
    tags.modified = static_cast<std::int64_t>(*modified);

    MetadataBlob::FullMetadata metadata;
    metadata.bitrateKbps = tags.bitrate;
    metadata.sampleRateHz = tags.sampleRate;
    metadata.channels = tags.channels;
    metadata.bitDepth = tags.bitDepth;
    metadata.codec = tags.codec;
    // The older library fills an absent name with one of these labels.
    const auto unknown = [](std::string_view text) { return text == "[unknown artist]" || text == "[unknown album]"; };
    for (const auto &[key, tag] : {std::pair{"title", "TITLE"}, {"artist_name", "ARTIST"}, {"album_title", "ALBUM"},
             {"album_artist_name", "ALBUMARTIST"}, {"date", "DATE"}, {"original_date", "ORIGINALDATE"},
             {"musicbrainz_recording_id", "MUSICBRAINZ_TRACKID"}, {"musicbrainz_release_id", "MUSICBRAINZ_ALBUMID"},
             {"musicbrainz_track_id", "MUSICBRAINZ_RELEASETRACKID"},
             {"musicbrainz_release_group_id", "MUSICBRAINZ_RELEASEGROUPID"}}) {
        const auto text = textMember(*columns, key);
        if (!text.empty() && !unknown(text)) metadata.tags[tag].emplace_back(text);
    }
    for (const auto &[key, tag] : {std::pair{"track_number", "TRACKNUMBER"}, {"disc_number", "DISCNUMBER"}})
        if (const auto position = number(key)) metadata.tags[tag].push_back(std::to_string(position));
    for (const auto &[key, tag] : {std::pair{"genre_tags", "GENRE"}, {"media_tags", "MEDIA"}})
        for (const auto &item : items(member(*columns, key)))
            if (const auto text = asText(item); !text.empty()) metadata.tags[tag].emplace_back(text);
    if (const auto *rating = get<std::uint64_t>(member(*columns, "rating_0_100")); rating && *rating <= 100) {
        metadata.tags["RATING"] = {std::to_string(*rating)};
        if (MetadataBlob::summarizeCaptured(metadata, {}).rating0To100 != static_cast<int>(*rating))
            metadata.tags.erase("RATING");
    }
    auto archive = MetadataBlob::encode(metadata);
    tags.archive = std::move(archive.data);
    tags.archiveSize = archive.rawSize;
    if (tags.archive.empty()) return {};
    return tags;
}

std::vector<std::string> legacyFilesToCarry(const Database &db, std::span<const std::string> enabledRoots,
    const std::function<bool()> &cancelled)
{
    std::vector<std::string> result;
    if (enabledRoots.empty()) return result;
    Query rows(db, R"(SELECT i.public_id,r.body FROM principal_trust t
        JOIN evidence e ON e.origin_rid=t.origin_rid AND e.kind=?1
        JOIN identity i ON i.rid=e.rid JOIN record r ON r.rid=e.rid
        WHERE t.basis='predecessor' AND NOT EXISTS (
            SELECT 1 FROM link_key k JOIN ops_file_placement p ON p.file_rid=k.from_rid
            WHERE k.to_rid=e.subject_rid AND k.relation='file-of' AND k.state=3))", legacyLibraryRowKind);
    while (rows.next()) {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Reading older library files was cancelled");
        if (legacyFile(db, enabledRoots, decodeRecord(rows.bytes(1)))) result.emplace_back(rows.text(0));
    }
    return result;
}

std::vector<std::string> carryLegacyFiles(const Database &db, const CarryLegacyFiles &command,
    const std::function<bool()> &cancelled)
{
    if (command.evidence.size() > CarryLegacyFiles::maxBatchSize)
        fail(CoreErrorCode::ResourceRefused, "Too many older library files in one batch");
    for (const auto &root : command.enabledRoots) checkScanPath(root, true);
    std::vector<std::string> placed;
    for (const auto &id : command.evidence) {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Carrying older library files was cancelled");
        Query row(db, R"(SELECT r.body FROM identity i JOIN evidence e ON e.rid=i.rid JOIN record r ON r.rid=e.rid
            JOIN principal_trust t ON t.origin_rid=e.origin_rid AND t.basis='predecessor'
            WHERE i.public_id=?1 AND e.kind=?2)", id, legacyLibraryRowKind);
        if (!row.next()) fail(CoreErrorCode::Rejected, "Only an adopted older library can carry its files");
        const auto file = legacyFile(db, command.enabledRoots, decodeRecord(row.bytes(0)));
        if (!file) continue;
        placeLegacyFile(db, *file, id);
        write(db, "DELETE FROM ops_file_root_unavailable WHERE root IN (SELECT root FROM ops_file_root WHERE absolute_path=?1)",
            file->root);
        placed.push_back(file->fileId);
    }
    return placed;
}

bool carryLegacyFileAt(const Database &db, std::string_view root, std::string_view path)
{
    if (const auto held = placedAt(db, path)) {
        if (!held->carried) return false;
        write(db, "UPDATE ops_file_placement SET root=?2,relative_path=?3 WHERE file_rid=?1", held->file,
            placeRoot(db, std::string(root)), path.substr(root.size() + (root == "/" ? 0 : 1)));
        return true;
    }
    Query rows(db, R"(SELECT i.public_id,r.body FROM ops_file_locator at
        JOIN link_key k ON k.from_rid=at.file_rid AND k.relation='file-of' AND k.state=3
        JOIN evidence e ON e.subject_rid=k.to_rid AND e.kind=?2
        JOIN principal_trust t ON t.origin_rid=e.origin_rid AND t.basis='predecessor'
        JOIN identity i ON i.rid=e.rid JOIN record r ON r.rid=e.rid
        WHERE at.native_path=?1 AND NOT EXISTS (SELECT 1 FROM ops_file_placement p WHERE p.file_rid=at.file_rid))",
        path, legacyLibraryRowKind);
    const std::array roots{std::string(root)};
    while (rows.next()) {
        const auto file = legacyFile(db, roots, decodeRecord(rows.bytes(1)));
        if (!file || file->tags.path != path) continue;
        placeLegacyFile(db, *file, rows.text(0));
        return true;
    }
    return false;
}

}
