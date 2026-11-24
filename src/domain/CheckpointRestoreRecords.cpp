#include "domain/CheckpointRestoreRecords.h"

#include "domain/CheckpointInventory.h"
#include "domain/CoreGraph.h"
#include "domain/CorePlaylists.h"
#include "domain/HistoryRecords.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/RecordMerge.h"
#include "musicdata/TransformRecords.h"

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using enum RecordKind;

constexpr auto trustKind = "org.muzaiten.recovery-trust/1";
constexpr auto archiveKind = "org.muzaiten.recovery-retired-section-row/1";
constexpr auto occurrenceKind = "org.muzaiten.recovery-listen-occurrence/1";
constexpr auto passageKind = "org.muzaiten.recovery-portable-passage/1";
constexpr auto proposalKind = "org.muzaiten.recovery-portable-order-proposal/1";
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

QByteArray digest(const Value &map, std::string_view key)
{
    const auto encoded = QByteArray::fromStdString(std::string(requiredText(map, key)));
    const auto raw = QByteArray::fromHex(encoded);
    if (raw.size() != 32 || raw.toHex() != encoded) fail(CoreErrorCode::Rejected, "Invalid recovery source digest");
    return raw;
}

ByteView view(const QByteArray &raw)
{
    return {reinterpret_cast<const std::uint8_t *>(raw.constData()), std::size_t(raw.size())};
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

void restoreArchive(const Database &db, const Value &ext, const Value &payload)
{
    const auto playlist = owner(ext, "playlist");
    Query section(db, R"(SELECT p.retired FROM playlist p JOIN identity i ON i.rid=p.playlist_rid
        WHERE i.public_id=?1)", playlist);
    if (!section.next()) fail(CoreErrorCode::Unheld, "Archived row has no held playlist");
    if (!section.integer(0)) return;
    const auto kind = recordKind(requiredText(payload, "record"));
    if (kind != Occurrence && kind != Former && (kind < Version || kind > Binding))
        fail(CoreErrorCode::Rejected, "Unknown archived section row kind");
    const auto *raw = get<Bytes>(member(payload, "body"));
    if (!raw) fail(CoreErrorCode::Rejected, "Invalid archived section row");
    restoreArchivedOrderRow(db, playlist, kind, integer(payload, "sequence"), *raw);
}

void restoreRetiredAncestors(const Database &db, const PortableStage &stage, const PortableStop &stop)
{
    Query retired(db, R"(SELECT i.public_id FROM playlist p JOIN identity i ON i.rid=p.playlist_rid
        WHERE p.retired=1 AND NOT EXISTS(SELECT 1 FROM occurrence o WHERE o.playlist_rid=p.playlist_rid)
        AND NOT EXISTS(SELECT 1 FROM playlist_history h WHERE h.playlist_rid=p.playlist_rid))");
    while (retired.next()) {
        checkCancelled(stop);
        const auto id = retired.text(0);
        Query ancestors(stage.rows(), "SELECT position,body FROM incoming WHERE kind=?1 AND owner=?2 ORDER BY position DESC",
            RowId(Section), id);
        while (ancestors.next()) {
            checkCancelled(stop);
            const auto header = decodeRecord(ancestors.bytes(1));
            const auto *retiredFlag = get<bool>(member(header, "retired"));
            if (retiredFlag && *retiredFlag) continue;
            Query rows(stage.rows(), R"(SELECT kind,body FROM incoming
                WHERE section=?1 AND kind>?2 AND kind<?3 ORDER BY position)",
                ancestors.integer(0), RowId(Section), RowId(Trailer));
            RowId place = 0, control = 0;
            while (rows.next()) {
                checkCancelled(stop);
                const auto kind = static_cast<RecordKind>(rows.integer(0));
                const auto sequence = kind == Occurrence ? place++ : kind == Former ? -1 : control++;
                restoreArchivedOrderRow(db, id, kind, sequence, rows.bytes(1));
            }
            break;
        }
    }
}

