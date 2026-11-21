#include "domain/FileCapturesSql.h"

#include "core/ScanReadWitness.h"
#include "core/Track.h"
#include "domain/CoreViewsInternal.h"
#include "domain/FilePlacementsSql.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "scanner/FileTagObservation.h"

#include <QDateTime>

#include <algorithm>
#include <limits>

namespace muzaiten::domain {

FileTagCapture::FileTagCapture(const Track &completed)
    : path(completed.path), codec(completed.codec), size(completed.fileSize), modified(completed.fileMtime),
      duration(completed.durationMs), bitrate(completed.bitrateKbps), sampleRate(completed.sampleRateHz),
      channels(completed.channels), bitDepth(completed.bitDepth), archive(completed.fullMetadataBlob),
      archiveSize(completed.fullMetadataRawSize)
{
}

}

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

ByteView bytes(const QByteArray &array)
{
    return {reinterpret_cast<const std::uint8_t *>(array.constData()), static_cast<std::size_t>(array.size())};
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

void bindSource(const Database &db, AdmitCatalogue &batch, const scanner::FileObservationIds &ids,
    std::string_view from, std::string_view relation, std::string_view to)
{
    if (accepted(db, from, relation, to)) return;
    auto link = reference(mint(db, "link"));
    for (const auto &[key, value] : {std::pair{"origin", std::string_view(ids.origin)},
             {"from", from}, {"relation", relation}, {"to", to}, {"state", std::string_view("accepted")}})
        setMember(link, key, stringValue(value));
    setMember(link, "at", Value{static_cast<std::uint64_t>(ids.at)});
    setMember(link, "supersedes", Value{Value::Array{}});
    batch.records.push_back({RecordKind::Link, encodeRecord(link)});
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

auto credits(const Database &db, Value &assignments, std::string_view role,
    const scanner::PreparedFileObservation::CreditList &list)
{
    std::vector<std::optional<scanner::FileArtistIds>> result;
    if (list.unusableNames) return result;
    if (list.credits.size() > 64) fail(CoreErrorCode::ResourceRefused, "File credit list exceeds the slot limit");
    for (std::size_t i = 0; i < list.credits.size(); ++i) {
        const auto key = std::string(role) + std::to_string(i);
        auto id = std::string(textMember(assignments, key));
        if (id.empty()) {
            id = mint(db, "artist");
            setMember(assignments, key, stringValue(id));
        }
        result.emplace_back(scanner::FileArtistIds{std::move(id),
            list.statedIdentifier ? mint(db, "evidence") : std::string()});
    }
    return result;
}

}

void verifyFileRead(const Database &db, const CompleteFileCapture &command)
{
    Query root(db, "SELECT absolute_path FROM ops_file_root WHERE root=?1", command.target.scan.root);
    if (!root.next()) fail(CoreErrorCode::StaleRevision, "File read root vanished");
    std::string path(root.text(0));
    if (path != "/") path += '/';
    path += command.target.relativePath;
    if (command.witness.signature != command.target.signature || scanPathWitness(path) != command.witness)
        fail(CoreErrorCode::StaleRevision, "Media changed after tag read");
}

FileCaptureAdmission admitFileCapture(const Database &db, const CompleteFileCapture &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    const auto &target = command.target;
    const auto file = locate(db, target);
    verifyFileRead(db, command);
    const auto &tags = command.tags;
    if (tags.path.toUtf8().toStdString() != file.path || QString::fromStdString(file.path) != tags.path
        || tags.size != target.signature.size || tags.modified != target.signature.mtimeSeconds || tags.archive.isEmpty() || tags.duration < 0)
        fail(CoreErrorCode::Rejected, "Capture does not describe the selected file");
    Track track;
    track.path = tags.path;
    track.fileSize = tags.size;
    track.fileMtime = tags.modified;
    track.durationMs = tags.duration;
    track.bitrateKbps = tags.bitrate;
    track.sampleRateHz = tags.sampleRate;
    track.channels = tags.channels;
    track.bitDepth = tags.bitDepth;
    track.codec = tags.codec;
    track.fullMetadataBlob = tags.archive;
    track.fullMetadataRawSize = tags.archiveSize;
    const auto prepared = scanner::prepareFileObservation(track);
    if (!prepared) fail(CoreErrorCode::Rejected, "Invalid completed file observation");

    Query old(db, R"(SELECT assignments,recording,track,evidence,archive,archive_size,comparable,observed_at
        FROM ops_file_capture WHERE file_rid=?1)", file.rid);
    const bool held = old.next();
    auto assignments = held ? decodeRecord(old.bytes(0)) : object();
    auto comparable = object();
    setMember(comparable, "duration", Value{static_cast<std::uint64_t>(track.durationMs)});
    const auto comparison = encodeRecord(comparable);
    const auto installation = readInstallation(db);
    const auto &signature = target.signature;
    const auto version = settle(db, file.rid, target.handle.version);
    write(db, "DELETE FROM ops_file_failure WHERE file_rid=?1", file.rid);
    if (held && std::ranges::equal(old.bytes(4), bytes(track.fullMetadataBlob))
        && old.integer(5) == track.fullMetadataRawSize && std::ranges::equal(old.bytes(6), comparison)) {
        commit.frontier = installation.frontier;
        write(db, R"(UPDATE ops_file_capture SET version=?2,byte_size=?3,mtime_seconds=?4,mtime_nanoseconds=?5
            WHERE file_rid=?1)", file.rid, version, signature.size, signature.mtimeSeconds, *signature.mtimeNanoseconds);
        commit.changedLocalFiles.push_back(target.handle.file);
        return {{target.handle.file, version}, std::string(old.text(1)), std::string(old.text(3))};
    }

    const auto &position = prepared->releasePosition();
    const auto exact = !held && position ? exactSlot(db, file.rid, file.path, *position) : std::nullopt;
    std::int64_t at = QDateTime::currentMSecsSinceEpoch();
    if (held) at = std::max(at, static_cast<std::int64_t>(old.integer(7)) + 1);
    scanner::FileObservationIds ids;
    ids.file = target.handle.file;
    ids.origin = installation.writerOrigin;
    ids.at = at;
    if (exact) setMember(assignments, "recording", stringValue(exact->recording));
    ids.recording = *subject(db, assignments, "recording", "recording", true);
    const auto slotKey = position ? "/" + std::to_string(position->medium) + "/" + std::to_string(position->track) : "";
    if (exact) {
        setMember(assignments, "release" + slotKey, stringValue(exact->edition));
        setMember(assignments, "track" + slotKey, stringValue(exact->track));
    }
    ids.release = subject(db, assignments, "release" + slotKey, "release", prepared->releaseFields().has_value());
    ids.releaseTrack = subject(db, assignments, "track" + slotKey, "track", prepared->trackFields().has_value());
    ids.releaseGroup = subject(db, assignments, "group", "release_group", prepared->releaseGroupFields().has_value());
    ids.work = subject(db, assignments, "work", "work", prepared->workFields().has_value());
    ids.performers = credits(db, assignments, "performer", prepared->performers());
    if (ids.release) ids.albumArtists = credits(db, assignments, "albumArtist", prepared->albumArtists());

    auto batch = prepared->materialize(ids);
    if (!batch) fail(CoreErrorCode::Rejected, "Unable to materialize checked file capture");
    if (ids.releaseTrack && Query(db, R"(SELECT 1 FROM identity i JOIN track t ON t.track_rid=i.rid
        WHERE i.public_id=?1)", ids.releaseTrack->subject).next()) {
        // Held track ownership establishes the layout. A fragment cannot
        // supply a competing release body or append to an existing edition.
        std::erase_if(batch->records, [](const auto &record) { return record.kind == RecordKind::Release; });
    }
    bindSource(db, *batch, ids, ids.file, "file-of", ids.recording.subject);
    if (ids.releaseTrack) {
        bindSource(db, *batch, ids, ids.file, "file-of", ids.releaseTrack->subject);
        bindSource(db, *batch, ids, ids.releaseTrack->subject, "plays-recording", ids.recording.subject);
    }
    auto evidenceBySubject = object();
    std::vector<CatalogueRecord> records;
    records.reserve(batch->records.size());
    for (const auto &record : batch->records) {
        records.push_back({record.kind, record.body});
        if (record.kind == RecordKind::Evidence) {
            const auto body = decodeRecord(record.body);
            setMember(evidenceBySubject, textMember(body, "subject"), stringValue(textMember(body, "id")));
        }
    }
    commit = acceptCatalogue(db, {{batch->carrier, batch->origin, batch->exportGeneration,
        batch->playlist, batch->profile}, records}, cancelled);
    // Missing or ambiguous position metadata does not retract an accepted
    // binding. A new witnessed position supplies the next local slot.
    auto slot = ids.releaseTrack ? std::optional(ids.releaseTrack->subject) : std::nullopt;
    if (!slot && held && !old.null(2)) slot = std::string(old.text(2));
    const auto assigned = encodeRecord(assignments);
    if (assigned.size() > 256 * 1024) fail(CoreErrorCode::ResourceRefused, "File assignments exceed the byte limit");
    const auto references = encodeRecord(evidenceBySubject);
    write(db, R"(INSERT INTO ops_file_capture VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14)
        ON CONFLICT(file_rid) DO UPDATE SET version=excluded.version,byte_size=excluded.byte_size,
        mtime_seconds=excluded.mtime_seconds,mtime_nanoseconds=excluded.mtime_nanoseconds,
        track=excluded.track,assignments=excluded.assignments,evidence=excluded.evidence,
        archive=excluded.archive,archive_size=excluded.archive_size,comparable=excluded.comparable,
        subject_evidence=excluded.subject_evidence,observed_at=excluded.observed_at)",
        file.rid, version, signature.size, signature.mtimeSeconds, *signature.mtimeNanoseconds,
        ids.recording.subject, slot, ByteView(assigned), ids.recording.evidence,
        bytes(track.fullMetadataBlob), track.fullMetadataRawSize, ByteView(comparison), ByteView(references), ids.at);
    commit.changedLocalFiles.push_back(target.handle.file);
    return {{target.handle.file, version}, ids.recording.subject, ids.recording.evidence};
}

void deferFileCapture(const Database &db, const DeferFileCapture &command)
{
    const auto &target = command.target;
    const auto file = locate(db, target);
    const auto version = settle(db, file.rid, target.handle.version);
    write(db, R"(INSERT INTO ops_file_failure VALUES(?1,?2)
        ON CONFLICT(file_rid) DO UPDATE SET version=excluded.version)", file.rid, version);
}

void finishFileScan(const Database &db, const FinishFileScan &command)
{
    checkEpoch(db, command.scan);
    write(db, R"(INSERT INTO ops_file_scan_result VALUES(?1,?2,?3,?4)
        ON CONFLICT(root) DO UPDATE SET epoch=excluded.epoch,at=excluded.at,succeeded=excluded.succeeded)",
        command.scan.root, command.scan.epoch, QDateTime::currentMSecsSinceEpoch(), RowId(command.succeeded));
}

}