void restoreOccurrence(const Database &db, const Value &ext)
{
    const auto listen = owner(ext, "listen");
    const auto place = requiredText(ext, "value");
    checkIdentity(place, "occurrence");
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
    for (const auto &entry : *get<Value::Map>(&source)) {
        if (!oneOf(asText(entry.first), "playlist|selection|generation|origin"))
            fail(CoreErrorCode::Rejected, "Invalid recovery passage scope");
    }
    const auto &body = mapMember(payload, "body");
    const auto kind = textMember(body, "kind");
    if (sequence < 1 || items(member(body, "about")).empty() || kind.starts_with("org.muzaiten.recovery-")
        || kind == "org.muzaiten.delivery-obligation/1")
        fail(CoreErrorCode::Rejected, "Invalid scoped recovery passage");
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

void restoreProposal(const Database &db, const Value &ext, const Value &payload, bool headers)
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
        write(db, "INSERT OR IGNORE INTO ops_portable_proposal VALUES(?1,?2,?3,?4)",
            row, view(hashed), ByteView(bytes), RowId(*retired));
        write(db, "INSERT OR IGNORE INTO ops_portable_proposal_carrier VALUES(?1,?2,?3)", row, view(hashed), RowId(format));
        Query prior(db, R"(SELECT header,retired,carrier FROM ops_portable_proposal
            JOIN ops_portable_proposal_carrier USING(playlist_rid,digest) WHERE playlist_rid=?1 AND digest=?2)",
            row, view(hashed));
        if (!prior.next() || !std::ranges::equal(prior.bytes(0), bytes) || prior.integer(1) != *retired
            || prior.integer(2) != RowId(format))
            fail(CoreErrorCode::WrongOwner, "Contradictory recovery proposal header");
        if (member(payload, "segment")) {
            const auto segment = digest(payload, "segment");
            write(db, "INSERT OR IGNORE INTO ops_portable_proposal_segment VALUES(?1,?2,?3)", row, view(hashed), view(segment));
            Query priorSegment(db, "SELECT segment FROM ops_portable_proposal_segment WHERE playlist_rid=?1 AND digest=?2",
                row, view(hashed));
            if (!priorSegment.next() || !std::ranges::equal(priorSegment.bytes(0), view(segment)))
                fail(CoreErrorCode::WrongOwner, "Contradictory recovery proposal segment");
        }
    } else {
        if (sequence < 0 || kind <= Section || kind >= Trailer)
            fail(CoreErrorCode::Rejected, "Invalid recovery proposal row");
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

void restoreEvent(const Database &db, const Value &ext, const Value &payload)
{
    const auto id = requiredText(payload, "id");
    const auto hashed = valueDigest(stringValue(id));
    const auto expected = std::string(eventPrefix) + QByteArray(reinterpret_cast<const char *>(hashed.data()), hashed.size()).toHex().toStdString() + "/1";
    const auto kind = requiredText(payload, "kind");
    const auto sequence = integer(payload, "sequence");
    const auto *raw = get<Bytes>(member(payload, "json"));
    if (!raw || sequence <= 0 || id.empty() || id.size() > 1024 || textMember(ext, "kind") != expected
        || !oneOf(kind, "play-event/1|org.muzaiten.queue-removal/1|org.muzaiten.radio-pick/1|org.muzaiten.forget-behavior/1"))
        fail(CoreErrorCode::Rejected, "Invalid recovery observation event");
    const auto json = QJsonDocument::fromJson(QByteArray(reinterpret_cast<const char *>(raw->data()), raw->size()));
    if (!json.isObject()) fail(CoreErrorCode::Rejected, "Invalid recovery observation body");
    const auto clean = QJsonDocument(checkpointEventBody(json.object())).toJson(QJsonDocument::Compact);
    write(db, "INSERT OR IGNORE INTO history_runtime VALUES(?1,?2,?3,?4)", sequence, id, kind, view(clean));
    Query existing(db, "SELECT event_id,kind,body FROM history_runtime WHERE sequence=?1", sequence);
    if (!existing.next() || existing.text(0) != id || existing.text(1) != kind || !std::ranges::equal(existing.bytes(2), view(clean)))
        fail(CoreErrorCode::WrongOwner, "Contradictory recovery observation event");
}

auto extensions(const PortableStage &stage)
{
    return Query(stage.rows(), "SELECT body,segment FROM incoming WHERE kind=?1 ORDER BY position", RowId(Ext));
}

}

void restoreCheckpointIdentity(const Database &db, const PortableStage &stage, const OwnCheckpoint &choice, const PortableStop &stop)
{
    (void)identity(db, choice.listener);
    write(db, "UPDATE core_meta SET listener_id=?1 WHERE singleton=1", choice.listener);
    write(db, "UPDATE history_meta SET listener_id=?1 WHERE singleton=1", choice.listener);
    const auto writer = readInstallation(db).writerOrigin;
    const auto predecessor = identity(db, choice.predecessor);
    write(db, "INSERT INTO principal_trust VALUES(?1,'predecessor')", predecessor);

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
    if (!policy) return;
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
            if (origin != choice.predecessor) fail(CoreErrorCode::WrongOwner, "Checkpoint claims another own origin");
            basis = "predecessor";
        }
        if (!oneOf(basis, "predecessor|user"))
            fail(CoreErrorCode::Rejected, "Unknown checkpoint trust basis");
        if (origin == writer)
            fail(CoreErrorCode::WrongOwner, "Checkpoint claims the fresh writer origin");
        write(db, "INSERT OR IGNORE INTO principal_trust VALUES(?1,?2)", identity(db, origin), basis);
    }
}

void restoreCheckpointRecords(const Database &db, const PortableStage &stage, const OwnCheckpoint &choice,
    CatalogueCommit &catalogue, PortableImportOutcome &outcome, const PortableStop &stop)
{
    bool changedHistory = false;
    {
        auto rows = extensions(stage);
        while (rows.next()) {
            checkCancelled(stop);
            const auto ext = decodeRecord(rows.bytes(0));
            const auto kind = textMember(ext, "kind");
            if (kind == archiveKind) restoreArchive(db, ext, mapMember(ext, "value"));
            if (kind == proposalKind) restoreProposal(db, ext, mapMember(ext, "value"), true);
        }
    }
    restoreRetiredAncestors(db, stage, stop);
    restoreQueues(db, stop);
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
        } else if (kind.starts_with(eventPrefix)) {
            restoreEvent(db, ext, mapMember(ext, "value"));
            changedHistory = true;
        }
    }
    outcome.historyFrontier = historyFrontier(db, changedHistory || outcome.historyFrontier == 0);
    catalogue.changed = true;
    catalogue.frontier = commitFrontier(db, true);
}

}
